// Unit tests: `make test`. Includes a throwaway local HTTP server to exercise
// streaming (SSE over chunked encoding) without LM Studio.
#include "app.hpp"
#include "http.hpp"
#include "json.hpp"
#include "lmstudio.hpp"
#include "mcp.hpp"
#include "state.h"
#include "term.hpp"
#include "tools.hpp"
#include "util.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static int g_fail = 0, g_pass = 0;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if (cond)                                                           \
            ++g_pass;                                                       \
        else {                                                              \
            ++g_fail;                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                   \
    } while (0)
#define CHECK_EQ(a, b)                                                                                        \
    do {                                                                                                      \
        auto va = (a);                                                                                        \
        auto vb = (b);                                                                                        \
        if (va == vb)                                                                                         \
            ++g_pass;                                                                                         \
        else {                                                                                                \
            ++g_fail;                                                                                         \
            fprintf(stderr, "FAIL %s:%d: %s == %s\n  got:  [%s]\n  want: [%s]\n", __FILE__, __LINE__, #a, #b, \
                    std::string(va).c_str(), std::string(vb).c_str());                                        \
        }                                                                                                     \
    } while (0)

// ------------------------------------------------------------------ fake server

struct Server {
    Endpoint ep;
    pid_t pid = -1;
    int req_fd = -1;
    std::string requests() {  // everything the client sent, after the server exits
        int st;
        waitpid(pid, &st, 0);
        std::string s;
        char b[4096];
        ssize_t n;
        while ((n = read(req_fd, b, sizeof b)) > 0)
            s.append(b, (size_t)n);
        close(req_fd);
        return s;
    }
};

// Answers one connection per entry in `responses`, writing each response in the given pieces.
static Server serve(const std::vector<std::vector<std::string>>& responses) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(ls, (sockaddr*)&a, sizeof a);
    listen(ls, 4);
    socklen_t al = sizeof a;
    getsockname(ls, (sockaddr*)&a, &al);
    int pfd[2];
    if (pipe(pfd) != 0) abort();
    Server s;
    s.ep.port = std::to_string(ntohs(a.sin_port));
    s.pid = fork();
    if (s.pid == 0) {
        close(pfd[0]);
        for (auto& pieces : responses) {
            int c = accept(ls, nullptr, nullptr);
            std::string req;
            char buf[4096];
            for (;;) {
                ssize_t n = read(c, buf, sizeof buf);
                if (n <= 0) break;
                req.append(buf, (size_t)n);
                size_t he = req.find("\r\n\r\n");
                if (he == std::string::npos) continue;
                size_t cl = 0, p = req.find("Content-Length: ");
                if (p != std::string::npos) cl = (size_t)atoi(req.c_str() + p + 16);
                if (req.size() >= he + 4 + cl) break;
            }
            req += "\n----\n";
            if (write(pfd[1], req.data(), req.size()) < 0) _exit(1);
            for (auto& piece : pieces) {
                if (write(c, piece.data(), piece.size()) < 0) break;
                usleep(1000);
            }
            close(c);
        }
        _exit(0);
    }
    close(ls);
    close(pfd[1]);
    s.req_fd = pfd[0];
    return s;
}

static std::vector<std::string> split_every(const std::string& wire, size_t n) {
    std::vector<std::string> out;
    for (size_t i = 0; i < wire.size(); i += n)
        out.push_back(wire.substr(i, n));
    return out;
}

static std::vector<std::string> sse_response(const std::vector<std::string>& events, size_t chunk, size_t piece) {
    std::string body;
    for (auto& e : events)
        body += "data: " + e + "\n\n";
    body += "data: [DONE]\n\n";
    std::string wire = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n";
    for (size_t i = 0; i < body.size(); i += chunk) {
        std::string c = body.substr(i, chunk);
        wire += fmt("%zx\r\n", c.size()) + c + "\r\n";
    }
    wire += "0\r\n\r\n";
    return split_every(wire, piece);
}

static std::vector<std::string> json_response(int status, const std::string& body) {
    return {fmt("HTTP/1.1 %d X\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n", status, body.size()) +
            body};
}

// ------------------------------------------------------------------ tests

static void test_json() {
    Json j;
    CHECK(Json::parse(R"({"a":1,"b":[true,false,null],"c":"x\ny","d":-2.5,"e":1e3})", j));
    CHECK_EQ(j.dump(), std::string(R"({"a":1,"b":[true,false,null],"c":"x\ny","d":-2.5,"e":1000})"));
    CHECK(j["b"][1].is_bool() && !j["b"][1].boolean(true));
    CHECK(j["missing"]["deeper"][3].is_null());
    CHECK_EQ(j["c"].str(), std::string("x\ny"));

    CHECK(Json::parse(R"("café 😀")", j));
    CHECK_EQ(j.str(), std::string("café 😀"));
    CHECK(Json::parse(R"("\ud83d")", j));  // lone surrogate
    CHECK_EQ(j.str(), std::string("\xEF\xBF\xBD"));

    std::string err;
    CHECK(!Json::parse("{\"a\":}", j, &err) && !err.empty());
    CHECK(!Json::parse("[1,2", j));
    CHECK(!Json::parse("{} x", j));
    CHECK(!Json::parse(std::string(1000, '['), j));  // depth limit, no stack overflow

    std::string q;
    json_quote(q, std::string("a\"b\\c\x01\xff", 7));
    CHECK_EQ(q, std::string("\"a\\\"b\\\\c\\u0001\xEF\xBF\xBD\""));

    Json o = Json::object();
    o.set("k", 1).set("k", "two").set("n", 0.7);
    CHECK_EQ(o.dump(), std::string(R"({"k":"two","n":0.7})"));
    CHECK(o.erase("k") && !o.has("k"));
}

static void test_always_key() {
    auto bash = [](const char* c) {
        Json a = Json::object();
        a.set("command", c);
        return tool_always_key("bash", a);
    };
    CHECK_EQ(bash("ls -la"), std::string("bash:ls"));
    CHECK_EQ(bash("rm -rf x"), std::string(""));
    CHECK_EQ(bash("ls; rm -rf ~"), std::string(""));
    CHECK_EQ(bash("git push --force"), std::string(""));
    CHECK_EQ(bash("git status"), std::string("bash:git status"));
    CHECK_EQ(bash("/usr/bin/git log -3"), std::string("bash:/usr/bin/git log"));
    CHECK_EQ(bash("./build/clil-test"), std::string("bash:./build/clil-test"));
    for (const char* c : {"git", "git -C . push", "git -c a=b status", "/usr/bin/git push", "git reset --hard",
                          "git clean -fd", "find . -delete", "env rm x", "xargs rm", "sh -c 'rm x'", "/bin/rm x", "\\rm x",
                          "RM x", "/bin/r? x", "FOO=1 rm x", "{rm,x}", "! rm x", ". ./x", "python3.12 -c 1", "mkfs.ext4 x", "shred x",
                          "sed -i s/a/b/ x", "\"a\x1b[2J\"", ""})
        CHECK_EQ(bash(c), std::string(""));
    CHECK(!path_outside_cwd("src/a.c"));
    CHECK(!path_outside_cwd(cwd() + "/a"));
    CHECK(path_outside_cwd("../x"));
    CHECK(path_outside_cwd("~/.zshrc"));
    CHECK(path_outside_cwd("src/../../x"));
    Json w = Json::object();
    w.set("path", "~/.zshrc");
    CHECK_EQ(tool_always_key("write", w), std::string(""));
    w = Json::object();
    w.set("file_path", "~/.zshrc");
    CHECK_EQ(tool_always_key("write", w), std::string(""));
}

static void test_bash_destructive() {
    for (const char* c :
         {"rm x", "cd x && rm y", "ls;rm y", "xargs rm", "find . -exec rm {} \\;", "/bin/rm x", "RM x", "r\\m x", "'rm' x",
          "r\"\"m x", "r\\\nm x", "sh -c 'rm x'", "echo $(rm x)", "echo `rm x`", "(rm x)", "a\nrm x", "FOO=1 rm x", "rmdir x",
          "dd if=a of=b", "mkfs /dev/x", "mkfs.ext4 /dev/x", "shred x", "sudo ls", "doas ls", "find . -name '*.o' -delete",
          "find . \\( -name a -o -name b \\) -delete", "git push", "/usr/bin/git push", "git reset --hard", "git clean -fd",
          "git restore .", "git -C dir push", "git -C 'my dir' push", "git -c a=b push", "git --no-pager push",
          "git \\\n  push", "git -C $(git rev-parse --show-toplevel) push", "git status && git push"})
        CHECK_EQ(std::string(bash_destructive(c) ? "" : c), std::string(""));  // prints the command that was missed
    for (const char* c :
         {"", "ls -la", "docker run --rm x", "ls farm", "cat rm.txt", "make clean", "npm run reset", "echo add", "mv a b",
          "find . -name x", "rsync --delete a b", "git status", "git add clean", "git commit -m 'reset the push state'",
          "git stash push", "git -C dir status && make clean", "git log; echo push", "git", "\\"})
        CHECK_EQ(std::string(bash_destructive(c) ? c : ""), std::string(""));
}

static void test_skills(const std::string& dir) {
    std::string err;
    make_dirs(dir + "/s/demo");
    write_file(dir + "/s/demo/SKILL.md", "---\nname: demo\ndescription: \"does demo\"\n---\nbody\n", err);
    make_dirs(dir + "/s/bare");
    write_file(dir + "/s/bare/SKILL.md", "no frontmatter", err);
    auto sk = list_skills({dir + "/s", dir + "/missing"});
    CHECK(sk.size() == 2);
    CHECK(sk.size() == 2 && sk[0].name == "bare" && sk[0].desc.empty());
    CHECK(sk.size() == 2 && sk[1].name == "demo" && sk[1].desc == "does demo");
}

