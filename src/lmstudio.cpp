#include "lmstudio.hpp"
#include "state.h"
#include "util.hpp"

#include <cstring>

bool is_missing_endpoint(int status, const Json& body) {
    if (status == 404 && !body["error"]["type"].is_str()) return true;
    return body["error"].is_str() && body["error"].str().find("Unexpected endpoint") != std::string::npos;
}

bool LMStudio::call(const char* method, const std::string& path, const std::string& body, Json& out, std::string& err,
                    int* status, int timeout_ms, const std::function<void()>& tick) {
    HttpOptions opt;
    opt.idle_timeout_ms = timeout_ms;
    opt.tick = tick;
    HttpResult r = http_request(ep, method, path, body, opt);
    if (status) *status = r.status;
    out = Json();
    if (r.status && !Json::parse(r.body, out)) out = Json();
    if (r.ok() && !out["error"].is_null()) {  // LM Studio reports some errors with 200 OK
        err = http_error_text(r);
        return false;
    }
    if (!r.ok()) {
        err = http_error_text(r);
        if (r.status == 401 || r.status == 403) err += " (set LM_API_TOKEN)";
        return false;
    }
    return true;
}

bool LMStudio::list_ollama(std::vector<ModelInfo>& out, std::string& err) {
    Json j, ps;
    if (!call("GET", "/api/tags", "", j, err, nullptr) || !j["models"].is_arr()) return false;
    call("GET", "/api/ps", "", ps, err, nullptr);
    api = 3;
    for (auto& m : j["models"].items()) {
        ModelInfo mi;
        mi.key = m["name"].str();
        mi.type = mi.key.find("embed") != std::string::npos ? "embedding" : "llm";
        mi.quant = m["details"]["quantization_level"].str();
        mi.params = m["details"]["parameter_size"].str();
        mi.size = m["size"].integer();
        for (auto& p : ps["models"].items())
            if (p["name"].str() == mi.key) mi.loaded.emplace_back(mi.key, (int)p["context_length"].integer());
        out.push_back(std::move(mi));
    }
    return true;
}

// Any other OpenAI-compatible or Anthropic server: names, sometimes the context length
bool LMStudio::list_plain(std::vector<ModelInfo>& out, std::string& err) {
    Json j;
    if (call("GET", "/v1/models", "", j, err, nullptr) && j["data"].is_arr()) {
        api = 2;
        for (auto& m : j["data"].items()) {
            ModelInfo mi;
            mi.key = m["id"].str();
            mi.type = mi.key.find("embed") != std::string::npos ? "embedding" : "llm";
            mi.max_ctx = (int)m["max_model_len"].integer(m["max_input_tokens"].integer());  // vLLM, Anthropic
            out.push_back(std::move(mi));
        }
        return true;
    }
    return false;
}

bool LMStudio::list_models(std::vector<ModelInfo>& out, std::string& err) {
    out.clear();
    if (ep.anthropic) return list_plain(out, err);
    if (api == 3) return list_ollama(out, err);
    Json j;
    int st = 0;
    if (call("GET", "/api/v1/models", "", j, err, &st) && j["models"].is_arr()) {
        api = 1;
        for (auto& m : j["models"].items()) {
            ModelInfo mi;
            mi.key = m["key"].str();
            mi.display = m["display_name"].str();
            mi.type = m["type"].str("llm");
            mi.arch = m["architecture"].str();
            mi.quant = m["quantization"]["name"].str();
            mi.format = m["format"].str();
            mi.params = m["params_string"].str();
            mi.size = m["size_bytes"].integer();
            mi.max_ctx = (int)m["max_context_length"].integer();
            mi.tools = m["capabilities"]["trained_for_tool_use"].boolean();
            mi.vision = m["capabilities"]["vision"].boolean();
            for (auto& li : m["loaded_instances"].items())
            {
                mi.loaded.emplace_back(li["id"].str(), (int)li["config"]["context_length"].integer());
                mi.parallel = (int)li["config"]["parallel"].integer(mi.parallel);
            }
            out.push_back(std::move(mi));
        }
        return true;
    }
    if (st == 0 || st == 401 || st == 403) return false;
    // LM Studio before 0.4: the v0 REST API
    if (call("GET", "/api/v0/models", "", j, err, &st) && j["data"].is_arr()) {
        api = 0;
        for (auto& m : j["data"].items()) {
            ModelInfo mi;
            mi.key = m["id"].str();
            mi.type = m["type"].str("llm");
            if (mi.type == "vlm") mi.type = "llm", mi.vision = true;
            if (mi.type == "embeddings") mi.type = "embedding";
            mi.arch = m["arch"].str();
            mi.quant = m["quantization"].str();
            mi.format = m["compatibility_type"].str();
            mi.max_ctx = (int)m["max_context_length"].integer();
            for (auto& c : m["capabilities"].items())
                mi.tools |= c.str() == "tool_use";
            if (m["state"].str() == "loaded")
                mi.loaded.emplace_back(mi.key, (int)m["loaded_context_length"].integer(mi.max_ctx));
            out.push_back(std::move(mi));
        }
        return true;
    }
    if (st == 0) return false;
    return list_ollama(out, err) || list_plain(out, err);
}

