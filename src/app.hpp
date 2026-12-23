// Application state shared by the agent loop (agent.cpp) and the slash
// commands (commands.cpp).
#pragma once
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "json.hpp"
#include "lmstudio.hpp"
#include "state.h"

#define CLIL_VERSION "0.3.5"

struct Settings {
    std::string model;         // id sent as "model" (instance id or model key)
    std::string system_extra;  // -s / /system
    std::string check;         // --check / CLIL_CHECK / /check: run after a turn that changed files
    std::string draft;         // --draft / /draft: LM Studio draft model for speculative decoding
    double temperature = -1;   // < 0: model default
    int max_tokens = 0;        // 0: unlimited
    int load_ctx = 0;          // context length for /load and auto-load (0: LM Studio default)
    int timeout_s = 180;       // per bash command
    bool tools = true, yes = false, plan = false, think = true, quiet = false;
};

class App {
public:
    LMStudio lm;
    std::vector<Endpoint> hosts;  // LM Studio servers to balance over (lm.ep is the current one)
    Settings cfg;
    std::vector<Json> msgs;  // OpenAI-format conversation, msgs[0] is the system prompt
    std::vector<ModelInfo> models;
    int ctx_len = 0;          // context length of the current model, 0 if unknown
    long long ctx_used = -1;  // tokens in context as of `ctx_used_msgs` messages (from usage)
    size_t ctx_used_msgs = 0;
    std::set<std::string> always_allow;
    std::map<std::string, std::string> failed_changes;  // files whose write/edit failed this turn -> name to show
    bool changed = false;                  // a write/edit/insert succeeded since the last check run
    int tty_fd = -1;                       // /dev/tty for approvals, -1 if none
    bool interactive = false;              // REPL (status lines, hints)
    struct {
        long long replies = 0, prompt = 0, completion = 0;
        double secs = 0;
    } stats;  // session totals for /stats

    // models & conversation
    bool refresh_models(std::string& err);
    const ModelInfo* find_model(const std::string& name, std::string* err = nullptr) const;
    std::string resolve_model(const std::string& name, std::string* err = nullptr) const;  // fuzzy -> exact id
    void select_model(const std::string& id);
    void announce(int state = CLIL_IDLE) const { clil_set(lm.ep.str().c_str(), cfg.model.c_str(), state); }
    bool pick_host();  // least loaded server that has the model; true if it changed
    void pick_default_model();
    bool load_model(const std::string& key, int ctx);
    bool ensure_model_ready();
    void reset_conversation();
    std::string system_prompt() const;

    // agent loop (agent.cpp); returns 0 ok, 1 error, 130 interrupted
    int run_turn(const std::string& user_text);
    bool compact(bool automatic);
    long long estimate_tokens() const;

    // slash commands (commands.cpp); returns false when the user wants to quit
    bool command(const std::string& line);
    void complete(const std::string& buf, size_t& word_start, std::vector<std::string>& out);
    void menu(const std::string& word, std::vector<std::pair<std::string, std::string>>& out) const;
    std::string expand_mentions(const std::string& text) const;

private:
    std::string build_body(bool tools, const Json* extra_user = nullptr, int max_tokens = 0,
                           size_t count = (size_t)-1) const;
    void fit_context(bool mid_turn, size_t incoming_chars);
    size_t prune_history(size_t keep_recent);
    void drop_oldest();
    std::string exec_tool(const ToolCall& call, bool& stop);
    int approve(const std::string& tool, const Json& args, std::string& feedback);
    size_t tool_cap() const;
};

// Added by us to user messages.
extern const char kNudge[];     // starts our own mid-turn prompts
extern const char kPlanNote[];  // ends a message sent in plan mode

// Messages to the user on stderr; error() also counts into g_errors (exit status).
extern int g_errors;
void note(const std::string& s);
void warn(const std::string& s);
void error(const std::string& s);
std::string find_lms();

// Reply post-processing (agent.cpp), exposed for tests.
std::string strip_think(const std::string& s);
void extract_text_tool_calls(std::string& content, std::vector<ToolCall>& calls);