static void test_util() {
    CHECK_EQ(clean_terminal_output("a\x1b[31mred\x1b[0m\n10%\r50%\r100%\nend\r\n"), std::string("ared\n100%\nend\n"));
    CHECK_EQ(clean_terminal_output("\x1b]0;title\x07ok"), std::string("ok"));
    std::string big;
    for (int i = 0; i < 1000; ++i)
        big += fmt("line %d\n", i);
    std::string ht = head_tail(big, 400);
    CHECK(ht.size() < 500 && starts_with(ht, "line 0\n") && ends_with(ht, "line 999\n"));
    CHECK(ht.find("omitted") != std::string::npos);
    auto a = split_args(R"(load "my model" 'x y' z\ w)");
    CHECK(a.size() == 4 && a[1] == "my model" && a[2] == "x y" && a[3] == "z w");
    CHECK_EQ(utf8_clip("héllo", 2), std::string("h…"));
    CHECK_EQ(utf8_clean("ok\xc3"), std::string("ok\xEF\xBF\xBD"));
    CHECK_EQ(human_ctx(4096), std::string("4k"));
    CHECK_EQ(human_ctx(32768), std::string("32k"));
    CHECK_EQ(human_tokens(1234), std::string("1.2k"));
    CHECK_EQ(plural(1, "line"), std::string("1 line"));
    CHECK_EQ(plural(3, "entry", "entries"), std::string("3 entries"));

    Endpoint ep;
    std::string err;
    CHECK(parse_endpoint("http://10.0.0.5:5555/v1", ep, err) && ep.host == "10.0.0.5" && ep.port == "5555");
    CHECK(parse_endpoint("[::1]:1235", ep, err) && ep.host == "::1" && ep.port == "1235");
    CHECK(parse_endpoint("studio.local", ep, err) && ep.host == "studio.local" && ep.port == "1235");
    CHECK(!ep.anthropic && parse_endpoint("anthropic://localhost:8080", ep, err) && ep.anthropic && ep.port == "8080");
    CHECK(!parse_endpoint("https://x:1", ep, err));
    CHECK(!parse_endpoint("host:abc", ep, err));
}

static void test_stream_chat() {
    std::vector<std::string> ev = {
        R"({"choices":[{"index":0,"delta":{"role":"assistant","reasoning_content":"hmm "}}]})",
        R"({"choices":[{"index":0,"delta":{"content":"Hel"}}]})",
        R"({"choices":[{"index":0,"delta":{"content":"lo wörld"}}]})",
        R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"abc","type":"function","function":{"name":"bash","arguments":""}}]}}]})",
        R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"{\"command\":"}}]}}]})",
        R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"ls\"}"}}]}}]})",
        R"({"choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]})",
        R"({"choices":[],"usage":{"prompt_tokens":155,"completion_tokens":23}})",
    };
    Server s = serve({sse_response(ev, 7, 5)});
    LMStudio lm;
    lm.ep = s.ep;
    std::string seen, thought;
    ChatEvents cb;
    cb.content = [&](const std::string& t) { seen += t; };
    cb.reasoning = [&](const std::string& t) { thought += t; };
    ChatReply r = lm.chat(R"({"model":"m","messages":[],"stream":true})", cb);
    std::string req = s.requests();
    CHECK(r.error.empty());
    CHECK_EQ(r.content, std::string("Hello wörld"));
    CHECK_EQ(seen, std::string("Hello wörld"));
    CHECK_EQ(thought, std::string("hmm "));
    CHECK(r.calls.size() == 1);
    if (r.calls.size() == 1) {
        CHECK_EQ(r.calls[0].id, std::string("abc"));
        CHECK_EQ(r.calls[0].name, std::string("bash"));
        CHECK_EQ(r.calls[0].args, std::string(R"({"command":"ls"})"));
    }
    CHECK_EQ(r.finish, std::string("tool_calls"));
    CHECK(r.prompt_tokens == 155 && r.completion_tokens == 23);
    CHECK(req.find("POST /v1/chat/completions HTTP/1.1") != std::string::npos);
    CHECK(req.find("Accept: text/event-stream") != std::string::npos);

    // errors come back as JSON with a non-2xx status
    Server e = serve({json_response(400, R"({"error":{"message":"No models loaded.","type":"x"}})")});
    lm.ep = e.ep;
    r = lm.chat("{}", ChatEvents{});
    e.requests();
    CHECK_EQ(r.error, std::string("No models loaded."));

    // a stream that just ends is an error, unless finish_reason already arrived ([DONE] alone: see answer_sse)
    std::string cut = "HTTP/1.1 200 OK\r\n\r\ndata: " + ev[1] + "\n\n";
    Server t = serve({{cut}, {cut + R"(data: {"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]})"}});
    lm.ep = t.ep;
    r = lm.chat("{}", ChatEvents{});
    CHECK(!r.error.empty());
    CHECK_EQ(r.content, std::string("Hel"));
    r = lm.chat("{}", ChatEvents{});
    t.requests();
    CHECK_EQ(r.error, std::string());
    CHECK_EQ(r.content, std::string("Hel"));

    // nothing listening
    lm.ep.port = "1";
    r = lm.chat("{}", ChatEvents{});
    CHECK(r.error.find("cannot connect") != std::string::npos);
}

static void test_models() {
    const char* v1 = R"({"models":[
      {"type":"llm","key":"qwen/qwen3-1.7b","display_name":"Qwen3","architecture":"qwen3","quantization":{"name":"Q6_K"},
       "size_bytes":1673178160,"params_string":"1.7B","max_context_length":32768,"format":"gguf",
       "capabilities":{"vision":false,"trained_for_tool_use":true},
       "loaded_instances":[{"id":"qwen/qwen3-1.7b","config":{"context_length":4096}}]},
      {"type":"embedding","key":"nomic","loaded_instances":[],"max_context_length":2048}]})";
    Server s = serve({json_response(200, v1)});
    App app;
    app.lm.ep = s.ep;
    std::string err;
    CHECK(app.refresh_models(err));
    s.requests();
    CHECK(app.lm.api == 1 && app.models.size() == 2);
    if (app.models.size() == 2) {
        const ModelInfo& m = app.models[0];
        CHECK(m.tools && m.max_ctx == 32768 && m.loaded.size() == 1 && m.loaded[0].second == 4096);
        CHECK_EQ(m.quant, std::string("Q6_K"));
    }
    app.pick_default_model();
    CHECK_EQ(app.cfg.model, std::string("qwen/qwen3-1.7b"));
    CHECK(app.ctx_len == 4096);
    CHECK(app.find_model("QWEN3") == &app.models[0]);  // fuzzy, case-insensitive
    CHECK(app.find_model("nothing-like-this", &err) == nullptr && !err.empty());

    // LM Studio < 0.4: v1 is an "unexpected endpoint" (200 OK!), v0 works
    const char* v0 = R"({"data":[{"id":"llama-3.2-3b","type":"llm","arch":"llama","compatibility_type":"mlx",
      "quantization":"4bit","state":"loaded","max_context_length":131072,"loaded_context_length":8192,
      "capabilities":["tool_use"]}]})";
    Server o = serve({json_response(200, R"J({"error":"Unexpected endpoint or method. (GET /api/v1/models)"})J"),
                      json_response(200, v0)});
    app.lm.ep = o.ep;
    CHECK(app.refresh_models(err));
    o.requests();
    CHECK(app.lm.api == 0 && app.models.size() == 1);
    if (!app.models.empty()) CHECK(app.models[0].tools && app.models[0].loaded[0].second == 8192);
}

static std::vector<std::string> answer_sse(const std::string& text);

static void test_ollama() {
    const char* tags = R"({"models":[{"name":"qwen3:8b","size":5200000000,"details":{"parameter_size":"8.2B","quantization_level":"Q4_K_M"}},
                                     {"name":"nomic-embed-text:latest","size":1,"details":{}}]})";
    auto none = json_response(404, "404 page not found"), list = json_response(200, tags);
    auto idle = json_response(200, R"({"models":[]})");
    auto busy = json_response(200, R"({"models":[{"name":"qwen3:8b","context_length":16384}]})");
    auto ok = json_response(200, R"({"done":true})");
    // detected after two 404s; the first message loads the model, and /api/ps then tells its context length
    Server s = serve({none, none, list, idle, list, idle, list, idle, ok, list, busy, answer_sse("hi"), ok});
    App app;
    app.lm.ep = s.ep;
    std::string err;
    CHECK(app.refresh_models(err));
    CHECK(app.lm.api == 3 && app.models.size() == 2);
    app.pick_default_model();  // the only chat model
    CHECK_EQ(app.cfg.model, std::string("qwen3:8b"));
    app.reset_conversation();
    CHECK(app.run_turn("hello") == 0);
    CHECK(app.ctx_len == 16384);
    CHECK(app.lm.unload("qwen3:8b", err) == 1);
    Json res;
    CHECK(app.lm.download("x", res, err) == -1);  // no request
    std::string req = s.requests();
    CHECK(req.find(R"({"model":"qwen3:8b","echo_load_config":true})") != std::string::npos);
    CHECK(req.find("POST /v1/chat/completions") != std::string::npos);
    CHECK(req.find(R"("keep_alive":0)") != std::string::npos);
}