int LMStudio::load(const std::string& model, int ctx, LoadResult& res, std::string& err,
                   const std::function<void()>& tick) {
    Json body = Json::object();
    body.set("model", model).set("echo_load_config", true);
    if (ctx > 0) body.set("context_length", ctx);
    Json j;
    int st = 0;
    if (api == 2) return err = "this server does not load models", -1;
    if (api == 3) {  // a request without a prompt just loads; the server decides the context length
        res.instance = model;
        double t0 = now_secs();
        bool ok = call("POST", "/api/generate", body.dump(), j, err, &st, 0, tick);
        res.secs = now_secs() - t0;
        return ok ? 1 : -1;
    }
    // Loading big models takes a while: no idle timeout, ^C cancels the wait.
    if (call("POST", "/api/v1/models/load", body.dump(), j, err, &st, 0, tick)) {
        res.instance = j["instance_id"].str(model.c_str());
        res.secs = j["load_time_seconds"].num();
        res.ctx = (int)j["load_config"]["context_length"].integer(ctx);
        return 1;
    }
    return is_missing_endpoint(st, j) ? 0 : -1;
}

int LMStudio::unload(const std::string& instance, std::string& err) {
    Json body = Json::object();
    body.set("instance_id", instance);
    Json j;
    int st = 0;
    if (api == 3) {
        body.set("model", instance).set("keep_alive", 0);
        return call("POST", "/api/generate", body.dump(), j, err, &st, 60000) ? 1 : -1;
    }
    if (call("POST", "/api/v1/models/unload", body.dump(), j, err, &st, 60000)) return 1;
    return is_missing_endpoint(st, j) ? 0 : -1;
}

int LMStudio::download(const std::string& model, Json& res, std::string& err) {
    if (api >= 2) return err = "downloading needs LM Studio (Ollama: !ollama pull " + model + ")", -1;
    Json body = Json::object();
    body.set("model", model);
    int st = 0;
    if (call("POST", "/api/v1/models/download", body.dump(), res, err, &st, 120000)) return 1;
    return is_missing_endpoint(st, res) ? 0 : -1;
}

bool LMStudio::download_status(const std::string& job, Json& res, std::string& err) {
    int st = 0;
    return call("GET", "/api/v1/models/download/status/" + job, "", res, err, &st);
}

// ------------------------------------------------------------------ Anthropic Messages API

