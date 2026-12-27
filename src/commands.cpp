// Slash commands, LM Studio model management, completion and @file mentions.
#include "app.hpp"
#include "mcp.hpp"
#include "term.hpp"
#include "tools.hpp"
#include "util.hpp"

#include <dirent.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

std::string find_lms() {
    std::string p = find_in_path("lms");
    if (!p.empty()) return p;
    for (const char* rel : {"/.lmstudio/bin/lms", "/.cache/lm-studio/bin/lms"}) {
        std::string c = home_dir() + rel;
        if (is_file(c)) return c;
    }
    return "";
}

// ------------------------------------------------------------- models

bool App::refresh_models(std::string& err) {
    return lm.list_models(models, err);
}

const ModelInfo* App::find_model(const std::string& name, std::string* err) const {
    for (auto& m : models)
        if (m.key == name) return &m;
    for (auto& m : models)
        for (auto& li : m.loaded)
            if (li.first == name) return &m;
    // unique case-insensitive substring: "/load coder" finds "qwen2.5-coder-7b-instruct"
    const ModelInfo* hit = nullptr;
    std::string want = lower(name);
    std::vector<std::string> many;
    for (auto& m : models)
        if (lower(m.key).find(want) != std::string::npos) {
            hit = &m;
            many.push_back(m.key);
        }
    if (many.size() == 1) return hit;
    if (err) {
        if (many.empty())
            *err = "no model matches '" + name + "' (see /models)";
        else {
            *err = "'" + name + "' matches several models:";
            for (auto& k : many)
                *err += "\n  " + k;
        }
    }
    return nullptr;
}

std::string App::resolve_model(const std::string& name, std::string* err) const {
    const ModelInfo* m = find_model(name, err);
    if (!m) return "";
    for (auto& li : m->loaded)
        if (li.first == name) return li.first;
    return m->loaded.empty() ? m->key : m->loaded[0].first;
}

void App::select_model(const std::string& id) {
    cfg.model = id;
    ctx_len = 0;
    lm.model_slots = 1;
    if (const ModelInfo* m = find_model(id)) {
        for (auto& li : m->loaded)
            if (li.first == id || m->loaded.size() == 1) ctx_len = li.second;
        if (m->parallel > 1) lm.model_slots = m->parallel;
        if (lm.api == 2) ctx_len = m->max_ctx;
    }
    if (!ctx_len && lm.api >= 2) ctx_len = cfg.load_ctx;  // -c: the server does not tell
    if (cfg.sub > 1) ctx_len /= cfg.sub;                   // sub-agents running together share the context
    announce();
}

bool App::pick_host() {
    if (hosts.size() < 2) return false;
    size_t best = hosts.size();
    long best_score = 0;
    for (size_t i = 0; i < hosts.size(); ++i) {
        LMStudio probe;
        probe.ep = hosts[i];
        std::vector<ModelInfo> ms;
        std::string e;
        if (!probe.list_models(ms, e)) continue;
        long tier = cfg.model.empty() ? 1 : 3;  // 0: model loaded here, 1: could load it, 3: unknown here
        for (auto& m : ms) {
            bool loaded = !m.loaded.empty() && (cfg.model.empty() || m.key == cfg.model);
            for (auto& li : m.loaded)
                loaded |= li.first == cfg.model;
            if (loaded)
                tier = 0;
            else if (m.key == cfg.model && tier > 1)
                tier = 1;
        }
        std::string h = hosts[i].str();
        long score = tier * 1000 + clil_busy(h.c_str()) * 10 + clil_users(h.c_str(), nullptr);
        if (best == hosts.size() || score < best_score) best = i, best_score = score;
    }
    if (best == hosts.size() || hosts[best].str() == lm.ep.str()) return false;
    lm.ep = hosts[best];
    lm.api = -1;
    return true;
}

void App::pick_default_model() {
    for (auto& m : models)
        if (m.type == "llm" && !m.loaded.empty()) return select_model(m.loaded[0].first);
    std::vector<const ModelInfo*> llms;
    for (auto& m : models)
        if (m.type == "llm") llms.push_back(&m);
    if (llms.size() == 1) select_model(llms[0]->key);  // the only one: it gets loaded on first use
}