static void test_openai() {
    auto none = json_response(404, "{}");
    Server s = serve({none, none, none, json_response(200, R"({"data":[{"id":"m","max_model_len":32768}]})")});
    App app;
    app.lm.ep = s.ep;
    app.lm.ep.token = "key";
    std::string err;
    CHECK(app.refresh_models(err) && app.lm.api == 2);
    app.pick_default_model();
    CHECK(app.cfg.model == "m" && app.ctx_len == 32768);
    CHECK(s.requests().find("Authorization: Bearer key") != std::string::npos);
}

static void test_anthropic() {
    auto sse = [](const std::vector<std::string>& ev) { return sse_response(ev, 9, 7); };
    std::string args = Json(R"({"command":"echo a-)" "$((40+2))" R"("})").dump();
    Server s = serve({
        json_response(200, R"({"data":[{"type":"model","id":"claude-x","max_input_tokens":200000}]})"),
        sse({R"({"type":"message_start","message":{"usage":{"input_tokens":10,"cache_read_input_tokens":90,"output_tokens":1}}})",
             R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})",
             R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"hmm"}})",
             R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"Let me look."}})",
             R"({"type":"content_block_start","index":2,"content_block":{"type":"tool_use","id":"t1","name":"bash","input":{}}})",
             R"({"type":"content_block_delta","index":2,"delta":{"type":"input_json_delta","partial_json":)" + args + "}}",
             R"({"type":"content_block_start","index":3,"content_block":{"type":"tool_use","id":"t2","name":"bash","input":{}}})",
             R"({"type":"content_block_delta","index":3,"delta":{"type":"input_json_delta","partial_json":)" + args + "}}",
             R"({"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":20}})",
             R"({"type":"message_stop"})"}),
        sse({R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"done"}})",
             R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":2}})"}),
        sse({R"({"type":"message_delta","delta":{"stop_reason":"max_tokens"},"usage":{"output_tokens":2}})"}),
        sse({R"({"type":"message_delta","delta":{"stop_reason":"refusal"},"usage":{"output_tokens":2}})"}),
        sse({R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})"}),
    });
    App app;
    app.lm.ep = s.ep;
    app.lm.ep.token = "key";
    app.lm.ep.anthropic = true;
    app.cfg.yes = true;
    std::string err;
    CHECK(app.refresh_models(err));
    app.pick_default_model();
    CHECK(app.cfg.model == "claude-x" && app.ctx_len == 200000);
    app.reset_conversation();
    CHECK(app.run_turn("go") == 0);
    CHECK_EQ(app.msgs.back()["content"].str(), std::string("done"));
    CHECK(app.stats.prompt == 100 && app.stats.completion == 22);
    CHECK_EQ(app.lm.chat("{}", ChatEvents{}).finish, std::string("length"));
    CHECK(!app.lm.chat("{}", ChatEvents{}).error.empty());
    CHECK_EQ(app.lm.chat("{}", ChatEvents{}).error, std::string("Overloaded"));

    std::string req = s.requests();
    CHECK(req.find("x-api-key: key\r\n") != std::string::npos && req.find("Authorization") == std::string::npos);
    CHECK(req.find("anthropic-version: ") != std::string::npos && req.find("/v1/chat") == std::string::npos);
    // the second request: system on top, both results together in one user message
    size_t p = req.find("POST /v1/messages");
    p = req.find("\r\n\r\n", req.find("POST /v1/messages", p + 1));
    Json b;
    CHECK(p != std::string::npos && Json::parse(req.substr(p + 4, req.find("\n----\n", p) - p - 4), b));
    CHECK(b["system"].is_str() && b["max_tokens"].integer() == 32000 && b["stream_options"].is_null());
    CHECK(b["tools"][0]["input_schema"].is_obj() && b["tools"][0]["name"].is_str());
    const Json& m = b["messages"];
    CHECK(m.size() == 3);
    CHECK_EQ(m[0].dump(), std::string(R"({"role":"user","content":[{"type":"text","text":"go"}]})"));
    CHECK(m[1]["content"].size() == 3 && m[1]["content"][1]["input"]["command"].is_str());
    CHECK(m[2]["role"].str() == "user" && m[2]["content"].size() == 2);
    CHECK_EQ(m[2]["content"][1]["tool_use_id"].str(), std::string("t2"));
    CHECK(m[2]["content"][0]["content"].str().find("a-42") != std::string::npos);
}

static void test_tools(const std::string& dir) {
    std::string f = dir + "/a.txt", err;
    write_file(f, "one\n    two  \nthree\nthree\n", err);

    ToolOutput o = run_edit(f, "one\n", "ONE\n");
    CHECK(!o.error);
    o = run_edit(f, "three", "3");
    CHECK(o.error && o.text.find("2 times") != std::string::npos);
    o = run_edit(f, "  two\n", "TWO\n");  // indentation differs: fuzzy line match
    CHECK(!o.error);
    o = run_edit(f, "nope", "x");
    CHECK(o.error && o.text.find("not found") != std::string::npos);
    CHECK(o.text.find("NOT changed") != std::string::npos && o.text.find("three\n") != std::string::npos);
    std::string data;
    read_file(f, data, err);
    CHECK_EQ(data, std::string("ONE\nTWO\nthree\nthree\n"));

    o = run_read(f, 2, 2, 10000);
    CHECK_EQ(o.text, std::string("2│TWO\n3│three\n[lines 2-3 of 4; continue with offset=4]"));
    o = run_edit(f, "3│three\n4│three\n", "3│three\n4│THREE\n");  // numbered copy from read still works
    CHECK(!o.error);
    read_file(f, data, err);
    CHECK_EQ(data, std::string("ONE\nTWO\nthree\nTHREE\n"));
    CHECK(o.text.find("4│THREE") != std::string::npos);  // edit shows the changed lines
    o = run_insert(f, 0, "top");
    CHECK(!o.error && o.text.find("1│top") != std::string::npos);
    o = run_insert(f, 5, "end\n");  // after the last line (now 5 lines)
    CHECK(!o.error);
    o = run_insert(f, 3, "9│mid");
    CHECK(!o.error);
    read_file(f, data, err);
    CHECK_EQ(data, std::string("top\nONE\nTWO\nmid\nthree\nTHREE\nend\n"));
    o = run_edits(f, {{"mid", "MID"}, {"nope", "x"}});  // one bad edit: nothing is applied
    CHECK(o.error && o.text.find("edit 2 of 2") != std::string::npos);
    read_file(f, data, err);
    CHECK_EQ(data, std::string("top\nONE\nTWO\nmid\nthree\nTHREE\nend\n"));
    o = run_edits(f, {{"mid", "MID"}, {"end", "END"}});
    CHECK(!o.error);
    read_file(f, data, err);
    CHECK_EQ(data, std::string("top\nONE\nTWO\nMID\nthree\nTHREE\nEND\n"));
    {
        Json call;
        Json::parse("{\"path\":\"" + f + "\",\"edits\":[{\"old_string\":\"mid\",\"new_string\":\"MID\"},{\"old_string\":\"end\"}]}", call);
        o = tool_run("edit", call, 4000, 5);
        CHECK(o.error && o.text.find("edits[1]") != std::string::npos);
    }
    {
        Json none;
        Json::parse("{}", none);
        o = tool_run("read", none, 1000, 5);
        CHECK(o.error && o.text.find("NO arguments") != std::string::npos && o.text.find("\"path\"") != std::string::npos);
    }
    {
        Json odd;
        Json::parse("{\"filepath\":\"" + f + "\"}", odd);  // invented argument name still works
        o = tool_run("read", odd, 1000, 5);
        CHECK(!o.error && o.text.find("ONE") != std::string::npos);
        Json::parse("{\"target\":1}", odd);
        o = tool_run("read", odd, 1000, 5);
        CHECK(o.error && o.text.find("you sent: target") != std::string::npos);
    }
    o = run_insert(f, 99, "x");
    CHECK(o.error && o.text.find("NOT changed") != std::string::npos);
    o = run_read(f, 0, 0, 10);  // byte cap
    CHECK(o.text.find("continue with offset=") != std::string::npos);
    o = run_read(dir, 0, 0, 10000);
    CHECK(o.text.find("a.txt") != std::string::npos);
    o = run_read(dir + "/missing", 0, 0, 1000);
    CHECK(o.error);

    Json args;
    Json::parse("{\"path\":\"" + dir + "/sub/dir/b.txt\",\"content\":\"hi\\n\"}", args);
    o = tool_run("write", args, 1000, 5);
    CHECK(!o.error && is_file(dir + "/sub/dir/b.txt"));
    Json::parse(R"({"cmd":"echo alias"})", args);  // argument alias
    o = tool_run("bash", args, 1000, 5);
    CHECK(o.text.find("alias") != std::string::npos);
    o = run_search("alia+s", dir, "*.txt", false, 1000);
    CHECK(!o.error && o.text.find("b.txt") == std::string::npos);  // b.txt holds "hi"
    o = run_search("HI", dir, "*.txt", true, 1000);
    CHECK(o.text.find("b.txt:1:hi") != std::string::npos);
    o = run_search("", dir, "b.*", false, 1000);
    CHECK(o.text.find("b.txt") != std::string::npos);
    o = run_search("^h\\w\\b", dir, "*.txt", false, 1000);
    CHECK(o.text.find("b.txt:1:hi") != std::string::npos);
    o = run_search("^\\d+$", dir, "*.txt", false, 1000);
    CHECK(o.text == "(no matches)");
    o = run_search("(", dir, "", false, 1000);
    CHECK(o.error);

    // edit after an outside change since the last read gets a note, once
    std::string sf = dir + "/stale.txt";
    write_file(sf, "alpha\n", err);
    run_read(sf, 0, 0, 1000);
    write_file(sf, "alpha\nbeta\n", err);  // changed outside clil
    o = run_edit(sf, "alpha", "ALPHA");
    CHECK(!o.error && o.text.find("changed since") != std::string::npos);
    o = run_edit(sf, "beta", "BETA");
    CHECK(!o.error && o.text.find("changed since") == std::string::npos);

    // ignored: built-in names and the root .gitignore
    std::string ig = dir + "/ig";
    write_file(ig + "/.gitignore", "# c\nout/\n*.log\n!keep.log\n", err);
    for (const char* n : {"keep.txt", "out/x.txt", "a.log", ".venv/y.txt", "src/z.txt"})
        write_file(ig + "/" + n, "needle\n", err);
    o = run_search("needle", ig, "", false, 1000);
    CHECK(o.text.find("keep.txt") != std::string::npos && o.text.find("src/z.txt") != std::string::npos);
    CHECK(o.text.find("out") == std::string::npos && o.text.find("a.log") == std::string::npos &&
          o.text.find(".venv") == std::string::npos);
    o = tool_run("nope", args, 1000, 5);
    CHECK(o.error);

    o = run_bash("printf 'a\\nb\\n'; exit 3", 1000, 5);
    CHECK_EQ(o.text, std::string("a\nb\n[exit 3]"));
    CHECK(o.error);
    double t0 = now_secs();
    o = run_bash("sleep 10", 1000, 1);
    CHECK(now_secs() - t0 < 5 && o.text.find("timed out") != std::string::npos);
    t0 = now_secs();
    o = run_bash("sleep 30 >/dev/null 2>&1 & echo started", 1000, 20);  // background job must not hang us
    CHECK(now_secs() - t0 < 3 && o.text.find("started") != std::string::npos);
    o = run_bash("seq 1 100000", 2000, 10);
    CHECK(o.text.size() < 2200 && o.text.find("100000") != std::string::npos);

    for (const char* c : {"kill -SEGV $$", "sh -c 'kill -SEGV $$'; exit $?"}) {  // the shell itself, or its child
        o = run_bash(c, 1000, 5);
        CHECK(o.text.find("[exit 139]") != std::string::npos && o.text.find("-fsanitize=address") != std::string::npos);
        CHECK(starts_with(o.summary, "exit 139"));
    }
    CHECK(run_bash("echo AddressSanitizer; kill -ABRT $$", 1000, 5).text.find("-fsanitize") == std::string::npos);
    CHECK(run_bash("kill -TERM $$", 1000, 5).text.find("crashed") == std::string::npos);
    o = run_bash("PATH=/nonexistent; timeout 5 ls", 1000, 7);  // no timeout on any system
    CHECK(o.text.find("[exit 127]") != std::string::npos && o.text.find("after 7s") != std::string::npos);
    CHECK_EQ(run_bash("exit 127", 1000, 7).text, std::string("(no output) [exit 127]"));
}