// OpenAI chat request -> Messages request.
static std::string to_anthropic(const std::string& body) {
    Json in, out = Json::object(), msgs = Json::array(), tools = Json::array();
    Json::parse(body, in);
    out.set("model", in["model"]).set("stream", true).set("max_tokens", in["max_tokens"]);
    out.set("cache_control", Json::object().set("type", "ephemeral"));
    if (in["temperature"].is_num()) out.set("temperature", in["temperature"]);
    for (auto& t : in["tools"].items()) {
        const Json& f = t["function"];
        tools.push(Json::object()
                       .set("name", f["name"])
                       .set("description", f["description"])
                       .set("input_schema", f["parameters"]));
    }
    if (tools.size()) out.set("tools", tools);
    for (auto& m : in["messages"].items()) {
        const std::string &role = m["role"].str(), &text = m["content"].str();
        if (role == "system") {
            out.set("system", text);
            continue;
        }
        Json c = Json::array();
        if (role == "tool")
            c.push(Json::object().set("type", "tool_result").set("tool_use_id", m["tool_call_id"]).set("content", text));
        else if (!trim(text).empty())  // blank text blocks are refused
            c.push(Json::object().set("type", "text").set("text", text));
        for (auto& tc : m["tool_calls"].items()) {
            Json args;
            Json::parse(tc["function"]["arguments"].str(), args);
            c.push(Json::object()
                       .set("type", "tool_use")
                       .set("id", tc["id"])
                       .set("name", tc["function"]["name"])
                       .set("input", args));
        }
        if (!c.size()) continue;
        const char* r = role == "assistant" ? "assistant" : "user";
        if (msgs.size() && msgs.items().back()["role"].str() == r)  // all results of one reply go in one message
            for (auto& b : c.items())
                msgs.items().back().find("content")->push(b);
        else
            msgs.push(Json::object().set("role", r).set("content", c));
    }
    return out.set("messages", msgs).dump();
}

// Messages stream event -> OpenAI chunk.
static Json from_anthropic(const Json& e) {
    const Json& b = e["content_block"].is_obj() ? e["content_block"] : e["delta"];
    const Json& u = e["message"]["usage"].is_obj() ? e["message"]["usage"] : e["usage"];
    const std::string& stop = b["stop_reason"].str();
    Json out = Json::object(), d = Json::object(), fn = Json::object(), usage = Json::object();
    if (stop == "refusal") return out.set("error", "the model refused to answer");
    d.set("content", b["text"]).set("reasoning_content", b["thinking"]);
    if (b["type"].str() == "tool_use" || b["partial_json"].is_str()) {
        fn.set("name", b["name"]).set("arguments", b["partial_json"]);
        Json tc = Json::object();
        tc.set("index", e["index"]).set("id", b["id"]).set("function", fn);
        d.set("tool_calls", Json::array().push(tc));
    }
    if (u["input_tokens"].is_num())
        usage.set("prompt_tokens", u["input_tokens"].integer() + u["cache_read_input_tokens"].integer() +
                                       u["cache_creation_input_tokens"].integer());
    usage.set("completion_tokens", u["output_tokens"]);
    Json ch = Json::object().set("delta", d);
    if (!stop.empty()) ch.set("finish_reason", stop == "max_tokens" ? "length" : stop);
    return out.set("choices", Json::array().push(ch)).set("usage", usage);
}

// ------------------------------------------------------------------ chat