bool App::load_model(const std::string& key, int ctx) {
    Spinner sp;
    sp.start("loading " + key);
    // One load at a time per server; a clil that waited may find the model loaded by the one before it.
    struct Guard {
        const App& app;
        int lock;
        ~Guard() {
            clil_unlock(lock);
            app.announce();
        }
    } guard{*this, clil_lock(("load " + lm.ep.str()).c_str(),
                             [](void* c, int) {
                                 ((Spinner*)c)->tick();
                                 return g_interrupted ? 1 : 0;
                             },
                             &sp)};
    std::string err;
    if (guard.lock == -1) {
        sp.stop();
        g_interrupted = 0;
        note("stopped waiting");
        return false;
    }
    if (guard.lock >= 0 && refresh_models(err))
        for (auto& m : models)
            if (m.key == key && !m.loaded.empty()) {
                sp.stop();
                note(key + " was loaded by another clil");
                select_model(m.loaded[0].first);
                return true;
            }
    clil_set(lm.ep.str().c_str(), key.c_str(), CLIL_LOADING);
    LoadResult lr;
    int r = lm.load(key, ctx, lr, err, [&] { sp.tick(); });
    sp.stop();
    if (r == 1) {
        note(fmt("loaded %s in %.1fs · context %s", lr.instance.c_str(), lr.secs,
                 lr.ctx ? human_ctx(lr.ctx).c_str() : "default"));
        std::string e;
        refresh_models(e);
        select_model(lr.instance);
        if (lr.ctx) ctx_len = lr.ctx;
        return true;
    }
    if (r == 0) {  // LM Studio < 0.4 has no load endpoint: use its CLI
        std::string lms = find_lms();
        if (lms.empty()) {
            error("this LM Studio version cannot load models over HTTP and the `lms` CLI was not found");
            return false;
        }
        std::vector<std::string> argv = {lms, "load", key, "-y"};
        if (ctx > 0) argv.insert(argv.end(), {"--context-length", std::to_string(ctx)});
        if (run_attached(argv) != 0) return false;
        std::string e;
        refresh_models(e);
        select_model(key);
        return true;
    }
    if (g_interrupted) {
        g_interrupted = 0;
        note("stopped waiting (LM Studio may still finish loading)");
    } else
        error(err);
    return false;
}

bool App::ensure_model_ready() {
    if (lm.api == 2) return true;  // not LM Studio: nothing to manage
    std::string err;
    if (!refresh_models(err)) {
        error(err);
        if (err.find("cannot connect") != std::string::npos)
            note("is the LM Studio server running? start it in the app (Developer tab) or with /server start (/doctor checks the setup)");
        return false;
    }
    const ModelInfo* m = nullptr;  // exact key or instance id only
    for (auto& x : models) {
        if (x.key == cfg.model) m = &x;
        for (auto& li : x.loaded)
            if (li.first == cfg.model) m = &x;
    }
    if (!m) return true;  // not a name we know: let the server decide
    if (!m->loaded.empty()) {
        select_model(cfg.model);
        if (!ctx_len) ctx_len = m->loaded[0].second;
        return true;
    }
    if (cfg.sub && lm.api < 2) {  // only the parent loads models
        error(cfg.model + " is no longer loaded");
        return false;
    }
    if (m->type == "embedding") {
        error(cfg.model + " is an embedding model, not a chat model");
        return false;
    }
    if (lm.api == 0) return true;  // older LM Studio loads on demand (JIT)
    return load_model(m->key, cfg.load_ctx);
}

// ------------------------------------------------------------- printing helpers

static void print_models(const std::vector<ModelInfo>& models, bool loaded_only, const std::string& current) {
    size_t w = 10;
    for (auto& m : models)
        w = std::max(w, m.key.size());
    w = std::min<size_t>(w, 48);
    int shown = 0;
    for (auto& m : models) {
        if (loaded_only && m.loaded.empty()) continue;
        ++shown;
        bool is_cur = m.key == current;
        for (auto& li : m.loaded)
            is_cur |= li.first == current;
        std::string info;
        if (!m.params.empty()) info += m.params + " ";
        if (!m.quant.empty()) info += m.quant + " ";
        if (!m.format.empty()) info += m.format + " ";
        if (m.size) info += human_bytes((double)m.size) + " ";
        if (m.max_ctx) info += "ctx " + human_ctx(m.max_ctx) + " ";
        if (m.tools) info += "tools ";
        if (m.vision) info += "vision ";
        if (m.type != "llm") info += m.type + " ";
        const char* dot = m.loaded.empty() ? "○" : "●";
        printf("%s%s%s %s%-*s%s  %s%s%s\n", m.loaded.empty() ? co(ansi::gray) : co(ansi::green), dot, co(ansi::reset),
               is_cur ? co(ansi::bold) : "", (int)w, utf8_clip(m.key, w).c_str(), co(ansi::reset), co(ansi::dim),
               trim(info).c_str(), co(ansi::reset));
        if (loaded_only || m.loaded.size() > 1 || (m.loaded.size() == 1 && m.loaded[0].first != m.key))
            for (auto& li : m.loaded)
                printf("    %s└ %s · context %s%s\n", co(ansi::dim), li.first.c_str(), human_ctx(li.second).c_str(),
                       co(ansi::reset));
    }
    if (!shown) note(loaded_only ? "no models loaded (use /load <model>)" : "no models downloaded (use /get <model>)");
}