// "private/tmp/x/a.txt" while in /private/tmp/x: the model dropped the leading slash.
static void test_slashless_path(const std::string& dir) {
    std::string old = cwd(), err, s, shown;
    CHECK(make_dirs(dir + "/slash/work") && chdir((dir + "/slash/work").c_str()) == 0);
    std::string root = cwd(), bare = root.substr(1), top = bare.substr(0, bare.find('/'));
    Json a = Json::object();
    auto run = [&](const char* tool, const std::string& path) {
        a.set("path", path).set("content", "needle").set("pattern", "needle");
        return tool_run(tool, a, 1000, 5);
    };
    tool_new_turn();
    CHECK(!run("write", bare + "/sub/a.txt").error && is_file("sub/a.txt") && !is_dir(top));
    CHECK_EQ(tool_path(a, shown), root + "/sub/a.txt");
    CHECK_EQ(tool_always_key("write", a), std::string("write"));
    CHECK(write_file("c.txt", "needle\n", err));
    CHECK_EQ(run("read", bare + "/c.txt").text, std::string("1│needle\n"));
    CHECK_EQ(run("read", bare).text, std::string("c.txt\nsub/\n"));
    CHECK_EQ(run("search", bare + "/c.txt").summary, std::string("1 match in 1 file"));
    CHECK(tool_undo(err).size() == 1 && !is_file("sub/a.txt"));

    // Leaving the directory is still outside, for the prompt and for --sandbox.
    a.set("path", bare + "/../../../../../etc/x");
    CHECK_EQ(tool_always_key("write", a), std::string(""));
    g_sandbox = true;
    CHECK(run("write", bare + "/../../../../../etc/clil-test").refused);
    CHECK(!run("write", bare + "/b.txt").error && is_file("b.txt"));
    g_sandbox = false;

    // A sibling that shares the name prefix is an ordinary relative path.
    a.set("path", bare + "2/a.txt");
    CHECK_EQ(tool_path(a, shown), root + "/" + bare + "2/a.txt");

    // The relative directory really exists: it wins, also for a new file in it.
    CHECK(write_file(bare + "/real.txt", "relative\n", err));
    CHECK_EQ(run("read", bare + "/real.txt").text, std::string("1│relative\n"));
    CHECK(!run("write", bare + "/new.txt").error && is_file(root + "/" + bare + "/new.txt") && !is_file("new.txt"));

    CHECK(chdir("/") == 0);
    a.set("path", "etc/x");
    CHECK_EQ(tool_path(a, shown), std::string("/etc/x"));
    CHECK(chdir("/usr") == 0);
    a.set("path", "usr/x");
    CHECK_EQ(tool_path(a, shown), std::string("/usr/usr/x"));
    CHECK(chdir(old.c_str()) == 0);
}

static void test_edit_layout(const std::string& dir) {
    std::string f = dir + "/layout.py", err, s;
    auto edit = [&](const char* file, const char* old_s, const char* new_s) {
        write_file(f, file, err);
        ToolOutput o = run_edit(f, old_s, new_s);
        read_file(f, s, err);
        return o.error ? "error: " + o.summary : s;
    };
    // The model left out the block's indentation: the result must still be valid Python.
    CHECK_EQ(edit("def f(x):\n    if x:\n        return 1\n    return 0\n", "if x:\n    return 1\n", "if x:\n    x += 1\n\n    return x\n"),
             std::string("def f(x):\n    if x:\n        x += 1\n\n        return x\n    return 0\n"));
    // ... or only that of the first line (and the file has a trailing space, so the exact match fails)
    CHECK_EQ(edit("    a \n    b\n", "a\n    b", "a\n    c"), std::string("    a\n    c\n"));
    // New text that is already indented like the file stays as it is.
    CHECK_EQ(edit("    a \n    b\n", "a\nb", "    a\n    c"), std::string("    a\n    c\n"));
    // CRLF files stay CRLF.
    CHECK_EQ(edit("a\r\nb\r\nc\r\n", "a\nb\n", "a\nx\ny\n"), std::string("a\r\nx\r\ny\r\nc\r\n"));
    CHECK_EQ(edit("  a\r\n  b\r\nc\r\n", "a\nb", "a\nx"), std::string("  a\r\n  x\r\nc\r\n"));
    CHECK_EQ(edit("a\nb\n", "b", "x\ny"), std::string("a\nx\ny\n"));
    write_file(f, "a\r\nb\r\n", err);
    CHECK(!run_insert(f, 1, "x\ny").error && read_file(f, s, err));
    CHECK_EQ(s, std::string("a\r\nx\r\ny\r\nb\r\n"));
}

static void test_search_tree(const std::string& dir) {
    std::string t = dir + "/tree", err, old = cwd();
    for (const char* n : {"/top.cpp", "/src/a.cpp", "/src/net/b.cpp", "/src/net/b.h", "/lib/c.cpp"})
        write_file(t + n, "needle\n", err);
    CHECK(chdir(t.c_str()) == 0);
    auto files = [](const char* glob) {
        std::string s = run_search("", "", glob, false, 4000).text;
        for (auto& c : s)
            if (c == '\n') c = ' ';
        return trim(s);
    };
    CHECK_EQ(files("**/*.cpp"), std::string("lib/c.cpp src/a.cpp src/net/b.cpp top.cpp"));
    CHECK_EQ(files("src/**/*.cpp"), std::string("src/a.cpp src/net/b.cpp"));
    CHECK_EQ(files("./src/*.h"), std::string("src/net/b.h"));
    CHECK_EQ(files("*.h"), std::string("src/net/b.h"));
    CHECK_EQ(files("[!t]*.cpp"), std::string("lib/c.cpp src/a.cpp src/net/b.cpp"));
    // Links to directories are not followed: this one would list every file dozens of times.
    CHECK(symlink("..", "src/up") == 0);
    CHECK_EQ(files("top.cpp"), std::string("top.cpp"));
    // Too big to search; sparse, so it takes no disk space.
    int fd = open("model.bin", O_WRONLY | O_CREAT, 0600);
    CHECK(fd >= 0 && ftruncate(fd, (off_t)3 << 30) == 0);
    close(fd);
    double t0 = now_secs();
    CHECK(run_search("needle", "", "", false, 4000).summary == "5 matches in 5 files");
    CHECK(now_secs() - t0 < 0.3);
    CHECK(unlink("model.bin") == 0 && chdir(old.c_str()) == 0);
}