ChatReply LMStudio::chat(const std::string& body, const ChatEvents& ev) {
    ChatReply rep;
    // One request at a time per server slot across all clil's, first come first served.
    struct Hold {
        ~Hold() { clil_release(); }
    } hold;
    bool waited = false;
    auto wait = [&](int ahead) {
        waited = true;
        if (ev.queued)
            ev.queued(ahead);
        else if (ev.tick)
            ev.tick();
        return g_interrupted ? 1 : 0;
    };
    using Wait = decltype(wait);
    if (clil_acquire(ep.str().c_str(), slots > 0 ? slots : model_slots, [](void* c, int ahead) { return (*(Wait*)c)(ahead); }, &wait)) {
        rep.interrupted = true;
        return rep;
    }
    if (waited && ev.queued) ev.queued(0);

    std::string pending;                                // bytes after the last complete SSE line
    std::vector<std::pair<long long, size_t>> slot;  // tool call stream index -> position in rep.calls
    bool done = false;
    double t0 = now_secs(), t_first = 0;
    size_t checked = 0;  // reasoning + content size at the last loop check

    auto mark_first = [&]() {
        if (t_first == 0) t_first = now_secs();
    };
    auto on_event = [&](const std::string& data) {
        if (data == "[DONE]") {
            done = true;
            return;
        }
        Json j;
        if (!Json::parse(data, j)) return;
        if (ep.anthropic && j["error"].is_null()) j = from_anthropic(j);
        if (!j["error"].is_null()) {
            const Json& e = j["error"];
            rep.error = e.is_str() ? e.str() : e["message"].str("server error");
            done = true;
            return;
        }
        if (j["usage"].is_obj()) {
            rep.prompt_tokens = j["usage"]["prompt_tokens"].integer(rep.prompt_tokens);
            rep.completion_tokens = j["usage"]["completion_tokens"].integer(rep.completion_tokens);
        }
        const Json& ch = j["choices"][0];
        if (ch["finish_reason"].is_str()) rep.finish = ch["finish_reason"].str();
        const Json& d = ch["delta"].is_obj() ? ch["delta"] : ch["message"];
        for (const char* k : {"reasoning_content", "reasoning"}) {
            const std::string& r = d[k].str();
            if (r.empty()) continue;
            mark_first();
            rep.deltas++;
            rep.reasoning += r;
            if (ev.reasoning) ev.reasoning(r);
            break;  // some servers send the same text under both names
        }
        const std::string& c = d["content"].str();
        if (!c.empty()) {
            mark_first();
            rep.deltas++;
            rep.content += c;
            if (ev.content) ev.content(c);
        }
        if (rep.reasoning.size() + rep.content.size() >= checked + 1000) {
            checked = rep.reasoning.size() + rep.content.size();
            if (looping(rep.reasoning) || looping(rep.content)) {
                rep.looped = true;
                done = true;
                return;
            }
        }
        const Json& tcs = d["tool_calls"];
        for (size_t i = 0; i < tcs.size(); ++i) {
            const Json& tc = tcs[i];
            long long idx = tc["index"].integer((long long)i);
            size_t pos = slot.size();
            for (size_t k = 0; k < slot.size(); ++k)
                if (slot[k].first == idx) pos = k;
            if (pos == slot.size()) {
                slot.emplace_back(idx, rep.calls.size());
                rep.calls.emplace_back();
            }
            ToolCall& call = rep.calls[slot[pos].second];
            if (call.id.empty()) call.id = tc["id"].str();
            if (call.name.empty()) call.name = tc["function"]["name"].str();
            const Json& a = tc["function"]["arguments"];
            if (a.is_str())
                call.args += a.str();
            else if (a.is_obj())
                call.args = a.dump();
            mark_first();
            rep.deltas++;
            if (ev.tool_progress) ev.tool_progress(call);
        }
    };

    HttpOptions opt;
    opt.idle_timeout_ms = 0;  // first token can take long (prompt processing, JIT load)
    opt.accept = "text/event-stream";
    opt.tick = ev.tick;
    opt.sink = [&](const char* d, size_t n) {
        pending.append(d, n);
        size_t start = 0, nl;
        while (!done && (nl = pending.find('\n', start)) != std::string::npos) {
            size_t end = nl;
            if (end > start && pending[end - 1] == '\r') --end;
            if (end - start >= 5 && pending.compare(start, 5, "data:") == 0) {
                size_t a = start + 5;
                if (a < end && pending[a] == ' ') ++a;
                on_event(pending.substr(a, end - a));
            }
            start = nl + 1;
        }
        pending.erase(0, start);
        return !done;
    };

    HttpResult r = http_request(ep, "POST", ep.anthropic ? "/v1/messages" : "/v1/chat/completions",
                                ep.anthropic ? to_anthropic(body) : body, opt);
    if (!done && starts_with(pending, "data:")) on_event(trim(pending.substr(5)));

    rep.interrupted = r.interrupted;
    if (rep.error.empty() && !r.interrupted) {
        if (r.status == 0 || !r.error.empty())
            rep.error = http_error_text(r);
        else if (r.status < 200 || r.status >= 300)
            rep.error = http_error_text(r);
        else if (!done && rep.finish.empty())
            rep.error = "the reply was cut off (stream ended early)";
    }
    double t_end = now_secs();
    rep.ttft = t_first > 0 ? t_first - t0 : t_end - t0;
    rep.gen_secs = t_first > 0 ? t_end - t_first : 0;
    for (size_t i = 0; i < rep.calls.size(); ++i)
        if (rep.calls[i].args.empty()) rep.calls[i].args = "{}";
    return rep;
}