// Single source for /help and the live command menu.
struct CmdInfo {
    const char* usage;
    const char* desc;
};
static const CmdInfo kCmds[] = {
    {"/models", "list downloaded models (● loaded)"},
    {"/ps", "list loaded models"},
    {"/model [name]", "show or switch the chat model"},
    {"/load <name> [ctx]", "load a model, optionally with a context length"},
    {"/unload [name|all]", "unload a model (default: current)"},
    {"/get <name|url>", "download a model from the LM Studio catalog / Hugging Face"},
    {"/server [start|stop|status]", "control the LM Studio server (via lms)"},
    {"/lms <args>", "run any lms command, e.g. /lms log stream"},
    {"/clear", "start a new conversation"},
    {"/compact", "summarize the conversation to free context"},
    {"/ctx", "show context usage"},
    {"/system [text|off]", "show or set extra system instructions"},
    {"/temp [x|off]", "show or set the temperature"},
    {"/check [cmd|off]", "command to run after the model changes files, e.g. /check make -s"},
    {"/draft [name|off]", "draft model for speculative decoding (faster replies, same output)"},
    {"/peers", "other clil's on this machine and what they are doing"},
    {"/host [n|host:port]", "list or switch the LM Studio servers (several: --host a,b)"},
    {"/mcp [connect|disconnect <name>]", "list or connect MCP servers from ~/.lmstudio/mcp.json"},
    {"/skills [name]", "list skills from .claude/skills and ~/.claude/skills, or show one"},
    {"/status", "server, model, context, slots, MCP and other clil's at a glance"},
    {"/stats", "tokens, speed and generation time this session"},
    {"/doctor", "check server, model, tools and config"},
    {"/copy", "copy the last reply to the clipboard"},
    {"/echo <text>", "echo back input text"},
    {"/init", "write AGENTS.md (model) and a CLIL.md template for your own instructions"},
    {"/yes", "toggle auto-approve, destructive commands still ask (Shift-Tab: normal/plan/yolo)"},
    {"/plan", "toggle plan mode (read and search only)"},
    {"/subagents <task>", "plan sub-agents for a task, approve the plan, then watch them work"},
    {"/think", "toggle showing the model's reasoning"},
    {"/undo", "restore the files the last write/edit calls changed"},
    {"/diff", "show the working directory's changes (git diff)"},
    {"/save [file]", "save the conversation as Markdown (and .json for /resume)"},
    {"/resume [file]", "continue a saved conversation (default: the newest clil-*.json here)"},
    {"/retry", "send your last message again"},
    {"/help", "show this list"},
    {"/exit", "quit (also Ctrl-D)"},
};

static void print_help() {
    static const char* rows[][2] = {
        {"!<cmd>", "run a shell command yourself"},
        {"@path", "attach a file to your message"},
    };
    printf("  %sEssentials: /model /clear /undo /yes /doctor%s\n\n", co(ansi::dim), co(ansi::reset));
    for (auto& c : kCmds)
        printf("  %s%-28s%s %s\n", co(ansi::cyan), c.usage, co(ansi::reset), c.desc);
    for (auto& r : rows)
        printf("  %s%-28s%s %s\n", co(ansi::cyan), r[0], co(ansi::reset), r[1]);
    printf("\n  %sEnter sends · Ctrl-J or a trailing \\ adds a line · Tab completes · Ctrl-C stops a reply%s\n",
           co(ansi::dim), co(ansi::reset));
}

static bool clipboard(const std::string& text) {
    for (const char* c : {"pbcopy", "wl-copy", "xclip"}) {
        if (find_in_path(c).empty()) continue;
        FILE* f = popen(strcmp(c, "xclip") ? c : "xclip -selection clipboard", "w");
        if (!f) return false;
        fwrite(text.data(), 1, text.size(), f);
        return pclose(f) == 0;
    }
    return false;
}

static bool save_markdown(const std::vector<Json>& msgs, const std::string& path, std::string& err) {
    std::string md = "# clil conversation\n\n";
    for (size_t i = 1; i < msgs.size(); ++i) {
        const Json& m = msgs[i];
        std::string role = m["role"].str(), c = m["content"].str();
        if (role == "user")
            md += "## You\n\n" + c + "\n\n";
        else if (role == "assistant") {
            md += "## clil\n\n";
            if (!c.empty()) md += c + "\n\n";
            for (auto& tc : m["tool_calls"].items())
                md += "`" + tc["function"]["name"].str() + "` `" + utf8_clip(tc["function"]["arguments"].str(), 300) +
                      "`\n\n";
        } else if (role == "tool")
            md += "```\n" + c + "\n```\n\n";
    }
    return write_file(path, md, err);
}

// The .json twin of a saved Markdown file holds the messages for /resume.
static std::string json_twin(const std::string& path) {
    return (ends_with(path, ".md") ? path.substr(0, path.size() - 3) : path) + ".json";
}

static bool save_json(const std::vector<Json>& msgs, const std::string& path, std::string& err) {
    Json all = Json::array();
    for (size_t i = 1; i < msgs.size(); ++i)  // the system prompt is rebuilt on resume
        all.push(msgs[i]);
    return write_file(json_twin(path), all.dump(), err);
}