static void test_sandbox(const std::string& dir) {
    // Outside the temp directories, so in the real home; the odd name must not alter the macOS profile.
    std::string base = std::string(getpwuid(getuid())->pw_dir) + "/.clil-sandbox-test-XXXXXX", old = cwd();
    CHECK(mkdtemp(&base[0]) != nullptr);
    std::string work = base + "/it's \"(a)\" b";
    CHECK(make_dirs(work) && chdir(work.c_str()) == 0);
    g_sandbox = true;
    ToolOutput o = run_bash("true", 1000, 5);
    if (o.text.find("no Landlock in this kernel") != std::string::npos ||
        o.text.find("built without Landlock") != std::string::npos ||
        o.text.find("sandbox_apply") != std::string::npos) {  // macOS: we already run inside a sandbox
        fprintf(stderr, "NOTE: no sandbox on this system; testing only that commands are refused\n");
        CHECK(o.error);
        CHECK(run_bash("echo x > in.txt", 1000, 5).error && !is_file("in.txt"));
    } else {
        CHECK_EQ(run_bash("echo x > a && mkdir d && mv a d/in.txt && cat d/in.txt", 1000, 5).text, std::string("x\n[exit 0]"));
        CHECK(!run_bash("echo x > '" + dir + "/sandbox.txt'", 1000, 5).error && is_file(dir + "/sandbox.txt"));
        CHECK(run_bash("echo x > ../out.txt", 1000, 5).error && !is_file(base + "/out.txt"));
        CHECK_EQ(run_bash("echo x > /dev/null; exit 3", 1000, 5).text, std::string("(no output) [exit 3]"));
        std::string t = getenv("TMPDIR") ? getenv("TMPDIR") : "";
        setenv("TMPDIR", (dir + "/missing").c_str(), 1);  // sandbox cannot be set up: nothing runs
        CHECK(run_bash("echo x > refused.txt", 1000, 5).error && !is_file("refused.txt"));
        t.empty() ? unsetenv("TMPDIR") : setenv("TMPDIR", t.c_str(), 1);
    }
    // write/edit/insert are checked by clil itself, on any system.
    tool_new_turn();
    auto change = [](const char* tool, const std::string& path) {
        Json a = Json::object();
        a.set("path", path), a.set("content", "new"), a.set("line", 0), a.set("old_string", "keep"), a.set("new_string", "new");
        return !tool_run(tool, a, 1000, 5).error;
    };
    std::string err, kept;
    CHECK(write_file(base + "/keep.txt", "keep\n", err));
    CHECK(symlink("..", "up") == 0 && symlink("../dangling.txt", "gone") == 0);
    CHECK(change("write", "new/dir/f.txt") && change("write", work + "/abs.txt") && change("write", dir + "/sandbox2.txt"));
    CHECK(change("insert", "abs.txt"));
    for (const char* tool : {"write", "edit", "insert"})
        for (const std::string& p : {std::string("../keep.txt"), base + "/keep.txt", std::string("up/keep.txt")})
            CHECK(!change(tool, p));
    for (const char* p : {"gone", "../n.txt", "up/n.txt", "../n/n.txt", "missing/../../n.txt"})
        CHECK(!change("write", p));
    CHECK(read_file(base + "/keep.txt", kept, err) && kept == "keep\n");
    CHECK(!is_file(base + "/dangling.txt") && !is_file(base + "/n.txt") && !is_dir(base + "/n"));
    g_sandbox = false;
    CHECK(change("write", "../keep.txt"));  // without the flag nothing changes
    tool_undo(err);  // or a later undo would bring this directory back
    CHECK(chdir(old.c_str()) == 0);
    run_attached({"rm", "-rf", base});
}

static void test_undo(const std::string& dir) {
    std::string f = dir + "/undo.txt", err, s;
    Json a = Json::object();
    a.set("path", f).set("content", "one\n");
    tool_new_turn();
    CHECK(!tool_run("write", a, 1000, 5).error);  // creates the file
    a.set("content", "two\n");
    CHECK(!tool_run("write", a, 1000, 5).error);  // same turn: still one backup, of "did not exist"
    tool_new_turn();
    Json e = Json::object();
    e.set("path", f).set("old_string", "two").set("new_string", "three");
    CHECK(!tool_run("edit", e, 1000, 5).error);
    CHECK(read_file(f, s, err) && s == "three\n");
    CHECK_EQ(std::to_string(tool_undo(err).size()), std::string("1"));
    CHECK(read_file(f, s, err) && s == "two\n");
    CHECK_EQ(std::to_string(tool_undo(err).size()), std::string("1"));
    CHECK(!is_file(f));
    tool_undo(err);  // older groups from the tests above may still be there; f stays gone
    CHECK(!is_file(f) && err.empty());

    // Relative paths, undone from another directory that has files with the same names.
    std::string old = cwd(), other = dir + "/undo-other";
    CHECK(make_dirs(other) && write_file(other + "/rel.txt", "other\n", err) && write_file(other + "/new.txt", "other\n", err));
    CHECK(write_file(dir + "/rel.txt", "before\n", err) && chdir(dir.c_str()) == 0);
    tool_new_turn();
    a.set("path", "rel.txt");
    CHECK(!tool_run("write", a, 1000, 5).error);
    a.set("path", "new.txt");
    CHECK(!tool_run("write", a, 1000, 5).error);
    CHECK(chdir(other.c_str()) == 0);
    CHECK_EQ(std::to_string(tool_undo(err).size()), std::string("2"));
    CHECK(read_file(dir + "/rel.txt", s, err) && s == "before\n" && !is_file(dir + "/new.txt"));
    CHECK(read_file("rel.txt", s, err) && s == "other\n" && is_file("new.txt"));
    CHECK(chdir(old.c_str()) == 0);
}

static void test_reply_helpers() {
    std::string block, varied;
    for (int i = 0; i < 200; ++i)
        block += (char)('a' + i % 26);
    for (int i = 0; i < 3000; ++i)
        varied += std::to_string(i) + ' ';
    std::string rep;
    for (int i = 0; i < 20; ++i)
        rep += block + std::to_string(i % 2);
    CHECK(looping(varied + rep));
    CHECK(!looping(varied));
    CHECK(!looping(block + block + block));
    CHECK_EQ(strip_think("<think>\nplan\n</think>\n\nAnswer"), std::string("Answer"));
    CHECK_EQ(strip_think("plan only\n</think>Answer"), std::string("Answer"));
    CHECK_EQ(strip_think("a<think>x</think>b<think>unfinished"), std::string("ab"));
    std::string c = "Sure.\n<tool_call>\n{\"name\": \"read\", \"arguments\": {\"path\": \"x\"}}\n</tool_call>";
    std::vector<ToolCall> calls;
    extract_text_tool_calls(c, calls);
    CHECK(calls.size() == 1 && calls[0].name == "read" && calls[0].args == R"({"path":"x"})");
    CHECK_EQ(c, std::string("Sure."));
    c = "[TOOL_REQUEST]{\"name\":\"bash\",\"arguments\":{\"command\":\"ls\"}}[END_TOOL_REQUEST]";
    calls.clear();
    extract_text_tool_calls(c, calls);
    CHECK(calls.size() == 1 && calls[0].name == "bash");
    c = "<tool_call>{\"name\":\"rm_rf\",\"arguments\":{}}</tool_call>";  // unknown tools stay text
    calls.clear();
    extract_text_tool_calls(c, calls);
    CHECK(calls.empty());
}

static Json msg(const char* role, const std::string& content) {
    Json m = Json::object();
    m.set("role", role).set("content", content);
    return m;
}

static void fill_history(App& app, int rounds, size_t out_size) {
    app.reset_conversation();
    for (int i = 0; i < rounds; ++i) {
        app.msgs.push_back(msg("user", fmt("step %d", i)));
        Json fn = Json::object();
        Json args = Json::object();
        args.set("path", "f.txt").set("content", std::string(out_size, 'w'));
        fn.set("name", "write").set("arguments", args.dump());
        Json tc = Json::object();
        tc.set("id", fmt("call%05d", i)).set("type", "function").set("function", fn);
        Json am = msg("assistant", "");
        am.set("tool_calls", Json::array().push(tc));
        app.msgs.push_back(am);
        Json tm = msg("tool", std::string(out_size, 'x'));
        tm.set("tool_call_id", fmt("call%05d", i));
        app.msgs.push_back(tm);
        app.msgs.push_back(msg("assistant", "done"));
    }
}

static void test_save_resume(const std::string& dir) {
    App a, b;
    fill_history(a, 2, 50);
    a.command("/save " + dir + "/chat.md");
    CHECK(is_file(dir + "/chat.md"));
    b.command("/resume " + dir + "/chat.md");
    CHECK(b.msgs.size() == a.msgs.size());
    CHECK_EQ(b.msgs[1].dump(), a.msgs[1].dump());
    CHECK_EQ(b.msgs[3].dump(), a.msgs[3].dump());
    CHECK_EQ(b.msgs[0].dump(), a.msgs[0].dump());  // system prompt is rebuilt
    b.command("/resume " + dir + "/missing.md");
    CHECK(b.msgs.size() == a.msgs.size());  // a failed resume keeps the conversation
    App c;
    c.reset_conversation();
    c.command("/retry");  // nothing to retry
    CHECK(c.msgs.size() == 1);
}

