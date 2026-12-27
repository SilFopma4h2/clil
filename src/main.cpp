// clil — a small, fast terminal coding agent for LM Studio.
#include "app.hpp"
#include "ide.hpp"
#include "mcp.hpp"
#include "term.hpp"
#include "tools.hpp"
#include "util.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static void on_sigint(int) {
    g_interrupted = 1;
}

static void usage() {
    printf("clil " CLIL_VERSION
           " — Command Line, Intelligence Local\n"
           "terminal coding agent for LM Studio\n\n"
           "usage: clil [options]            interactive session\n"
           "       clil [options] PROMPT...  one-shot (stdin is appended when piped)\n"
           "       clil /COMMAND [args]      run one command, e.g. clil /models\n\n"
           "options:\n"
           "  -m, --model NAME     model to use (env LMSTUDIO_MODEL; default: the loaded model)\n"
           "  -H, --host HOST:PORT LM Studio server (env LMSTUDIO_HOST; default 127.0.0.1:1234)\n"
           "                       several, comma separated: the least loaded one is used\n"
           "                       Ollama and OpenAI servers are detected; anthropic://HOST:PORT for the Messages API\n"
           "      --slots N        requests per server that all clil's run at once (env CLIL_SLOTS; default: the model's \"parallel\")\n"
           "  -c, --ctx N          context length when clil loads a model\n"
           "  -s, --system TEXT    extra system instructions\n"
           "  -t, --temp X         temperature\n"
           "  -n, --max-tokens N   cap each reply\n"
           "  -y, --yes            run tools without asking, except destructive commands (rm, sudo, git push, ...)\n"
           "      --no-tools       plain chat, no tools (smallest prompts)\n"
           "      --no-think       hide the model's reasoning\n"
           "      --timeout SEC    limit per shell command (default 180)\n"
           "      --sandbox        change files only in the working directory and temp directories\n"
           "      --check CMD      run CMD (e.g. \"make -s\") after the model changed files; failures go back to it\n"
           "                       (env CLIL_CHECK)\n"
           "      --draft NAME     draft model for speculative decoding (small model of the same family)\n"
           "  -q, --quiet          no status line or tool output previews\n"
           "      --no-color       disable colours (also NO_COLOR)\n"
           "  -V, --version\n"
           "  -h, --help\n\n"
           "env: LM_API_TOKEN (if the server requires authentication)\n"
           "In a session type /help for commands.\n");
}

static bool is_command(const std::string& line) {
    if (line.size() < 2 || line[0] != '/') return false;
    size_t sp = line.find_first_of(" \t\n");
    std::string first = line.substr(0, sp);
    return first.find('/', 1) == std::string::npos;  // "/etc/hosts …" is a message
}

static std::string read_all(int fd) {
    std::string out;
    char buf[65536];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR))
        if (n > 0) out.append(buf, (size_t)n);
    return out;
}

// The logo in half blocks, 22 columns with the gap (same shapes and colours as assets/logo-*.svg).
static const char* const kLogo =
    "\n\x1b[38;5;214m▀█▄\x1b[0m        ██ \x1b[38;5;214m▀▀\x1b[0m ██\n"
    "\x1b[38;5;208m  ██\x1b[0m  ▄█▀▀ ██ ██ ██   %s\n"
    "\x1b[38;5;203m▄█▀\x1b[0m   ▀█▄▄ ██ ██ ██   %s\n\n";

static void banner(App& app, bool reachable, const std::string& err) {
    std::string line1 = "\x1b[1mclil\x1b[0m\x1b[90m " CLIL_VERSION, line2 = ansi::gray;
    if (!reachable) {
        line1 += "\x1b[0m · \x1b[33mLM Studio not reachable";
        line2 += err;
    } else {
        line1 += std::string(" · ") + app.lm.server_name() + " " + app.lm.ep.str();
        if (app.cfg.model.empty())
            line2 = "\x1b[33mno model loaded\x1b[90m";
        else {
            line2 = ansi::cyan + app.cfg.model + ansi::gray;
            if (app.ctx_len) line2 += " (ctx " + human_ctx(app.ctx_len) + ")";
        }
        line2 += std::string(app.cfg.tools ? " · tools" : " · chat only") + (app.cfg.yes ? " · auto-approve" : "") +
                 (g_sandbox ? " · sandbox" : "") + " · /help";
    }
    line1 += ansi::reset;
    line2 += ansi::reset;
    // Info goes beside the logo when it fits, else below it; no logo in a sliver of a window.
    int cols = term_cols();
    bool beside = cols >= 22 + (int)std::max(display_width(line1), display_width(line2));
    std::string out;
    if (cols >= 22) out = fmt(kLogo, beside ? line1.c_str() : "", beside ? line2.c_str() : "");
    if (!beside) out += line1 + "\n" + line2 + "\n";
    fputs((g_color_err ? out : clean_terminal_output(out)).c_str(), stderr);
    if (!reachable)
        note("start the server in LM Studio (Developer tab) or with /server start, then /models");
    else if (app.cfg.model.empty())
        note("pick one: /models, then /load <name> (Tab completes)");
}