static bool load_conversation(std::string path, std::vector<Json>& out, std::string& err) {
    if (path.empty()) {  // names carry a timestamp, so the largest is the newest
        if (DIR* d = opendir(".")) {
            while (dirent* e = readdir(d)) {
                std::string n = e->d_name;
                if (starts_with(n, "clil-") && ends_with(n, ".json") && n > path) path = n;
            }
            closedir(d);
        }
        if (path.empty()) return err = "no clil-*.json here (see /save)", false;
    }
    std::string text;
    Json j;
    if (!read_file(json_twin(path), text, err)) return false;
    if (!Json::parse(text, j) || !j.is_arr()) return err = json_twin(path) + " is not a saved conversation", false;
    out = j.items();
    return true;
}

static void download(App& app, const std::string& model) {
    Json res;
    std::string err;
    int r = app.lm.download(model, res, err);
    if (r == 0) {
        std::string lms = find_lms();
        if (lms.empty()) return error("this LM Studio version cannot download over HTTP; use the app or `lms get`");
        run_attached({lms, "get", model});
        return;
    }
    if (r < 0) return error(err);
    std::string status = res["status"].str();
    if (status == "already_downloaded") return note(model + " is already downloaded");
    std::string job = res["job_id"].str();
    if (job.empty()) return note("download status: " + status);
    note("downloading " + model + " (Ctrl-C stops watching; the download continues in LM Studio)");
    g_interrupted = 0;
    double total = res["total_size_bytes"].num();
    for (;;) {
        Json st;
        if (!app.lm.download_status(job, st, err)) return error(err);
        status = st["status"].str();
        double got = st["downloaded_bytes"].num(), tot = st["total_size_bytes"].num(total);
        if (isatty(2) && tot > 0) {
            int pct = (int)(got * 100 / tot), bar = pct / 4;
            fprintf(stderr, "\r\x1b[K  [%s%s%s%s] %3d%% %s / %s %s", ce(ansi::green),
                    std::string((size_t)bar, '#').c_str(), std::string((size_t)(25 - bar), ' ').c_str(),
                    ce(ansi::reset), pct, human_bytes(got).c_str(), human_bytes(tot).c_str(),
                    st["bytes_per_second"].is_num() ? (human_bytes(st["bytes_per_second"].num()) + "/s").c_str() : "");
            fflush(stderr);
        }
        if (status != "downloading" && status != "paused") break;
        for (int i = 0; i < 10 && !g_interrupted; ++i)
            usleep(50000);
        if (g_interrupted) {
            g_interrupted = 0;
            if (isatty(2)) fputc('\n', stderr);
            return note("stopped watching; job " + job + " keeps running in LM Studio");
        }
    }
    if (isatty(2)) fputc('\n', stderr);
    if (status == "completed")
        note("downloaded " + model + " — load it with /load " + model);
    else
        error("download " + status);
}

// ------------------------------------------------------------- dispatch

