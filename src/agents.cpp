// Sub-agents: each task runs in its own clil process on the parent's server and model instance, so nothing
// is loaded twice; the shared queue (state.c) keeps them within the model's parallel slots.
#include "app.hpp"
#include "mcp.hpp"
#include "term.hpp"
#include "util.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>

std::string tty_lock_name() {
    return fmt("tty %d", (int)getsid(0));  // per terminal session
}

std::vector<std::string> App::agent_args(const std::string& task, size_t id, size_t count) const {
    // As many at once as the server has slots, but never so many that a share of the context gets useless.
    int n = std::max(1, std::min((int)count, lm.slots > 0 ? lm.slots : lm.model_slots));
    if (ctx_len > 0) n = std::max(1, std::min(n, ctx_len / 8192));
    std::string host = lm.ep.host.find(':') == std::string::npos ? lm.ep.host : "[" + lm.ep.host + "]";
    std::vector<std::string> a = {self_exe(), "-q", "--no-color", "--no-think",
                                  "--sub", std::to_string(n), "--slots", std::to_string(n),
                                  "--sub-id", std::to_string(id),
                                  "-H", (lm.ep.anthropic ? "anthropic://" : "") + host + ":" + lm.ep.port,
                                  "-m", cfg.model, "--timeout", std::to_string(cfg.timeout_s)};
    auto opt = [&](const char* name, const std::string& value) { a.insert(a.end(), {name, value}); };
    if (cfg.load_ctx > 0) opt("-c", std::to_string(cfg.load_ctx));
    if (cfg.temperature >= 0) opt("-t", fmt("%.3g", cfg.temperature));
    if (cfg.max_tokens > 0) opt("-n", std::to_string(cfg.max_tokens));
    if (!cfg.system_extra.empty()) opt("-s", cfg.system_extra);
    if (!cfg.draft.empty()) opt("--draft", cfg.draft);
    // The same permissions as the parent.
    if (cfg.yes) a.push_back("-y");
    if (cfg.plan) a.push_back("--plan");
    if (g_sandbox) a.push_back("--sandbox");
    for (auto& key : always_allow)
        opt("--allow", key);
    for (auto& s : mcp_list())
        if (s.connected) opt("--mcp", s.name);
    a.insert(a.end(), {"--", task});
    return a;
}