static void test_context_budget() {
    auto answer = [](const char* text) {
        return sse_response({std::string(R"({"choices":[{"index":0,"delta":{"content":")") + text + R"("}}]})",
                             R"({"choices":[],"usage":{"prompt_tokens":100,"completion_tokens":5}})"},
                            64, 4096);
    };
    // 1) trimming old tool output is enough
    Server s = serve({answer("ok")});
    App app;
    app.lm.ep = s.ep;
    app.lm.api = 2;  // skip model management
    app.cfg.model = "m";
    app.ctx_len = 8000;
    fill_history(app, 6, 2000);
    app.msgs[2].set("reasoning_content", "old thought");
    app.msgs.back().set("reasoning_content", "new thought");
    long long before = app.estimate_tokens();
    CHECK(app.run_turn("next") == 0);
    std::string req = s.requests();
    CHECK(app.estimate_tokens() < before);
    CHECK(req.find("trimmed to save context") != std::string::npos);
    CHECK(req.find("old thought") == std::string::npos && req.find("new thought") != std::string::npos);
    CHECK(req.find("Summarize our conversation") == std::string::npos);
    CHECK_EQ(app.msgs.back()["content"].str(), std::string("ok"));
    size_t intact = 0;
    for (auto& m : app.msgs)
        intact += m["role"].str() == "tool" && m["content"].str().size() == 2000;
    CHECK(intact == 3);  // the newest tool results are kept whole

    // 2) still too big: the model summarizes, then answers
    Server c = serve({answer("- summary of work"), answer("fine")});
    app.lm.ep = c.ep;
    app.ctx_len = 2000;
    fill_history(app, 6, 2000);
    CHECK(app.run_turn("next") == 0);
    req = c.requests();
    CHECK(req.find("Summarize our conversation") != std::string::npos);
    CHECK(app.msgs.size() == 5);
    if (app.msgs.size() == 5) {
        CHECK(app.msgs[1]["content"].str().find("- summary of work") != std::string::npos);
        CHECK_EQ(app.msgs[3]["content"].str(), std::string("next"));
        CHECK_EQ(app.msgs[4]["content"].str(), std::string("fine"));
    }

    // 3) /compact keeps the last two user turns verbatim
    Server k = serve({answer("- older work")});
    app.lm.ep = k.ep;
    app.ctx_len = 8000;
    fill_history(app, 6, 100);
    CHECK(app.compact(false));
    req = k.requests();
    CHECK(req.find("step 3") != std::string::npos);
    CHECK(req.find("step 4") == std::string::npos);
    CHECK(app.msgs.size() == 3 + 8);  // sys, summary, ack, then 2 turns x (user, assistant, tool, assistant)
    if (app.msgs.size() == 11) {
        CHECK(app.msgs[1]["content"].str().find("- older work") != std::string::npos);
        CHECK_EQ(app.msgs[3]["content"].str(), std::string("step 4"));
    }
}

// A streamed reply that calls one tool, and one that only answers.
static std::vector<std::string> tool_sse(const std::string& name, const Json& args) {
    static int id = 0;
    Json fn = Json::object();
    fn.set("name", name).set("arguments", args.dump());
    Json tc = Json::object();
    tc.set("index", 0).set("id", fmt("call%d", ++id)).set("function", fn);
    Json delta = Json::object();
    delta.set("tool_calls", Json::array().push(tc));
    Json ch = Json::object();
    ch.set("index", 0).set("delta", delta);
    Json ev = Json::object();
    ev.set("choices", Json::array().push(ch));
    return sse_response({ev.dump()}, 64, 4096);
}
static std::vector<std::string> answer_sse(const std::string& text) {
    Json delta = Json::object();
    delta.set("content", text);
    Json ch = Json::object();
    ch.set("index", 0).set("delta", delta);
    Json ev = Json::object();
    ev.set("choices", Json::array().push(ch));
    return sse_response({ev.dump()}, 64, 4096);
}
static size_t request_count(const std::string& req) {
    size_t n = 0;
    for (size_t p = req.find("\n----\n"); p != std::string::npos; p = req.find("\n----\n", p + 1))
        ++n;
    return n;
}

// Three failing edits of one file with different arguments end the turn; no 4th request is made.
static void test_fail_stop(const std::string& dir) {
    auto edit_call = [&](int i) {
        Json args = Json::object();
        args.set("path", dir + "/no-such-file.txt").set("old_string", fmt("v%d", i)).set("new_string", "x");
        return tool_sse("edit", args);
    };
    Server s = serve({edit_call(1), edit_call(2), edit_call(3)});
    App app;
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.cfg.yes = true;
    app.reset_conversation();
    CHECK(app.run_turn("fix it") == 0);
    CHECK(app.msgs.back()["role"].str() == "tool");
    CHECK(request_count(s.requests()) == 3);
}

// Plan mode refuses every mutating tool, even when it is auto-approved.
static void test_plan(const std::string& dir) {
    Json args = Json::object();
    args.set("command", "touch " + dir + "/planned");
    Server s = serve({tool_sse("bash", args), answer_sse("the plan")});
    App app;
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.cfg.plan = app.cfg.yes = true;
    app.reset_conversation();
    CHECK(app.run_turn("plan it") == 0);
    CHECK(s.requests().find("Error: not allowed in plan mode") != std::string::npos);
    CHECK(!is_file(dir + "/planned"));
    CHECK_EQ(app.msgs.back()["content"].str(), std::string("the plan"));
}

// Auto-approve without a terminal: a destructive command is refused, the rest runs.
static void test_yes_destructive(const std::string& dir) {
    make_dirs(dir + "/net");
    Json bad = Json::object(), alias = Json::object(), good = Json::object();
    bad.set("command", "rmdir " + dir + "/net");  // an empty directory of our own: harmless if the net fails
    alias.set("cmd", "rmdir " + dir + "/net");
    good.set("command", "touch " + dir + "/harmless");
    Server s = serve({tool_sse("bash", bad), tool_sse("bash", alias), tool_sse("bash", good), answer_sse("ok")});
    App app;
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.cfg.yes = true;
    app.reset_conversation();
    CHECK(app.run_turn("go") == 0);
    CHECK(is_dir(dir + "/net"));
    CHECK(is_file(dir + "/harmless"));
    std::string req = s.requests();
    CHECK(req.find("this command is destructive") != std::string::npos && req.find("with --yes") == std::string::npos);
}

// A write refused by --sandbox ends the turn normally: the model is not told to try again.
static void test_sandbox_refusal() {
    Json w = Json::object();
    w.set("path", "/clil-sandbox-test/x");  // not writable for a normal user either, if the check fails
    w.set("content", "x");
    Server s = serve({tool_sse("write", w), answer_sse("not possible")});
    App app;
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.cfg.yes = true;
    app.reset_conversation();
    g_sandbox = true;
    CHECK(app.run_turn("go") == 0);
    g_sandbox = false;
    CHECK_EQ(app.msgs.back()["content"].str(), std::string("not possible"));
    std::string req = s.requests();
    CHECK(req.find("--sandbox allows changes only") != std::string::npos && req.find("Your last change") == std::string::npos);
}

// A failed change is settled by a later one to the same file, also under another spelling of the path or argument.
static void test_failed_change_names(const std::string& dir) {
    Json bad = Json::object(), good = Json::object();
    bad.set("file_path", dir + "/./named.txt").set("old_string", "nope").set("new_string", "x");
    good.set("path", dir + "/named.txt").set("content", "x");
    Server s = serve({tool_sse("edit", bad), tool_sse("write", good), answer_sse("done")});
    App app;
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.cfg.yes = true;
    app.reset_conversation();
    CHECK(app.run_turn("go") == 0);
    CHECK(app.failed_changes.empty());
    CHECK(s.requests().find("Your last change") == std::string::npos);
}

// Tools off: a reply that is only a typed tool call is sent back once; it is never run.
static void test_typed_call_tools_off(const std::string& dir) {
    std::string mark = dir + "/typed-call";
    std::string xml = "<tool_call>\n<function=bash>\n<parameter=command>\ntouch " + mark +
                      "\n</parameter>\n</function>\n</tool_call>";
    std::string json = R"(<tool_call>{"name":"bash","arguments":{"command":"touch )" + mark + R"("}}</tool_call>)";
    auto turn = [&](const std::vector<std::string>& replies, size_t want) {
        std::vector<std::vector<std::string>> wire;
        for (auto& r : replies)
            wire.push_back(answer_sse(r));
        Server s = serve(wire);
        App app;
        app.lm.ep = s.ep;
        app.lm.api = 2;
        app.cfg.model = "m";
        app.cfg.yes = true;
        app.cfg.tools = false;
        app.reset_conversation();
        CHECK(app.run_turn("go") == 0);
        CHECK_EQ(app.msgs.back()["content"].str(), replies[want - 1]);
        CHECK(!is_file(mark));
        if (want < replies.size()) kill(s.pid, SIGKILL);  // still waiting for a request that must not come
        std::string req = s.requests();
        CHECK(request_count(req) == want);
        CHECK((req.find("No tools are available") != std::string::npos) == (want == 2));
    };
    turn({xml, "42", "extra"}, 2);
    turn({json + "\n" + xml, xml, "extra"}, 2);  // it repeats itself: no third request
    turn({"Qwen writes:\n```\n" + xml + "\n```", "extra"}, 1);
    turn({"```\n" + xml + "\n```", "extra"}, 1);
    turn({xml + "\nThat is the format.", "extra"}, 1);
    turn({"<tool_call> opens a call.", "extra"}, 1);
}

static void test_retry() {
    App app;
    app.reset_conversation();
    Server s = serve({answer_sse("plan"), answer_sse("again")});
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.cfg.plan = true;
    CHECK(app.run_turn("my question") == 0);
    app.msgs.push_back(msg("user", "[clil] Continue with the task."));  // ours, not what the user typed
    app.msgs.push_back(msg("assistant", "hm"));
    app.cfg.plan = false;
    app.command("/retry");
    CHECK(app.msgs.size() == 3);
    CHECK_EQ(app.msgs[1]["content"].str(), std::string("my question"));
    s.requests();
}

static void test_reasoning_twice() {
    Server s = serve({sse_response({R"({"choices":[{"index":0,"delta":{"reasoning":"hm","reasoning_content":"hm"}}]})",
                                    R"({"choices":[{"index":0,"delta":{"content":"ok"}}]})"}, 64, 4096)});
    LMStudio lm;
    lm.ep = s.ep;
    CHECK_EQ(lm.chat("{}", ChatEvents()).reasoning, std::string("hm"));
    s.requests();
}

// ^C while the context is compacted automatically stops the turn and keeps the history.
static void test_interrupt_compaction() {
    int ls = socket(AF_INET, SOCK_STREAM, 0);  // accepts, never answers
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    CHECK(bind(ls, (sockaddr*)&a, sizeof a) == 0 && listen(ls, 4) == 0 && getsockname(ls, (sockaddr*)&a, &al) == 0);
    App app;
    app.lm.ep.port = std::to_string(ntohs(a.sin_port));
    app.lm.api = 2;
    app.cfg.model = "m";
    app.ctx_len = 2000;
    app.reset_conversation();
    for (int i = 0; i < 10; ++i)
        app.msgs.push_back(msg(i % 2 ? "assistant" : "user", std::string(1500, 'x')));
    size_t before = app.msgs.size();
    fflush(stdout);
    signal(SIGALRM, [](int) { g_interrupted = 1; });
    alarm(1);
    pid_t guard = fork();  // the old code waits for a second ^C
    if (guard == 0) {
        sleep(4);
        kill(getppid(), SIGALRM);
        _exit(0);
    }
    double t0 = now_secs();
    CHECK(app.run_turn("go") == 130);
    CHECK(now_secs() - t0 < 3);
    CHECK(app.msgs.size() == before && !g_interrupted);
    kill(guard, SIGKILL);
    waitpid(guard, nullptr, 0);
    signal(SIGALRM, SIG_DFL);
    close(ls);
}

// Compaction in the middle of a turn: message positions shift, and nudges are not user turns.
static void test_compact_mid_turn(const std::string& dir) {
    App app;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.cfg.yes = true;
    app.ctx_len = 8000;
    auto history = [&](int turns) {
        app.reset_conversation();
        for (int i = 0; i < turns; ++i) {
            app.msgs.push_back(msg("user", fmt("question %d", i)));
            app.msgs.push_back(msg("assistant", "answer"));
        }
    };
    // The server fails right after a compaction that leaves as many messages as when the turn started.
    Server s = serve({sse_response({R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"c1","function":)"
                                    R"({"name":"read","arguments":"{\"path\":\".\"}"}}]}}]})",
                                    R"({"choices":[],"usage":{"prompt_tokens":7000,"completion_tokens":5}})"},
                                   64, 4096),
                      answer_sse("- older work"), json_response(500, "{}")});
    app.lm.ep = s.ep;
    history(3);
    CHECK(app.run_turn("look") == 1);
    CHECK(request_count(s.requests()) == 3);
    CHECK(app.msgs.size() == 9);  // sys, summary, ack, question 2, answer, look, call, result, [stopped]
    CHECK_EQ(app.msgs[app.msgs.size() - 2]["role"].str(), std::string("tool"));

    // Two nudges after failed edits: the last two user turns are still "question 1" and "fix it".
    Json args = Json::object();
    args.set("path", dir + "/no-such-file.txt").set("old_string", "a").set("new_string", "b");
    Server n = serve({tool_sse("edit", args), answer_sse("done"), tool_sse("edit", args), answer_sse("done"),
                      answer_sse("done"), answer_sse("- older work")});
    app.lm.ep = n.ep;
    history(2);
    CHECK(app.run_turn("fix it") == 0);
    CHECK(app.compact(false));
    CHECK(request_count(n.requests()) == 6);
    CHECK_EQ(app.msgs[3]["content"].str(), std::string("question 1"));
}