bool App::command(const std::string& line) {
    std::vector<std::string> a = split_args(line);
    if (a.empty()) return true;
    std::string cmd = lower(a[0]);
    size_t sp = line.find_first_of(" \t\n");
    std::string rest = sp == std::string::npos ? "" : trim(line.substr(sp));
    std::string err;

    if (cmd == "/exit" || cmd == "/quit" || cmd == "/q") return false;
    if (cmd == "/help" || cmd == "/?" || cmd == "/h") {
        print_help();
    } else if (cmd == "/models" || cmd == "/ls" || cmd == "/ps") {
        if (!refresh_models(err)) return error(err), true;
        print_models(models, cmd == "/ps", cfg.model);
    } else if (cmd == "/model") {
        if (a.size() < 2) {
            if (cfg.model.empty())
                note("no model selected");
            else
                printf("%s%s\n", cfg.model.c_str(), ctx_len ? (" · context " + human_ctx(ctx_len)).c_str() : "");
            return true;
        }
        refresh_models(err);
        std::string id = models.empty() ? a[1] : resolve_model(a[1], &err);
        if (id.empty()) return error(err), true;
        select_model(id);
        const ModelInfo* m = find_model(id);
        note("model: " + id + (m && m->loaded.empty() ? " (not loaded yet — loads with your next message)" : ""));
    } else if (cmd == "/load") {
        if (a.size() < 2) return error("usage: /load <model> [context-length]"), true;
        refresh_models(err);
        const ModelInfo* m = find_model(a[1], &err);
        if (!m && !models.empty()) return error(err), true;
        int ctx = a.size() > 2 ? atoi(a[2].c_str()) : cfg.load_ctx;
        g_interrupted = 0;
        load_model(m ? m->key : a[1], ctx);
    } else if (cmd == "/unload") {
        bool force = false;
        for (size_t i = 1; i < a.size(); ++i)
            if (a[i] == "--force") force = true, a.erase(a.begin() + (long)i--);
        refresh_models(err);
        std::vector<std::string> ids;
        std::string target = a.size() > 1 ? a[1] : cfg.model;
        if (target.empty()) return error("usage: /unload <model|all>"), true;
        if (target == "all") {
            for (auto& m : models)
                for (auto& li : m.loaded)
                    ids.push_back(li.first);
        } else if (const ModelInfo* m = find_model(target, &err)) {
            bool exact = false;
            for (auto& li : m->loaded)
                exact |= li.first == target;
            for (auto& li : m->loaded)
                if (!exact || li.first == target) ids.push_back(li.first);
        } else
            return error(err), true;
        if (ids.empty()) return note("nothing loaded to unload"), true;
        for (auto& id : ids) {
            int users = clil_users(lm.ep.str().c_str(), id.c_str());
            if (users && !force) {
                warn(fmt("%s is in use by %s, not unloaded (/unload %s --force to override)", id.c_str(),
                         plural((size_t)users, "other clil").c_str(), id.c_str()));
                continue;
            }
            int r = lm.unload(id, err);
            if (r == 0) {
                std::string lms = find_lms();
                if (lms.empty()) return error("cannot unload over HTTP with this LM Studio version; use the app"), true;
                run_attached({lms, "unload", id});
            } else if (r < 0)
                error(err);
            else
                note("unloaded " + id);
        }
        refresh_models(err);
        if (const ModelInfo* m = find_model(cfg.model))
            if (m->loaded.empty()) ctx_len = 0;
    } else if (cmd == "/peers") {
        clil_peer p[32];
        static const char* const kState[] = {"idle", "queued", "generating", "loading"};
        int n = clil_peers(p, 32);
        if (n < 2) note("no other clil running");
        for (int i = 0; i < n; ++i)
            fprintf(stderr, "  %s %-21s %-30s %s\n", p[i].self ? "●" : "○", p[i].host, p[i].model[0] ? p[i].model : "-",
                    kState[p[i].state & 3]);
    } else if (cmd == "/host") {
        if (a.size() > 1) {
            size_t n = (size_t)atoi(a[1].c_str());
            Endpoint e = lm.ep;
            if (n >= 1 && n <= hosts.size())
                e = hosts[n - 1];
            else if (!parse_endpoint(a[1], e, err))
                return error(err), true;
            lm.ep = e;
            lm.api = -1;
            if (!refresh_models(err)) warn(err);
            announce();
        }
        for (size_t i = 0; i < std::max<size_t>(hosts.size(), 1); ++i) {
            Endpoint e = hosts.empty() ? lm.ep : hosts[i];
            std::string h = e.str();
            fprintf(stderr, "  %s %zu %-21s %d busy · %d clil\n", h == lm.ep.str() ? "●" : "○", i + 1, h.c_str(),
                    clil_busy(h.c_str()), clil_users(h.c_str(), nullptr));
        }
    } else if (cmd == "/get" || cmd == "/download") {
        if (a.size() < 2) return error("usage: /get <model>, e.g. /get qwen/qwen3-4b"), true;
        download(*this, a[1]);
    } else if (cmd == "/server" || cmd == "/lms") {
        std::string lms = find_lms();
        if (lms.empty())
            return error("`lms` not found; open LMStudio once, or see https://lmstudio.ai/docs/cli"), true;
        std::vector<std::string> argv = {lms};
        if (cmd == "/server") argv.push_back("server");
        argv.insert(argv.end(), a.begin() + 1, a.end());
        if (cmd == "/server" && a.size() == 1) argv.push_back("status");
        run_attached(argv);
    } else if (cmd == "/subagents") {
        std::string task = trim(line.substr(std::min(line.size(), cmd.size())));
        if (task.empty())
            note("usage: /subagents <task>");
        else if (!cfg.tools)
            error("sub-agents need tools");
        else {
            if (msgs.empty()) reset_conversation();  // one-shot: clil /subagents ...
            confirm_agents = 1;
            run_turn(expand_mentions(task) +
                     "\n\nUse sub-agents for this. First write a short plan: per agent (1 to 4, only as many as needed) "
                     "one line on why it is needed and what it will do. Then call the agent tool with those tasks, each "
                     "complete on its own. When they are done, summarize their results.");
            if (confirm_agents == 1) note("no sub-agents were started");
            confirm_agents = 0;
        }
    } else if (cmd == "/echo") {
        std::string rest;
        for (size_t i = 1; i < a.size(); ++i) {
            if (!rest.empty()) rest += " ";
            rest += a[i];
        }
        if (rest.empty()) {
            note("Usage: /echo <text> - echo back the input text");
        } else {
            note(rest);
        }
    } else if (cmd == "/clear" || cmd == "/new" || cmd == "/reset") {
        if (pick_host()) {  // a fresh conversation has no prompt cache to lose
            refresh_models(err);
            announce();
            note("server: " + lm.ep.str());
        }
        reset_conversation();
        note("new conversation");
    } else if (cmd == "/compact") {
        compact(false);
    } else if (cmd == "/ctx" || cmd == "/context") {
        size_t user = 0, tool = 0;
        for (auto& m : msgs)
            user += m["role"].str() == "user", tool += m["role"].str() == "tool";
        printf("~%s tokens%s · %zu messages (%zu from you, %zu tool results)\n",
               human_tokens(estimate_tokens()).c_str(), ctx_len ? (" of " + human_ctx(ctx_len)).c_str() : "",
               msgs.size(), user, tool);
    } else if (cmd == "/system") {
        if (rest.empty()) {
            printf("%s\n", msgs.empty() ? system_prompt().c_str() : msgs[0]["content"].str().c_str());
            return true;
        }
        cfg.system_extra = lower(rest) == "off" ? "" : rest;
        if (!msgs.empty()) msgs[0].set("content", system_prompt());
        note(cfg.system_extra.empty() ? "extra system instructions removed" : "system instructions updated");
    } else if (cmd == "/skills") {
        std::vector<Skill> sk = list_skills();
        if (sk.empty()) return note("no skills (put them in .claude/skills/<name>/SKILL.md)"), true;
        for (const Skill& k : sk) {
            if (a.size() > 1 && k.name != a[1]) continue;
            if (a.size() > 1) {
                std::string body;
                if (!read_file(k.path, body, err)) return error(err), true;
                printf("%s\n", body.c_str());
            } else {
                printf("%s — %s\n  %s\n", k.name.c_str(), k.desc.c_str(), k.path.c_str());
            }
        }
    } else if (cmd == "/draft") {
        if (a.size() > 1) {
            const ModelInfo* m = lower(a[1]) == "off" ? nullptr : find_model(a[1]);
            cfg.draft = lower(a[1]) == "off" ? "" : m ? m->key : a[1];  // unknown names go as-is; LM Studio reports them
        }
        note(cfg.draft.empty() ? "draft model: off" : "draft model: " + cfg.draft);
    } else if (cmd == "/check") {
        if (!rest.empty()) cfg.check = lower(rest) == "off" ? "" : rest;
        note(cfg.check.empty() ? "check: off" : "check: " + cfg.check);
    } else if (cmd == "/temp" || cmd == "/temperature") {
        if (a.size() > 1) cfg.temperature = lower(a[1]) == "off" ? -1 : atof(a[1].c_str());
        note(cfg.temperature < 0 ? "temperature: model default" : fmt("temperature: %.2f", cfg.temperature));
    } else if (cmd == "/mcp") {
        std::string sub = a.size() > 1 ? lower(a[1]) : "";
        std::string arg = a.size() > 2 ? a[2] : "";
        if (sub == "connect" || sub == "disconnect") {
            std::vector<std::string> names;
            for (auto& m : mcp_list())
                if (arg == "all" ? m.supported : m.name == arg) names.push_back(m.name);
            if (arg.empty() || (names.empty() && arg != "all")) names.push_back(arg);
            for (auto& n : names) {
                if (sub == "disconnect") {
                    if (mcp_disconnect(n)) note("disconnected " + n);
                    else warn(n + " is not connected");
                    continue;
                }
                note("connecting " + n + " …");
                if (!mcp_connect(n, err)) { warn(n + ": " + err); continue; }
                for (auto& m : mcp_list())
                    if (m.name == n) note(fmt("connected %s: %s", n.c_str(), plural(m.tools, "tool").c_str()));
            }
            if (!cfg.tools) warn("tools are off (/tools)");
        } else {
            auto list = mcp_list();
            if (list.empty()) note("no servers in ~/.lmstudio/mcp.json");
            for (auto& m : list)
                fprintf(stderr, "  %s %s  %s\n", m.connected ? "●" : "○", m.name.c_str(),
                        !m.supported ? "(remote url servers are not supported)"
                        : m.connected ? plural(m.tools, "tool").c_str() : "");
        }
    } else if (cmd == "/status") {
        clil_peer p[32];
        std::string mcp;
        for (auto& m : mcp_list())
            if (m.connected) mcp += (mcp.empty() ? "" : ", ") + m.name;
        printf("server  %s\nmodel   %s%s\nslots   %d\ntools   %s\nmcp     %s\nclil's  %d other\ncwd     %s\n",
               lm.ep.str().c_str(), cfg.model.empty() ? "(none)" : cfg.model.c_str(),
               ctx_len ? (" · ctx ~" + human_tokens(estimate_tokens()) + " of " + human_ctx(ctx_len)).c_str() : "",
               lm.slots > 0 ? lm.slots : lm.model_slots, !cfg.tools ? "off" : g_sandbox ? "on · sandbox" : "on",
               mcp.empty() ? "-" : mcp.c_str(),
               std::max(0, clil_peers(p, 32) - 1), cwd().c_str());
    } else if (cmd == "/stats") {
        printf("%lld replies · %s prompt + %s completion tokens · %s · %.0fs generating\n", stats.replies,
               human_tokens(stats.prompt).c_str(), human_tokens(stats.completion).c_str(),
               stats.secs > 0.05 ? fmt("%.1f tok/s", (double)stats.completion / stats.secs).c_str() : "- tok/s",
               stats.secs);
    } else if (cmd == "/doctor") {
        note("Checking server, model, tools and config");
        bool ok = true;
        std::vector<ModelInfo> models;
        std::string merr;
        if (!lm.list_models(models, merr)) {
            error("server not reachable: " + merr);
            ok = false;
        } else {
            note(std::string("✓ server reachable: ") + lm.server_name());
        }
        if (cfg.model.empty()) {
            error("No model loaded");
            ok = false;
        } else {
            note("✓ Model is loaded");
        }
        if (!is_file(home_dir() + "/.clil/CLIL.md")) {
            error("Missing ~/.clil/CLIL.md");
            ok = false;
        } else {
            note("✓ ~/.clil/CLIL.md exists");
        }
        if (!is_file("AGENTS.md")) {
            error("Missing AGENTS.md");
            ok = false;
        } else {
            note("✓ AGENTS.md exists in working directory");
        }
        if (access(".", W_OK) != 0) {
            error("Working directory is not writable");
            ok = false;
        } else {
            note("✓ Working directory is writable");
        }
        if (ok) note("All checks passed!");
    } else if (cmd == "/copy") {
        std::string last;
        for (size_t i = msgs.size(); i-- > 0 && last.empty();)
            if (msgs[i]["role"].str() == "assistant") last = msgs[i]["content"].str();
        if (last.empty()) return note("no reply to copy yet"), true;
        if (clipboard(last))
            note(fmt("copied %s", plural(count_lines(last), "line").c_str()));
        else
            error("could not copy: needs pbcopy, wl-copy or xclip");
    } else if (cmd == "/init") {
        std::string err;
        if (!is_file("CLIL.md")) {
            if (write_file("CLIL.md",
                           "# Instructions for clil\n\n"
                           "Write your own instructions for clil here; they are added to the system prompt in this "
                           "project.\nFor instructions in every project, use ~/.clil/CLIL.md.\n\n"
                           "- Example: answer in Dutch.\n- Example: run `make test` after every change.\n",
                           err))
                note("created CLIL.md: put your own instructions in it");
            else
                error("could not write CLIL.md: " + err);
            if (!msgs.empty()) msgs[0].set("content", system_prompt());
        }
        if (is_file("AGENTS.md")) return note("AGENTS.md already exists; edit or remove it first"), true;
        if (!cfg.tools) return error("/init needs tools (/tools) for AGENTS.md"), true;
        run_turn("Read this project (build files, README, main source directories) and write a concise AGENTS.md in "
                 "the working directory for coding agents: how to build and test, code layout, conventions to follow. "
                 "Under 40 lines, no filler. Use the write tool.");
        if (is_file("AGENTS.md") && !msgs.empty()) msgs[0].set("content", system_prompt());
    } else if (cmd == "/cd") {
        if (rest.empty()) return printf("%s\n", cwd().c_str()), true;
        if (!is_dir(expand_home(rest)) || chdir(expand_home(rest).c_str()) != 0)
            return error("not a directory: " + rest), true;
        if (!msgs.empty()) msgs[0].set("content", system_prompt());  // it embeds the cwd and its AGENTS.md
        note("cwd: " + cwd());
    } else if (cmd == "/tools") {
        cfg.tools = !cfg.tools;
        if (!msgs.empty()) msgs[0].set("content", system_prompt());
        note(cfg.tools ? "tools on" : "tools off (plain chat)");
    } else if (cmd == "/yes" || cmd == "/yolo") {
        cfg.yes = !cfg.yes, cfg.plan = false;
        note(cfg.yes ? "auto-approve on: only destructive commands (rm, sudo, git push, ...) still ask" : "auto-approve off");
    } else if (cmd == "/plan") {
        cfg.plan = !cfg.plan, cfg.yes = false;
        note(cfg.plan ? "plan mode on: read and search only" : "plan mode off");
    } else if (cmd == "/think") {
        cfg.think = !cfg.think;
        note(cfg.think ? "showing reasoning" : "hiding reasoning");
    } else if (cmd == "/undo") {
        std::vector<std::string> done = tool_undo(err);
        for (auto& p : done)
            note("restored " + p);
        if (!err.empty())
            error(err);
        else if (done.empty())
            note("nothing to undo (only write/edit changes are tracked, not bash or sub-agents)");
    } else if (cmd == "/diff") {
        int rc = run_attached({"git", "diff", g_color_out ? "--color=always" : "--no-color"});
        if (rc == 127)
            error("git not found");
        else if (rc)
            error("not a git repository");
    } else if (cmd == "/save") {
        std::string path = a.size() > 1 ? expand_home(a[1]) : "";
        if (path.empty()) {
            char buf[64];
            time_t t = time(nullptr);
            strftime(buf, sizeof buf, "clil-%Y%m%d-%H%M%S.md", localtime(&t));
            path = buf;
        }
        if (save_markdown(msgs, path, err) && save_json(msgs, path, err))
            note("saved " + path);
        else
            error(err);
    } else if (cmd == "/resume") {
        std::vector<Json> loaded;
        if (!load_conversation(a.size() > 1 ? expand_home(a[1]) : "", loaded, err)) return error(err), true;
        reset_conversation();
        msgs.insert(msgs.end(), loaded.begin(), loaded.end());
        note(fmt("resumed %s", plural(loaded.size(), "message").c_str()));
    } else if (cmd == "/retry") {
        size_t i = msgs.size();
        while (i > 1 && (msgs[i - 1]["role"].str() != "user" || starts_with(msgs[i - 1]["content"].str(), kNudge)))
            --i;
        if (i <= 1) return note("nothing to retry"), true;
        std::string text = msgs[i - 1]["content"].str();
        if (ends_with(text, kPlanNote)) text.resize(text.size() - strlen(kPlanNote));  // run_turn adds it if still on
        msgs.resize(i - 1);  // back to the prefix LM Studio has cached
        ctx_used = -1, ctx_used_msgs = 0;
        run_turn(text);
    } else {
        error("unknown command " + a[0] + " (see /help)");
    }
    return true;
}