ToolOutput App::run_agents(const std::vector<std::string>& tasks, bool& changed) const {
    struct Child {
        pid_t pid = -1;
        int fd = -1, log = -1, status = 127 << 8;  // its stdout (the report) and stderr (progress)
        std::string out, line, doing = "starting";
        double t0 = 0;
        bool done() const { return fd < 0 && log < 0; }
    };
    std::vector<Child> kids(tasks.size());
    fflush(stdout);
    fflush(stderr);
    for (size_t i = 0; i < kids.size(); ++i) {
        std::vector<std::string> args = agent_args(tasks[i], i + 1, tasks.size());
        std::vector<char*> argv;
        for (auto& s : args)
            argv.push_back(const_cast<char*>(s.c_str()));
        argv.push_back(nullptr);
        int p[2], e[2];
        if (pipe(p) < 0) continue;
        if (pipe(e) < 0) {
            close(p[0]), close(p[1]);
            continue;
        }
        fcntl(p[0], F_SETFD, FD_CLOEXEC);
        fcntl(e[0], F_SETFD, FD_CLOEXEC);
        // Same process group as ours: a sub-agent can then ask for approval on the terminal.
        pid_t pid = fork();
        if (pid == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) dup2(dn, 0);
            dup2(p[1], 1);
            dup2(e[1], 2);
            close(p[1]);
            close(e[1]);
            execv(argv[0], argv.data());
            _exit(127);
        }
        close(p[1]);
        close(e[1]);
        if (pid < 0)
            close(p[0]), close(e[0]);
        else
            kids[i].pid = pid, kids[i].fd = p[0], kids[i].log = e[0], kids[i].t0 = now_secs();
    }

    // Monitor: a line for every tool an agent starts and for every agent that ends, and a status line in
    // between. Nothing is drawn while an agent's question is on the terminal (it holds the lock).
    Spinner sp;
    std::vector<std::string> news;
    auto draw = [&] {
        int lock = clil_lock(tty_lock_name().c_str(), [](void*, int) { return 1; }, nullptr);
        if (lock == -1) return;
        std::string status;
        for (size_t i = 0; i < kids.size(); ++i)
            status += (i ? " · " : "") + fmt("%zu %s", i + 1, kids[i].doing.c_str());
        if (!news.empty()) {
            if (sp.active()) fputs("\r\x1b[K", stderr);  // not stop(): the clock keeps running
            for (auto& n : news)
                note(n);
            news.clear();
        }
        status = utf8_clip(status, (size_t)std::max(20, term_cols() - 14));
        bool running = false;
        for (auto& k : kids)
            running |= !k.done();
        if (!running)
            sp.stop();
        else {
            if (!sp.active())
                sp.start(status);
            else
                sp.label(status);
            sp.tick();
        }
        clil_unlock(lock);
    };
    double stopped_at = 0;
    for (;;) {
        std::vector<pollfd> fds;
        for (auto& k : kids)
            for (int fd : {k.fd, k.log})
                if (fd >= 0) fds.push_back({fd, POLLIN, 0});
        if (fds.empty()) break;
        int n = poll(fds.data(), fds.size(), 100);
        if (g_interrupted && !stopped_at) {
            stopped_at = now_secs();
            for (auto& k : kids)
                if (!k.done()) kill(k.pid, SIGINT);
        }
        if (stopped_at && now_secs() - stopped_at > 5)
            for (auto& k : kids)
                if (!k.done()) kill(k.pid, SIGKILL);
        for (size_t f = 0; n > 0 && f < fds.size(); ++f) {
            if (!fds[f].revents) continue;
            for (size_t i = 0; i < kids.size(); ++i) {
                Child& k = kids[i];
                bool report = k.fd == fds[f].fd;
                if (!report && k.log != fds[f].fd) continue;
                char buf[8192];
                ssize_t got = read(fds[f].fd, buf, sizeof buf);
                if (got > 0 && report) {
                    k.out.append(buf, (size_t)got);
                    if (k.out.size() > (1u << 20)) k.out.erase(0, k.out.size() - (1u << 19));
                } else if (got > 0) {
                    k.line.append(buf, (size_t)got);
                    for (size_t nl; (nl = k.line.find('\n')) != std::string::npos; k.line.erase(0, nl + 1)) {
                        if (!starts_with(k.line, "● ")) continue;
                        std::string call = utf8_clean(k.line.substr(strlen("● "), nl - strlen("● ")));
                        k.doing = call.substr(0, call.find(' '));
                        news.push_back(fmt("  %zu ● %s (%.0fs)", i + 1, utf8_clip(call, 90).c_str(), now_secs() - k.t0));
                    }
                    if (k.line.size() > (1u << 16)) k.line.clear();
                } else if (got == 0 || errno != EINTR) {
                    close(fds[f].fd);
                    (report ? k.fd : k.log) = -1;
                    if (k.done()) {
                        while (waitpid(k.pid, &k.status, 0) < 0 && errno == EINTR) {
                        }
                        int code = WIFEXITED(k.status) ? WEXITSTATUS(k.status) : -1;
                        k.doing = code == 0 || code == kAgentChanged ? "done" : "failed";
                        news.push_back(fmt("  agent %zu %s · %.0fs", i + 1, k.doing.c_str(), now_secs() - k.t0));
                    }
                }
                break;
            }
        }
        draw();
    }
    draw();
    sp.stop();
    for (auto& s : news)
        note(s);
    ToolOutput o;
    size_t each = tool_cap() / std::max<size_t>(1, kids.size()), failed = 0;
    for (size_t i = 0; i < kids.size(); ++i) {
        int code = WIFEXITED(kids[i].status) ? WEXITSTATUS(kids[i].status) : -1;
        bool ok = code == 0 || code == kAgentChanged;
        changed |= code == kAgentChanged;
        failed += !ok;
        std::string text = trim(utf8_clean(clean_terminal_output(kids[i].out)));
        o.text += fmt("## agent %zu%s\n", i + 1, ok ? "" : " (failed)") +
                  (text.empty() ? "(no output)" : head_tail(text, each)) + "\n";
    }
    if (g_interrupted) o.text += "[interrupted by user]";
    o.error = failed == kids.size();
    o.summary = plural(kids.size(), "agent") + (failed ? fmt(" · %zu failed", failed) : " · done");
    return o;
}