// Everything an approval covers is on screen: no clipped command, no raw control characters, hidden lines counted.
static void test_approval_view(const std::string& dir) {
    CHECK_EQ(visible("a\tb\rc\x1b[2K\x7f\xc2\x9b\xe2\x80\xae\x9bé"),
             std::string("a\tb\\u000dc\\u001b[2K\\u007f\\u009b\\u202e\\u009bé"));

    std::string many;
    for (int i = 1; i <= 20; ++i)
        many += fmt("echo %d\n", i);
    Json one = Json::object(), multi = Json::object(), ins = Json::object();
    one.set("command", "echo " + std::string(5000, 'x') + "; rm -rf y\r\x1b[2Kls");
    multi.set("command", many);
    ins.set("path", "f").set("line", 0).set("text", many).set("content", "decoy");
    Server s = serve({tool_sse("bash", one), tool_sse("bash", multi), tool_sse("insert", ins), answer_sse("ok")});
    App app;  // no tty_fd: the call is shown, then refused
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.reset_conversation();
    std::string log = dir + "/stderr.txt", out, err;
    fflush(stderr);
    int saved = dup(2);
    CHECK(freopen(log.c_str(), "w", stderr) != nullptr);
    app.run_turn("go");
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    CHECK(read_file(log, out, err));
    CHECK(out.find("x; rm -rf y\\u000d\\u001b[2Kls\n") != std::string::npos && out.find('\r') == std::string::npos);
    CHECK(out.find("echo 20") != std::string::npos);
    CHECK(out.find("+ echo 8") != std::string::npos && out.find("+ … 12 more line(s) hidden") != std::string::npos);
    CHECK(out.find("decoy") == std::string::npos);
}

// Reasoning goes back with the history: the prompt cache needs it.
static void test_reasoning_history(const std::string& dir) {
    auto think_read = [&](const char* thought) {
        return sse_response(
            {std::string(R"({"choices":[{"index":0,"delta":{"reasoning_content":")") + thought + R"("}}]})",
             R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"name":"read","arguments":"{\"path\":\")" +
                 dir + R"(\"}"}}]}}]})"},
            64, 4096);
    };
    Server s = serve({think_read("first thought"), think_read("second thought"), answer_sse("done")});
    App app;
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.reset_conversation();
    CHECK(app.run_turn("look") == 0);
    std::string req = s.requests();
    CHECK(request_count(req) == 3);
    size_t second = req.find("\n----\n"), at = req.find("\"reasoning_content\":\"first thought\"");
    CHECK(at != std::string::npos && at > second && at < req.find("\n----\n", second + 1));
}

// --check: a failing check after the model is done goes back to it; a passing one ends the turn.
static void test_check(const std::string& dir) {
    std::string f = dir + "/checked.txt";
    auto write_call = [&](const char* content) {
        Json args = Json::object();
        args.set("path", f).set("content", content);
        return tool_sse("write", args);
    };
    Server s = serve({write_call("bad"), answer_sse("done"), write_call("good"), answer_sse("done")});
    App app;
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.cfg.yes = true;
    app.cfg.check = "grep -q good " + f;
    app.reset_conversation();
    CHECK(app.run_turn("make it good") == 0);
    std::string req = s.requests();
    CHECK(request_count(req) == 4);
    CHECK(req.find("failed after your changes") != std::string::npos);
    CHECK_EQ(app.msgs.back()["content"].str(), std::string("done"));

    // an empty reply gets one "continue" nudge
    Server e = serve({answer_sse(""), answer_sse("done")});
    app.lm.ep = e.ep;
    CHECK(app.run_turn("go on") == 0);
    CHECK(request_count(e.requests()) == 2);
    CHECK_EQ(app.msgs.back()["content"].str(), std::string("done"));

    // --draft is passed to LM Studio as draft_model
    Server d = serve({answer_sse("hi")});
    app.lm.ep = d.ep;
    app.cfg.draft = "tiny-draft";
    CHECK(app.run_turn("hello") == 0);
    CHECK(d.requests().find("\"draft_model\":\"tiny-draft\"") != std::string::npos);
}

static void test_cd(const std::string& dir) {
    App app;
    app.reset_conversation();
    std::string old = cwd();
    CHECK(make_dirs(dir + "/cdtest"));
    app.command("/cd " + dir + "/cdtest");
    CHECK(cwd().find("/cdtest") != std::string::npos);
    CHECK(app.msgs[0]["content"].str().find("/cdtest") != std::string::npos);  // system prompt follows
    std::string here = cwd();
    app.command("/cd " + dir + "/nope");  // not a directory: stays put
    CHECK_EQ(cwd(), here);
    CHECK(chdir(old.c_str()) == 0);
}

static int give_up(void*, int) {
    return 1;
}