// ------------------------------------------------------------- completion & mentions

static void complete_path(const std::string& word, std::vector<std::string>& out) {
    std::string w = expand_home(word);
    size_t slash = w.find_last_of('/');
    std::string dir = slash == std::string::npos ? "." : w.substr(0, slash + 1);
    std::string base = slash == std::string::npos ? w : w.substr(slash + 1);
    std::string shown_dir = slash == std::string::npos ? "" : word.substr(0, word.find_last_of('/') + 1);
    DIR* d = opendir(dir.empty() ? "/" : dir.c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == ".." || n.compare(0, base.size(), base) != 0) continue;
        if (n[0] == '.' && base.empty()) continue;
        out.push_back(shown_dir + n + (is_dir(dir + n) ? "/" : ""));
    }
    closedir(d);
    std::sort(out.begin(), out.end());
}

void App::complete(const std::string& buf, size_t& start, std::vector<std::string>& out) {
    size_t sp = buf.find_last_of(" \t\n");
    start = sp == std::string::npos ? 0 : sp + 1;
    std::string word = buf.substr(start);
    if (start == 0 && !word.empty() && word[0] == '/') {
        std::vector<std::pair<std::string, std::string>> items;
        menu(word, items);
        for (auto& i : items)
            out.push_back(i.first);
        for (const char* c : {"/quit", "/download"})  // aliases: Tab only, not in the menu
            if (starts_with(c, word.c_str())) out.push_back(c);
        return;
    }
    if (!word.empty() && word[0] == '@') {
        complete_path(word.substr(1), out);
        for (auto& o : out)
            o = "@" + o;
        return;
    }
    std::string first = buf.substr(0, buf.find(' '));
    if (first == "/model" || first == "/load" || first == "/unload") {
        if (models.empty()) {
            std::string err;
            refresh_models(err);
        }
        std::string w = lower(word);
        for (auto& m : models) {
            if (m.type == "embedding" && first != "/unload") continue;
            if (first == "/unload" && m.loaded.empty()) continue;
            if (lower(m.key).find(w) != std::string::npos) out.push_back(m.key);
        }
        if (first == "/unload" && starts_with("all", w.c_str())) out.push_back("all");
        return;
    }
    if (first == "/mcp") {
        for (auto& m : mcp_list())
            if (starts_with(m.name, word.c_str())) out.push_back(m.name);
        for (const char* c : {"connect", "disconnect"})
            if (starts_with(c, word.c_str())) out.push_back(c);
        return;
    }
    if (first == "/save") complete_path(word, out);
}

void App::menu(const std::string& word, std::vector<std::pair<std::string, std::string>>& out) const {
    for (auto& c : kCmds) {
        std::string name = std::string(c.usage).substr(0, strcspn(c.usage, " "));
        if (starts_with(name, word.c_str())) out.push_back({name, c.desc});
    }
}

std::string App::expand_mentions(const std::string& text) const {
    std::string files;
    size_t cap = tool_cap();
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '@' || (i > 0 && !isspace((unsigned char)text[i - 1]))) continue;
        size_t e = i + 1;
        while (e < text.size() && !isspace((unsigned char)text[e]))
            ++e;
        std::string path = text.substr(i + 1, e - i - 1);
        while (!path.empty() && strchr(",.;:!?)'\"", path.back()))
            path.pop_back();
        if (path.empty() || (!is_file(expand_home(path)) && !is_dir(expand_home(path)))) continue;
        ToolOutput o = run_read(path, 0, 0, cap);
        files += "\n\n<file path=\"" + path + "\">\n" + o.text + "\n</file>";
        note("  attached " + path + " (" + o.summary + ")");
    }
    return text + files;
}