int main(int argc, char** argv) {
    struct sigaction sa = {};
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);  // no SA_RESTART: blocking calls return EINTR
    signal(SIGPIPE, SIG_IGN);

    App app;
    std::string host, err;
    for (const char* k : {"LMSTUDIO_HOST", "LM_STUDIO_HOST"})
        if (getenv(k) && *getenv(k)) host = getenv(k);
    if (const char* t = getenv("LM_API_TOKEN")) app.lm.ep.token = t;
    if (const char* n = getenv("CLIL_SLOTS")) app.lm.slots = atoi(n);
    if (const char* m = getenv("LMSTUDIO_MODEL")) app.cfg.model = m;
    if (const char* c = getenv("CLIL_CHECK")) app.cfg.check = c;
    bool no_color = getenv("NO_COLOR") && *getenv("NO_COLOR");

    std::vector<std::string> words, mcp;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        auto val = [&]() -> std::string {
            if (i + 1 >= argc) {
                fprintf(stderr, "clil: %s needs a value\n", s.c_str());
                exit(2);
            }
            return argv[++i];
        };
        if (s == "--") {
            for (++i; i < argc; ++i)
                words.push_back(argv[i]);
        } else if (s == "--mcp-host")  // internal: shared MCP server process, see mcp.cpp
            return mcp_host_main(val());
        // internal: a sub-agent of another clil, see agents.cpp
        else if (s == "--sub")
            app.cfg.sub = std::max(1, atoi(val().c_str()));
        else if (s == "--sub-id")
            app.cfg.sub_id = atoi(val().c_str());
        else if (s == "--plan")
            app.cfg.plan = true;
        else if (s == "--allow")
            app.always_allow.insert(val());
        else if (s == "--mcp")
            mcp.push_back(val());
        else if (s == "--slots")
            app.lm.slots = atoi(val().c_str());
        else if (s == "-m" || s == "--model")
            app.cfg.model = val();
        else if (s == "-H" || s == "--host")
            host = val();
        else if (s == "-c" || s == "--ctx")
            app.cfg.load_ctx = atoi(val().c_str());
        else if (s == "-s" || s == "--system")
            app.cfg.system_extra = val();
        else if (s == "-t" || s == "--temp")
            app.cfg.temperature = atof(val().c_str());
        else if (s == "-n" || s == "--max-tokens")
            app.cfg.max_tokens = atoi(val().c_str());
        else if (s == "-y" || s == "--yes")
            app.cfg.yes = true;
        else if (s == "--no-tools")
            app.cfg.tools = false;
        else if (s == "--no-think")
            app.cfg.think = false;
        else if (s == "--timeout")
            app.cfg.timeout_s = atoi(val().c_str());
        else if (s == "--sandbox")
            g_sandbox = true;
        else if (s == "--check")
            app.cfg.check = val();
        else if (s == "--draft")
            app.cfg.draft = val();
        else if (s == "-q" || s == "--quiet")
            app.cfg.quiet = true;
        else if (s == "--no-color")
            no_color = true;
        else if (s == "-h" || s == "--help")
            return usage(), 0;
        else if (s == "-V" || s == "--version")
            return puts("clil " CLIL_VERSION), 0;
        else if (s.size() > 1 && s[0] == '-' && !(!words.empty() && words[0][0] == '/'))  // "/unload x --force"
        {
            fprintf(stderr, "clil: unknown option %s (see --help)\n", s.c_str());
            return 2;
        } else
            words.push_back(s);
    }
    g_color_out = !no_color && isatty(1);
    g_color_err = !no_color && isatty(2);
    for (size_t from = 0; from <= host.size();) {
        size_t c = std::min(host.find(',', from), host.size());
        std::string part = trim(host.substr(from, c - from));
        from = c + 1;
        Endpoint e = app.lm.ep;
        if (part.empty()) continue;
        if (!parse_endpoint(part, e, err)) {
            fprintf(stderr, "clil: %s\n", err.c_str());
            return 2;
        }
        app.hosts.push_back(e);
    }
    if (!app.hosts.empty()) app.lm.ep = app.hosts[0];
    app.tty_fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
    if (app.tty_fd < 0 && isatty(0)) app.tty_fd = 0;

    std::string prompt;
    for (auto& w : words)
        prompt += (prompt.empty() ? "" : " ") + w;
    // Read stdin when something is piped in (or no prompt was given); an idle
    // socket or device as stdin (scripts, IDEs) must not make us wait forever.
    struct stat st;
    bool piped = !isatty(0) && fstat(0, &st) == 0 &&
                 (S_ISFIFO(st.st_mode) || S_ISREG(st.st_mode) || (prompt.empty() && !S_ISCHR(st.st_mode)));
    g_sub = app.cfg.sub > 0;
    clil_open(nullptr);
    if (app.cfg.sub) app.cfg.check.clear();  // the parent runs it once, when all are done
    for (auto& name : mcp)
        if (!mcp_connect(name, err)) warn(err);
    app.pick_host();
    bool reachable = app.refresh_models(err);
    if (reachable && app.cfg.model.empty())
        app.pick_default_model();
    else if (reachable) {
        std::string id = app.resolve_model(app.cfg.model, &err);
        if (id.empty()) warn(err);
        app.select_model(id.empty() ? app.cfg.model : id);
    }
    app.announce();

    // ---- one-shot: a prompt on the command line and/or piped input
    if (!prompt.empty() || piped || !isatty(0)) {
        if (!app.cfg.sub && is_command(prompt)) return app.command(prompt), g_errors ? 1 : 0;
        std::string input = piped ? read_all(0) : "";
        if (!reachable) {
            fprintf(stderr, "clil: %s\n", err.c_str());
            if (app.cfg.sub) printf("error: %s\n", err.c_str());
            return 1;
        }
        if (!input.empty()) {
            size_t cap = app.ctx_len > 0 ? (size_t)app.ctx_len * 2 : 32768;
            input = head_tail(utf8_clean(input), cap);
            prompt = prompt.empty() ? input : prompt + "\n\n```\n" + input + (input.back() == '\n' ? "" : "\n") + "```";
        }
        if (trim(prompt).empty()) return usage(), 2;
        app.reset_conversation();
        if (app.cfg.sub) prompt += "\n\n[You are a sub-agent: do only this task, then report what you did and found.]";
        int rc = app.run_turn(app.expand_mentions(prompt));
        if (app.cfg.sub && !rc && app.changed) rc = kAgentChanged;  // so that the parent runs --check
        return rc;
    }

    // ---- interactive session
    app.interactive = true;
    banner(app, reachable, err);
    LineEditor ed(app.tty_fd >= 0 ? app.tty_fd : 0);
    ed.history_load(home_dir() + "/.clil_history");
    ed.completer = [&](const std::string& buf, size_t& start, std::vector<std::string>& out) {
        app.complete(buf, start, out);
    };
    ed.menu = [&](const std::string& word, LineEditor::MenuItems& out) { app.menu(word, out); };
    app.reset_conversation();
    static Settings* cfg = &app.cfg;
    static auto make_prompt = [](size_t& pw) {
        const char* tag = cfg->plan ? "plan " : cfg->yes ? "yolo " : "";
        pw = strlen(tag) + 2;
        return fmt("%s%s%s›%s ", ce(cfg->plan ? ansi::blue : ansi::yellow), tag, ce(ansi::cyan), ce(ansi::reset));
    };
    ed.shift_tab = [](size_t& pw) {  // normal → plan → yolo → normal
        if (cfg->plan)
            cfg->plan = false, cfg->yes = true;
        else if (cfg->yes)
            cfg->yes = false;
        else
            cfg->plan = true;
        return make_prompt(pw);
    };
    int cancels = 0;
    for (;;) {
        std::string line;
        size_t pw;
        std::string prompt_str = make_prompt(pw);
        LineEditor::Result r = ed.read(prompt_str, pw, line);
        if (r == LineEditor::Eof) break;
        if (r == LineEditor::Cancel) {
            if (++cancels >= 2) break;
            note("(Ctrl-C again or Ctrl-D to quit)");
            continue;
        }
        cancels = 0;
        while (!line.empty() && (line.back() == '\n' || line.back() == ' '))
            line.pop_back();
        if (trim(line).empty()) continue;
        ed.history_add(line);
        std::string t = trim(line);
        if (is_command(t)) {
            if (!app.command(t)) break;
        } else if (t[0] == '!') {
            run_attached({"/bin/sh", "-c", t.substr(1)});
        } else {
            app.run_turn(app.expand_mentions(line) + ide_context());
        }
        fputc('\n', stderr);
    }
    return 0;
}