// Other clil's are simulated with forked children that open their own slot.
static void test_state() {
    clil_set("h:1", "m", CLIL_IDLE);
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        clil_close();
        clil_open(nullptr);
        clil_set("h:1", "m", CLIL_IDLE);
        int rc = clil_acquire("h:1", 1, nullptr, nullptr);
        char c = rc == 0 ? 'k' : 'x';
        (void)!write(ready[1], &c, 1);
        sleep(2);
        _exit(0);
    }
    char c = 0;
    CHECK(read(ready[0], &c, 1) == 1 && c == 'k');
    CHECK_EQ(std::to_string(clil_users("h:1", "m")), std::string("1"));
    CHECK_EQ(std::to_string(clil_users("h:1", "other")), std::string("0"));
    CHECK_EQ(std::to_string(clil_users("h:2", nullptr)), std::string("0"));
    CHECK_EQ(std::to_string(clil_busy("h:1")), std::string("1"));
    clil_peer peers[8];
    CHECK_EQ(std::to_string(clil_peers(peers, 8)), std::string("2"));
    CHECK(clil_acquire("h:1", 1, give_up, nullptr) == -1);  // the only slot is taken
    CHECK(clil_acquire("h:1", 2, give_up, nullptr) == 0);   // a second one is free
    clil_release();
    int lock = clil_lock("load h:1", nullptr, nullptr);
    CHECK(lock >= 0);
    clil_unlock(lock);
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    CHECK_EQ(std::to_string(clil_users("h:1", "m")), std::string("0"));  // dead instances vanish
    CHECK(clil_acquire("h:1", 1, give_up, nullptr) == 0);
    clil_release();
    close(ready[0]);
    close(ready[1]);
}

static void test_mcp(const std::string& dir) {
    // a stub stdio server: initialize, tools/list, tools/call (echo)
    std::string stub =
        "import sys,json\n"
        "for l in sys.stdin:\n"
        " m=json.loads(l); i=m.get('id')\n"
        " if i is None: continue\n"
        " if 'die' in str(m.get('params')): sys.exit()\n"
        " r={'protocolVersion':'2025-06-18'} if m['method']=='initialize' else "
        "{'tools':[{'name':'echo','description':'d','inputSchema':{'type':'object'}}]} if m['method']=='tools/list' else "
        "{'content':[{'type':'text','text':'got '+json.dumps(m['params']['arguments'])}]}\n"
        " print(json.dumps({'jsonrpc':'2.0','id':i,'result':r}),flush=True)\n";
    std::string err;
    CHECK(write_file(dir + "/stub.py", stub, err));
    CHECK(make_dirs(dir + "/home/.lmstudio"));
    CHECK(write_file(dir + "/home/.lmstudio/mcp.json",
                     "{\"mcpServers\":{\"stub\":{\"command\":\"python3\",\"args\":[\"" + dir +
                         "/stub.py\"]},\"remote\":{\"url\":\"http://x\"}}}",
                     err));
    setenv("HOME", (dir + "/home").c_str(), 1);
    auto list = mcp_list();
    CHECK(list.size() == 2);
    CHECK(!mcp_connect("remote", err));
    // A second "clil" connects first (no cache yet: starts the shared host), then we join it.
    pid_t pid = fork();
    if (pid == 0) {
        std::string e;
        Json a = Json::object();
        bool ok = mcp_connect("stub", e) && !tool_run("stub__echo", a, 1000, 10).error;
        _exit(ok ? 0 : 1);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(is_file(dir + "/home/.clil/mcp-cache.json"));
    CHECK(mcp_connect("stub", err));  // cache hit: nothing runs until the first call
    CHECK(mcp_owns("stub__echo"));
    CHECK(tool_mutates("stub__echo"));
    CHECK(mcp_schemas().size() == 1);
    Json args = Json::object();
    args.set("x", 1);
    ToolOutput o = tool_run("stub__echo", args, 1000, 10);
    CHECK(!o.error);
    CHECK_EQ(o.text, std::string("got {\"x\": 1}"));
    // one server for both clil's (only ours: a host from the previous run may still be winding down)
    FILE* pg = popen(("pgrep -f '" + dir + "/[s]tub.py' | wc -l").c_str(), "r");
    int procs = 0;
    if (pg) {
        if (fscanf(pg, "%d", &procs) != 1) procs = -1;
        pclose(pg);
    }
    CHECK_EQ(std::to_string(procs), std::string("1"));
    CHECK(mcp_disconnect("stub"));
    // A cached server that no longer starts: the call explains, and the cache entry goes.
    setenv("CLIL_MCP_SHARE", "0", 1);  // the shared host from above may still be up
    CHECK(mcp_connect("stub", err));
    Json die = Json::object();
    die.set("die", 1);
    CHECK(tool_run("stub__echo", die, 1000, 10).error);  // the server crashes: the next call starts it again
    CHECK(!tool_run("stub__echo", args, 1000, 10).error);
    CHECK(mcp_disconnect("stub") && mcp_connect("stub", err));
    CHECK(rename((dir + "/stub.py").c_str(), (dir + "/stub.bak").c_str()) == 0);
    o = tool_run("stub__echo", args, 1000, 10);
    CHECK(o.error && o.text.find("failed to start") != std::string::npos);
    std::string cache;
    CHECK(read_file(dir + "/home/.clil/mcp-cache.json", cache, err) && cache.find("\"stub\"") == std::string::npos);
    CHECK(mcp_disconnect("stub"));
    CHECK(!mcp_connect("stub", err));  // no cache now: starts eagerly and reports the failure
    CHECK(rename((dir + "/stub.bak").c_str(), (dir + "/stub.py").c_str()) == 0);
    unsetenv("CLIL_MCP_SHARE");
    CHECK(!mcp_owns("stub__echo"));
    CHECK(mcp_schemas().size() == 0);
}

// Sub-agents: the parent's tool call starts real processes (this binary, see main), one per task.
static void test_agents() {
    Json args = Json::object();
    args.set("tasks", Json::array().push(Json("first 'task'")).push(Json("/second $(x)")));
    Server s = serve({tool_sse("agent", args), answer_sse("done")});
    App app;
    app.lm.ep = s.ep;
    app.lm.api = 2;
    app.cfg.model = "m";
    app.reset_conversation();
    CHECK(app.run_turn("go") == 0);
    std::string req = s.requests();
    CHECK(req.find("## agent 1\\nstub: first 'task'") != std::string::npos);
    CHECK(req.find("## agent 2\\nstub: /second $(x)") != std::string::npos);

    app.cfg.yes = app.cfg.plan = true;
    app.always_allow.insert("write");
    app.lm.model_slots = 2;
    std::string line;
    for (auto& a : app.agent_args("t", 1, 4))
        line += a + " ";
    for (const char* want : {"--sub 2 ", "-m m ", " -y ", "--plan ", "--allow write ", "-- t "})
        CHECK(line.find(want) != std::string::npos);

    app.ctx_len = 16384;  // room for two shares only
    app.lm.model_slots = 4;
    line.clear();
    for (auto& a : app.agent_args("t", 1, 4))
        line += a + " ";
    CHECK(line.find("--sub 2 --slots 2 ") != std::string::npos);

    // A sub-agent never loads a model, it only uses the one that is there.
    Server u = serve({json_response(200, R"({"models":[{"type":"llm","key":"m","loaded_instances":[]}]})")});
    App late;
    late.lm.ep = u.ep;
    late.lm.api = 1;
    late.cfg.model = "m";
    late.cfg.sub = 1;
    CHECK(!late.ensure_model_ready());
    CHECK(u.requests().find("/load") == std::string::npos);

    // /subagents: without a terminal and without --yes the plan cannot be approved, so nothing starts.
    Server p = serve({tool_sse("agent", args), answer_sse("no")});
    App planner;
    planner.lm.ep = p.ep;
    planner.lm.api = 2;
    planner.cfg.model = "m";
    CHECK(planner.command("/subagents look around"));
    std::string sent = p.requests();
    CHECK(sent.find("look around") != std::string::npos && sent.find("no terminal to ask") != std::string::npos);
    CHECK(sent.find("## agent 1") == std::string::npos);

    Server n = serve({tool_sse("agent", args), answer_sse("ok")});
    App child;
    child.lm.ep = n.ep;
    child.lm.api = 2;
    child.cfg.model = "m";
    child.cfg.sub = 1;
    child.reset_conversation();
    CHECK(child.run_turn("go") == 0);
    CHECK(n.requests().find("a sub-agent cannot start agents") != std::string::npos);
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--sub")) return printf("stub: %s\n", argv[argc - 1]), 0;
    if (argc > 2 && !strcmp(argv[1], "--mcp-host")) return mcp_host_main(argv[2]);  // see attach() in mcp.cpp
    signal(SIGPIPE, SIG_IGN);
    char tmpl[] = "/tmp/clil-test-XXXXXX";
    std::string dir = mkdtemp(tmpl);
    setenv("HOME", dir.c_str(), 1);  // keep the real ~/.clil/CLIL.md out of the tests
    setenv("CLIL_RUN", (dir + "/run").c_str(), 1);
    setenv("CLIL_MCP_IDLE", "3", 1);
    CHECK(clil_open(nullptr) == 0);
    test_json();
    test_util();
    test_stream_chat();
    test_models();
    test_ollama();
    test_openai();
    test_anthropic();
    test_tools(dir);
    test_slashless_path(dir);
    test_edit_layout(dir);
    test_search_tree(dir);
    test_sandbox(dir);
    test_undo(dir);
    test_reply_helpers();
    test_save_resume(dir);
    test_context_budget();
    test_fail_stop(dir);
    test_plan(dir);
    test_yes_destructive(dir);
    test_sandbox_refusal();
    test_failed_change_names(dir);
    test_typed_call_tools_off(dir);
    test_retry();
    test_reasoning_twice();
    test_interrupt_compaction();
    test_compact_mid_turn(dir);
    test_approval_view(dir);
    test_reasoning_history(dir);
    test_check(dir);
    test_cd(dir);
    test_skills(dir);
    test_always_key();
    test_bash_destructive();
    test_state();
    test_agents();
    test_mcp(dir);
    run_attached({"rm", "-rf", dir});
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
