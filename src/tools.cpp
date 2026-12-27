#include "tools.hpp"
#include "mcp.hpp"
#include "util.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <regex.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <map>

#if defined(__linux__) && __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

static const char* kSchemas = R"([
{"type":"function","function":{"name":"bash","description":"Run a non-interactive sh command in the working directory; returns output and exit code.","parameters":{"type":"object","properties":{"command":{"type":"string"}},"required":["command"]}}},
{"type":"function","function":{"name":"read","description":"Read a text file, or list a directory.","parameters":{"type":"object","properties":{"path":{"type":"string"},"offset":{"type":"integer","description":"first line, 1-based"},"limit":{"type":"integer","description":"max lines"}},"required":["path"]}}},
{"type":"function","function":{"name":"search","description":"Search file contents recursively (POSIX extended regex); without pattern, list files matching glob. Skips ignored and binary files.","parameters":{"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string","description":"directory or file, default ."},"glob":{"type":"string","description":"file name filter, e.g. *.cpp"},"ignore_case":{"type":"boolean"}}}}},
{"type":"function","function":{"name":"write","description":"Create or overwrite a file.","parameters":{"type":"object","properties":{"path":{"type":"string"},"content":{"type":"string"}},"required":["path","content"]}}},
{"type":"function","function":{"name":"insert","description":"Insert text after a line number from read (0 = top of file). Preferred way to ADD code: no old_string needed.","parameters":{"type":"object","properties":{"path":{"type":"string"},"line":{"type":"integer"},"text":{"type":"string"}},"required":["path","line","text"]}}},
{"type":"function","function":{"name":"edit","description":"Replace one exact, unique old_string with new_string. Keep old_string short (1-5 lines), no line-number prefixes. To only add code, use insert. Several changes to one file: pass edits (in order, all or none).","parameters":{"type":"object","properties":{"path":{"type":"string"},"old_string":{"type":"string"},"new_string":{"type":"string"},"edits":{"type":"array","items":{"type":"object","properties":{"old_string":{"type":"string"},"new_string":{"type":"string"}},"required":["old_string","new_string"]}}},"required":["path"]}}},
{"type":"function","function":{"name":"agent","description":"Run up to 4 independent tasks at the same time, each in a sub-agent with your tools. A sub-agent sees only its task text, so make it complete; do not let two change the same file.","parameters":{"type":"object","properties":{"tasks":{"type":"array","items":{"type":"string"}}},"required":["tasks"]}}}
])";

Json tool_schemas() {
    Json j;
    Json::parse(kSchemas, j);
    for (auto& t : mcp_schemas().items())
        j.push(t);
    return j;
}

bool tool_mutates(const std::string& n) {
    return n == "bash" || n == "write" || n == "edit" || n == "insert" || mcp_owns(n);
}
bool tool_known(const std::string& n) {
    return n == "bash" || n == "read" || n == "search" || n == "write" || n == "edit" || n == "insert" || n == "agent" || mcp_owns(n);
}

// Small models drift on argument names; accept the common aliases.
static std::string arg_str(const Json& a, std::initializer_list<const char*> keys, bool* found = nullptr) {
    for (const char* k : keys) {
        const Json& v = a[k];
        if (v.is_str()) {
            if (found) *found = true;
            return v.str();
        }
        if (v.is_num() || v.is_bool()) {
            if (found) *found = true;
            return v.dump();
        }
    }
    if (found) *found = false;
    return "";
}

// Absolute, without "." and "..": one name per file however the model writes it.
// shortcut: lexical, symlinks are not resolved; upgrade to realpath if that matters.
static std::string norm_path(const std::string& path) {
    std::string p = expand_home(path);
    if (p.empty() || p[0] != '/') p = cwd() + "/" + p;
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= p.size()) {
        size_t e = p.find('/', i);
        if (e == std::string::npos) e = p.size();
        std::string seg = p.substr(i, e - i);
        if (seg == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(seg);
        }
        i = e + 1;
    }
    std::string norm;
    for (auto& x : parts) norm += "/" + x;
    return norm;
}

bool path_outside_cwd(const std::string& path) {
    std::string norm = norm_path(path), root = cwd();
    return !(norm == root || starts_with(norm, (root + "/").c_str()));
}

static std::string arg_path(const Json& a);

std::string tool_always_key(const std::string& n, const Json& a) {
    if (n == "write" || n == "edit" || n == "insert") return path_outside_cwd(arg_path(a)) ? "" : n;
    if (n != "bash") return n;
    std::string c = trim(arg_str(a, {"command", "cmd"}));
    if (c.find_first_of(";&|`$<>\n(") != std::string::npos) return "";
    std::vector<std::string> w = split_args(c);
    if (w.empty()) return "";
    std::string key = w[0], name = lower(key.substr(key.rfind('/') + 1));  // lower: macOS finds RM too
    name.resize(strcspn(name.c_str(), "0123456789."));                     // python3.12, mkfs.ext4
    if (name == "git") {
        if (w.size() < 2 || w[1][0] == '-') return "";  // git -C x push: the subcommand is unclear
        w[1] = " " + w[1];
        key += w[1];
        name += w[1];
    }
    // no globs, FOO=1 cmd or escape codes
    if (key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 /._+-") != std::string::npos)
        return "";
    // Destructive, or able to run any other command.
    // shortcut: a denylist cannot be complete; switch to an allowlist if unknown wrappers become a problem.
    if (ends_with(name, "sh") || ends_with(name, "awk") ||
        strstr("  rm rmdir dd mkfs shred chmod chown mv kill pkill killall sudo doas env find fd xargs parallel sed "
               "git push git reset git clean git checkout git restore git rm git config git rebase git bisect git submodule "
               "python perl ruby node deno bun php lua osascript nohup time timeout nice command builtin exec eval source "
               "watch script docker npx uv uvx ",
               (" " + name + " ").c_str()))
        return "";
    return "bash:" + key;
}

// shortcut: matches words to catch accidents, a script can still delete things; sandbox the shell if you need a boundary.
bool bash_destructive(const std::string& cmd) {
    std::string w;
    bool find = false;
    int git = 0;  // 1: the next word is the subcommand; 2: flags came first, look at every word (values may hold spaces)
    for (size_t i = 0; i <= cmd.size(); ++i) {
        char c = i < cmd.size() ? cmd[i] : '\n';
        if (c == '\\' && cmd[i + 1] == '\n') ++i;  // line continuation
        if (c == '\\' || c == '"' || c == '\'') continue;
        if (!strchr(" \t\r\n;&|`$<>(){}", c)) {
            w += c;
            continue;
        }
        if (!w.empty()) {
            w = lower(w.substr(w.rfind('/') + 1));  // lower: macOS finds RM too
            std::string key = " " + w + " ";
            if (strstr(" rm rmdir dd mkfs shred sudo doas ", key.c_str()) || starts_with(w, "mkfs.")) return true;
            if (git && strstr(" push reset clean restore ", key.c_str())) return true;
            if (find && w == "-delete") return true;
            if (w == "find") find = true;
            if (git < 2) git = w == "git" ? 1 : git && w[0] == '-' ? 2 : 0;
            w.clear();
        }
        if (strchr("\n;&|", c)) git = 0;
    }
    return false;
}

// Models invent names for the path argument (filepath, file_name, ...): take any string key that looks like one.
static std::string arg_path(const Json& a) {
    std::string p = arg_str(a, {"path", "file_path", "file"});
    for (size_t i = 0; p.empty() && i < a.members().size(); ++i) {
        const auto& m = a.members()[i];
        if (m.second.is_str() && (m.first.find("path") != std::string::npos || m.first.find("file") != std::string::npos ||
                                  m.first.find("name") != std::string::npos))
            p = m.second.str();
    }
    // They also drop the leading slash of an absolute path. The relative reading wins when it exists, and in a
    // directory like /src, where "src/a.c" is more likely a new subdirectory.
    std::string bare = cwd().substr(1);
    if (bare.find('/') != std::string::npos && starts_with(p + "/", (bare + "/").c_str()) && access(bare.c_str(), F_OK) != 0)
        p = "/" + p;
    return p;
}

std::string tool_path(const Json& args, std::string& shown) {
    shown = arg_path(args);
    return shown.empty() ? "" : norm_path(shown);
}

static std::string arg_keys(const Json& a) {
    std::string k;
    for (auto& m : a.members())
        k += (k.empty() ? "" : ", ") + m.first;
    return k;
}

static long arg_long(const Json& a, const char* key, long def) {
    const Json& v = a[key];
    if (v.is_num()) return (long)v.integer();
    if (v.is_str() && !v.str().empty()) return atol(v.str().c_str());
    return def;
}

static ToolOutput fail(const std::string& msg) {
    ToolOutput o;
    o.text = "Error: " + msg;
    o.summary = msg;
    o.error = true;
    return o;
}

static std::vector<std::string> marked(const std::string& text, const char* mark, size_t max) {
    std::vector<std::string> out;
    auto lines = split_lines(text);
    for (size_t i = 0; i < lines.size() && i < max; ++i)
        out.push_back(mark + lines[i]);
    if (lines.size() > max) out.push_back(fmt("%s… %zu more line(s) hidden", mark, lines.size() - max));
    return out;
}

// The pairs of an edit call's `edits` array; `bad` becomes the 1-based index of an item without new_string (else 0).
static std::vector<std::pair<std::string, std::string>> edit_list(const Json& a, size_t& bad) {
    std::vector<std::pair<std::string, std::string>> list;
    bad = 0;
    if (!a["edits"].is_arr()) return list;
    for (auto& e : a["edits"].items()) {
        bool has = false;
        std::string nw = arg_str(e, {"new_string", "new"}, &has);
        if (!has && !bad) bad = list.size() + 1;
        list.emplace_back(arg_str(e, {"old_string", "old"}), nw);
    }
    return list;
}

std::string tool_title(const std::string& name, const Json& a) {
    if (mcp_owns(name)) return a.dump();
    if (name == "bash") {
        std::string c = arg_str(a, {"command", "cmd"});
        size_t nl = c.find('\n');
        return nl == std::string::npos ? c : c.substr(0, nl) + " …";
    }
    if (name == "agent") return plural(a["tasks"].size(), "task");
    std::string path = arg_path(a);
    if (name == "read") {
        long off = arg_long(a, "offset", 0), lim = arg_long(a, "limit", 0);
        if (off > 0 || lim > 0) path += fmt(" [%ld+%ld]", off > 0 ? off : 1, lim);
        return path;
    }
    if (name == "search") {
        std::string t = arg_str(a, {"pattern", "query", "regex", "text", "search", "term", "q"}), g = arg_str(a, {"glob", "include"});
        return t + (g.empty() ? "" : "  " + g) + (path.empty() ? "" : "  in " + path);
    }
    if (name == "write") return path + " (" + plural(count_lines(arg_str(a, {"content", "text"})), "line") + ")";
    if (name == "insert") return path + fmt(" after line %ld", arg_long(a, "line", 0));
    return path;
}

std::vector<std::string> tool_change_preview(const std::string& name, const Json& a) {
    // Same key order as tool_run: the preview must show the text that is really written.
    if (name == "write") return marked(arg_str(a, {"content", "text"}), "+ ", 8);
    if (name == "insert") return marked(arg_str(a, {"text", "content", "new_string"}), "+ ", 8);
    if (name == "edit") {
        size_t bad;
        auto list = edit_list(a, bad);
        if (list.empty()) list.emplace_back(arg_str(a, {"old_string", "old"}), arg_str(a, {"new_string", "new"}));
        std::vector<std::string> out;
        for (auto& e : list) {
            auto del = marked(e.first, "- ", 8), add = marked(e.second, "+ ", 8);
            out.insert(out.end(), del.begin(), del.end());
            out.insert(out.end(), add.begin(), add.end());
        }
        return out;
    }
    if (name == "bash") {
        auto lines = split_lines(arg_str(a, {"command", "cmd"}));
        if (lines.size() > 1) return marked(arg_str(a, {"command", "cmd"}), "  ", lines.size());
    }
    return {};
}

// ------------------------------------------------------------------ read

namespace {
// path -> (mtime, size) as clil last read or wrote it.
// shortcut: second-resolution mtime + size, so a same-size change within one second goes unnoticed; use st_mtimespec if that matters
std::map<std::string, std::pair<long long, long long>> g_seen;

std::pair<long long, long long> file_stamp(const std::string& p) {
    struct stat st;
    if (stat(p.c_str(), &st) != 0) return {-1, -1};
    return {(long long)st.st_mtime, (long long)st.st_size};
}
void remember(const std::string& p) {
    g_seen[p] = file_stamp(p);
}
std::string stale_note(const std::string& p) {
    auto it = g_seen.find(p);
    if (it == g_seen.end() || it->second == file_stamp(p)) return "";
    return "\nNote: the file changed since you last read it (edited outside clil?); check that the result is right.";
}
}  // namespace

void tool_forget_reads() {
    g_seen.clear();
}

ToolOutput run_read(const std::string& path, long offset, long limit, size_t cap) {
    std::string p = expand_home(path);
    if (p.empty()) return fail("missing 'path'");
    ToolOutput o;
    if (is_dir(p)) {
        DIR* d = opendir(p.c_str());
        if (!d) return fail(p + ": " + strerror(errno));
        std::vector<std::string> names;
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            names.push_back(is_dir(p + "/" + n) ? n + "/" : n);
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        for (auto& n : names) {
            if (o.text.size() + n.size() + 1 > cap) {
                o.text += fmt("[... %zu entries total]\n", names.size());
                break;
            }
            o.text += n + "\n";
        }
        if (names.empty()) o.text = "(empty directory)";
        o.summary = plural(names.size(), "entry", "entries");
        return o;
    }
    std::string data, err;
    if (!read_file(p, data, err)) return fail(err);
    remember(p);
    if (memchr(data.data(), 0, std::min<size_t>(data.size(), 8192))) {
        o.text = fmt("(binary file, %zu bytes, not shown)", data.size());
        o.summary = "binary file";
        return o;
    }
    auto lines = split_lines(data);
    long total = (long)lines.size();
    long first = offset > 0 ? offset : 1;
    long max = limit > 0 ? limit : total;
    long i = first - 1;
    for (; i < total && i - (first - 1) < max; ++i) {
        std::string l = lines[(size_t)i];
        if (l.size() > 500) l = utf8_clip(l, 500);
        if (o.text.size() + l.size() + 1 > cap) break;
        o.text += fmt("%ld│", i + 1) + l + "\n";
    }
    long shown = i - (first - 1);
    if (total == 0)
        o.text = "(empty file)";
    else if (first > total)
        o.text = fmt("(file has only %ld lines)", total);
    else if (first > 1 || i < total)
        o.text += fmt("[lines %ld-%ld of %ld%s]", first, i, total,
                      i < total ? fmt("; continue with offset=%ld", i + 1).c_str() : "");
    o.text = utf8_clean(o.text);
    o.summary = (first > 1 || i < total) ? fmt("lines %ld-%ld of %ld", first, i, total) : plural((size_t)shown, "line");
    return o;
}

// ------------------------------------------------------------------ edit

// What the file really contains near the intended spot, so the model can retry at once.
static std::string file_context(const std::string& data, const std::string& old_s, size_t cap) {
    if (data.size() <= cap) return data;
    auto lines = split_lines(data);
    size_t hit = 0;
    for (auto& l : split_lines(old_s)) {
        std::string t = trim(l);
        if (t.empty()) continue;
        for (size_t i = 0; i < lines.size(); ++i)
            if (lines[i].find(t) != std::string::npos) {
                hit = i;
                break;
            }
        break;
    }
    size_t from = hit > 15 ? hit - 15 : 0;
    std::string out = fmt("[lines %zu+ of %zu]\n", from + 1, lines.size());
    for (size_t i = from; i < lines.size() && out.size() + lines[i].size() < cap; ++i)
        out += lines[i] + "\n";
    return out;
}

static ToolOutput edit_fail(const std::string& path, const std::string& why, const std::string& data,
                            const std::string& old_s, size_t cap) {
    ToolOutput o;
    o.error = true;
    o.summary = why;
    o.text = "Error: " + why + ". The file was NOT changed. Current content of " + path +
             " (copy old_string exactly from it and call edit again):\n" + utf8_clean(file_context(data, old_s, cap));
    return o;
}

namespace {
struct Backup {
    std::string path, data;
    bool existed;
};
std::vector<std::vector<Backup>> g_undo;  // one group per turn that changed files, oldest first
bool g_new_turn = true;

void backup(const std::string& path) {
    std::string p = path[0] == '/' ? path : cwd() + "/" + path;  // still right for /undo after a /cd
    if (g_new_turn) {
        g_undo.emplace_back();
        g_new_turn = false;
        if (g_undo.size() > 10) g_undo.erase(g_undo.begin());
    }
    for (auto& b : g_undo.back())
        if (b.path == p) return;  // keep the state from before the turn
    Backup b{p, "", is_file(p)};
    std::string err;
    if (b.existed) read_file(p, b.data, err);
    g_undo.back().push_back(b);
}
}  // namespace

void tool_new_turn() {
    g_new_turn = true;
}

std::vector<std::string> tool_undo(std::string& err) {
    std::vector<std::string> done;
    if (g_undo.empty()) return done;
    std::vector<Backup> group = std::move(g_undo.back());
    g_undo.pop_back();
    g_new_turn = true;
    for (auto& b : group) {
        std::string e;
        if (b.existed ? write_file(b.path, b.data, e) : unlink(b.path.c_str()) == 0 || errno == ENOENT)
            done.push_back(b.path);
        else
            err += (err.empty() ? "" : "; ") + (e.empty() ? b.path + ": " + strerror(errno) : e);
    }
    return done;
}

// Models copy read's "12│" line-number prefixes into their edits; drop them when every line has one.
static std::string strip_line_numbers(const std::string& s) {
    auto lines = split_lines(s);
    std::string out;
    size_t seen = 0;
    for (auto& l : lines) {
        size_t i = 0;
        while (i < l.size() && isdigit((unsigned char)l[i])) ++i;
        bool has = i > 0 && l.compare(i, 3, "│") == 0;
        if (!has && !trim(l).empty()) return s;
        if (has) ++seen;
        out += has ? l.substr(i + 3) : l;
        out += '\n';
    }
    if (!seen) return s;
    if (s.back() != '\n') out.pop_back();
    return out;
}

// The changed lines (first..first+n-1, 1-based) with 2 lines of context, in read's format.
static std::string changed_lines(const std::string& data, size_t first, size_t n) {
    auto lines = split_lines(data);
    size_t from = first > 2 ? first - 2 : 1, to = std::min(lines.size(), first + std::min<size_t>(n, 12) + 1);
    std::string out = "\n";
    for (size_t i = from; i <= to; ++i)
        out += fmt("%zu│", i) + utf8_clip(lines[i - 1], 200) + "\n";
    if (n > 12) out += "[...]\n";
    return out;
}

// Models write \n; in a file with \r\n line endings the new text gets those too.
static std::string match_eol(const std::string& s, const std::string& data) {
    size_t nl = data.find('\n');
    if (nl == std::string::npos || !nl || data[nl - 1] != '\r' || s.find('\r') != std::string::npos) return s;
    std::string out;
    for (char c : s) {
        if (c == '\n') out += '\r';
        out += c;
    }
    return out;
}

ToolOutput run_insert(const std::string& path, long line, const std::string& text, size_t cap) {
    std::string p = expand_home(path);
    if (p.empty()) return fail("missing 'path'");
    if (text.empty()) return fail("missing 'text'");
    std::string data, err;
    if (!read_file(p, data, err)) return fail(err + "; the file was NOT changed");
    auto lines = split_lines(data);
    if (line < 0 || line > (long)lines.size())
        return fail(fmt("line %ld is out of range: %s has %zu lines. The file was NOT changed. Use read to get line numbers",
                        line, path.c_str(), lines.size()));
    std::string ins = strip_line_numbers(text);
    if (ins.back() != '\n') ins += '\n';
    ins = match_eol(ins, data);
    size_t at = 0;  // byte offset just after line `line`
    for (long i = 0; i < line; ++i) {
        size_t nl = data.find('\n', at);
        at = nl == std::string::npos ? data.size() : nl + 1;
    }
    if (at == data.size() && at > 0 && data.back() != '\n') ins = "\n" + ins;
    data.insert(at, ins);
    std::string note = stale_note(p);
    backup(p);
    if (!write_file(p, data, err)) return fail(err);
    remember(p);
    (void)cap;
    ToolOutput o;
    o.text = fmt("Inserted %zu lines into %s after line %ld", count_lines(ins), path.c_str(), line) +
             changed_lines(data, (size_t)line + 1, count_lines(ins)) + note;
    o.summary = fmt("after line %ld: +%zu lines", line, count_lines(ins));
    return o;
}

static std::string indent_of(const std::string& line) {
    return line.substr(0, std::min(line.find_first_not_of(" \t"), line.size()));
}

// `old_lines` matched `file_lines` apart from indentation. When the model kept its own (wrong) indentation in the new
// text, add what it left out, so the result lines up with the file.
static std::string restore_indent(const std::string& text, const std::vector<std::string>& old_lines,
                                  const std::vector<std::string>& file_lines) {
    std::string first, rest;  // often only the first line lost its indentation
    bool others = false;
    for (size_t i = 0; i < old_lines.size(); ++i) {
        if (trim(old_lines[i]).empty()) continue;
        std::string have = indent_of(file_lines[i]), given = indent_of(old_lines[i]);
        if (!ends_with(have, given.c_str())) return text;
        std::string missing = have.substr(0, have.size() - given.size());
        if (!i)
            first = rest = missing;
        else if (!others)
            rest = missing, others = true;
        else if (missing != rest)
            return text;
    }
    auto lines = split_lines(text);
    if (lines.empty() || indent_of(lines[0]) != indent_of(old_lines[0])) return text;
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i)
        out += (i ? "\n" : "") + (trim(lines[i]).empty() ? "" : i ? rest : first) + lines[i];
    return out;
}

// Replaces the one place where old_in occurs in `data`. On failure `data` is untouched and `why` says what is wrong.
static bool apply_edit(std::string& data, const std::string& old_in, const std::string& new_in, std::string& why,
                       size_t& line) {
    std::string old_s = match_eol(strip_line_numbers(old_in), data), new_s = match_eol(strip_line_numbers(new_in), data);
    if (old_s.empty()) {
        why = "old_string is empty; use write to create a file";
        return false;
    }
    size_t at = std::string::npos, n = 0;
    for (size_t f = data.find(old_s); f != std::string::npos; f = data.find(old_s, f + 1))
        if (++n == 1) at = f;
    if (n > 1) {
        why = fmt("old_string occurs %zu times; include more surrounding lines to make it unique", n);
        return false;
    }

    size_t len = old_s.size();
    std::string repl = new_s;
    if (n == 0) {
        // Fallback: same lines ignoring indentation / trailing spaces.
        auto want = split_lines(old_s);
        while (!want.empty() && trim(want.back()).empty())
            want.pop_back();
        while (!want.empty() && trim(want.front()).empty())
            want.erase(want.begin());
        std::vector<size_t> starts;  // byte offset of every line
        for (size_t s = 0; s < data.size();) {
            starts.push_back(s);
            size_t e = data.find('\n', s);
            if (e == std::string::npos) break;
            s = e + 1;
        }
        size_t k = want.size(), hits = 0, hit = 0;
        for (size_t i = 0; k && i + k <= starts.size(); ++i) {
            bool ok = true;
            for (size_t j = 0; ok && j < k; ++j) {
                size_t s = starts[i + j];
                size_t e = data.find('\n', s);
                if (e == std::string::npos) e = data.size();
                ok = trim(data.substr(s, e - s)) == trim(want[j]);
            }
            if (ok) hits++, hit = i;
        }
        if (hits != 1) {
            why = hits ? fmt("old_string matches %zu places; include more lines", hits)
                       : std::string("old_string not found in the file");
            return false;
        }
        at = starts[hit];
        size_t e = data.find('\n', starts[hit + k - 1]);
        len = (e == std::string::npos ? data.size() : e) - at;
        if (data[at + len - 1] == '\r') --len;
        while (!repl.empty() && (repl.back() == '\n' || repl.back() == '\r'))
            repl.pop_back();
        while (!repl.empty() && (repl.front() == '\n' || repl.front() == '\r'))
            repl.erase(0, 1);
        repl = restore_indent(repl, want, split_lines(data.substr(at, len)));
    }
    data.replace(at, len, repl);
    line = 1 + (size_t)std::count(data.begin(), data.begin() + (long)at, '\n');
    return true;
}

ToolOutput run_edit(const std::string& path, const std::string& old_in, const std::string& new_in, size_t cap) {
    std::string p = expand_home(path);
    if (p.empty()) return fail("missing 'path'");
    if (strip_line_numbers(old_in).empty()) return fail("old_string is empty; use write to create a file");
    std::string data, err, why;
    if (!read_file(p, data, err)) return fail(err + "; the file was NOT changed");
    size_t line = 0;
    if (!apply_edit(data, old_in, new_in, why, line)) return edit_fail(path, why, data, strip_line_numbers(old_in), cap);
    std::string note = stale_note(p);
    backup(p);
    if (!write_file(p, data, err)) return fail(err);
    remember(p);
    size_t del = count_lines(strip_line_numbers(old_in)), add = count_lines(strip_line_numbers(new_in));
    ToolOutput o;
    o.text = fmt("Edited %s at line %zu (-%zu +%zu lines)", path.c_str(), line, del, add) +
             changed_lines(data, line, add) + note;
    o.summary = fmt("line %zu: -%zu +%zu", line, del, add);
    return o;
}

// All edits apply in order to the file as the previous ones left it, or none at all.
ToolOutput run_edits(const std::string& path, const std::vector<std::pair<std::string, std::string>>& list,
                     size_t cap) {
    std::string p = expand_home(path);
    if (p.empty()) return fail("missing 'path'");
    std::string orig, err, why;
    if (!read_file(p, orig, err)) return fail(err + "; the file was NOT changed");
    std::string data = orig;
    size_t line = 0;
    for (size_t i = 0; i < list.size(); ++i)
        if (!apply_edit(data, list[i].first, list[i].second, why, line))
            return edit_fail(path, fmt("edit %zu of %zu: ", i + 1, list.size()) + why, orig,
                             strip_line_numbers(list[i].first), cap);
    std::string note = stale_note(p);
    backup(p);
    if (!write_file(p, data, err)) return fail(err);
    remember(p);
    ToolOutput o;
    o.text = fmt("Edited %s: %zu edits applied", path.c_str(), list.size()) + note;
    o.summary = plural(list.size(), "edit");
    return o;
}

// ------------------------------------------------------------------ search

namespace {
struct Search {
    regex_t re;
    bool has_re = false;
    std::string glob, out;
    std::vector<std::string> ignore;  // file/dir names (fnmatch patterns) to skip
    size_t cap, matches = 0, files = 0;
    bool full = false;
};

const size_t kMaxMatches = 100;

void search_file(Search& s, const std::string& path) {
    if (!s.glob.empty()) {
        std::string g = s.glob, name = path.substr(path.rfind('/') + 1);
        while (starts_with(g, "**/") || starts_with(g, "./"))
            g.erase(0, g.find('/') + 1);
        if (g.find('/') != std::string::npos) {  // about the whole path; "a/**/b" also matches a/b
            for (size_t p; (p = g.find("**/")) != std::string::npos;)
                g.replace(p, 3, "*");
            g = "*/" + g, name = "/" + path;
        }
        if (fnmatch(g.c_str(), name.c_str(), 0) != 0) return;
    }
    if (!s.has_re) {
        ++s.matches;
        s.out += path + "\n";
        return;
    }
    std::string data, err;
    struct stat st;  // size first: a folder with model files must not be read into memory
    if (stat(path.c_str(), &st) != 0 || st.st_size > (2 << 20) || !read_file(path, data, err)) return;
    if (memchr(data.data(), 0, std::min<size_t>(data.size(), 8192))) return;
    ++s.files;
    size_t ln = 0;
    for (auto& line : split_lines(data)) {
        ++ln;
        if (regexec(&s.re, line.c_str(), 0, nullptr, 0) != 0) continue;
        s.out += path + ":" + std::to_string(ln) + ":" + utf8_clip(utf8_clean(line), 200) + "\n";
        if (++s.matches >= kMaxMatches || s.out.size() >= s.cap) {
            s.full = true;
            return;
        }
    }
}

void search_dir(Search& s, const std::string& dir) {
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> names;
    while (dirent* e = readdir(d))
        names.push_back(e->d_name);
    closedir(d);
    std::sort(names.begin(), names.end());
    for (auto& n : names) {
        if (s.full || g_interrupted) return;
        if (n == "." || n == "..") continue;
        bool skip = false;
        for (auto& g : s.ignore)
            skip |= fnmatch(g.c_str(), n.c_str(), 0) == 0;
        if (skip) continue;
        std::string p = dir == "." ? n : dir + (dir.back() == '/' ? "" : "/") + n;
        struct stat st;
        if (is_file(p))
            search_file(s, p);
        else if (lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode))  // not through links: they can form a loop
            search_dir(s, p);
    }
}
}  // namespace

// POSIX regex lacks \d; rewrite it (shortcut: wrong inside [...], where \d stays literal-ish).
static std::string expand_digit_class(const std::string& p) {
    std::string r;
    for (size_t i = 0; i < p.size(); ++i) {
        if (p[i] == '\\' && i + 1 < p.size()) {
            if (p[i + 1] == 'd')
                r += "[0-9]";
            else
                r += p.substr(i, 2);
            ++i;
        } else
            r += p[i];
    }
    return r;
}

ToolOutput run_search(const std::string& pattern, const std::string& path, const std::string& glob, bool icase,
                      size_t cap) {
    Search s;
    s.cap = cap;
    s.glob = glob;
    if (!pattern.empty()) {
        int flags = REG_EXTENDED | REG_NOSUB | (icase ? REG_ICASE : 0);
#ifdef REG_ENHANCED
        flags |= REG_ENHANCED;  // macOS: \w \s \b
#endif
        int rc = regcomp(&s.re, expand_digit_class(pattern).c_str(), flags);
        if (rc != 0) {
            char msg[128];
            regerror(rc, &s.re, msg, sizeof msg);
            return fail(std::string("invalid regex: ") + msg);
        }
        s.has_re = true;
    }
    std::string p = path.empty() ? "." : expand_home(path);
    s.ignore = {".git", "node_modules", "build", ".venv", "dist", "target", "__pycache__", ".cache"};
    std::string gi, gerr;
    // shortcut: only plain names/globs from the root .gitignore (no nested files, paths or "!" rules); upgrade if it hides too much or too little
    if (is_dir(p) && read_file(p + "/.gitignore", gi, gerr))
        for (auto& l : split_lines(gi)) {
            std::string e = trim(l);
            if (!e.empty() && e[0] == '/') e.erase(0, 1);
            if (!e.empty() && e.back() == '/') e.pop_back();
            if (!e.empty() && e[0] != '#' && e[0] != '!' && e.find('/') == std::string::npos) s.ignore.push_back(e);
        }
    if (is_dir(p))
        search_dir(s, p);
    else if (is_file(p))
        search_file(s, p);
    else {
        if (s.has_re) regfree(&s.re);
        return fail(p + ": no such file or directory");
    }
    if (s.has_re) regfree(&s.re);
    ToolOutput o;
    o.text = head_tail(s.out, cap);
    if (s.full) o.text += fmt("\n[stopped at %zu matches; narrow the pattern or path]", s.matches);
    if (s.matches == 0) o.text = "(no matches)";
    o.summary = s.has_re ? plural(s.matches, "match", "matches") + " in " + plural(s.files, "file")
                         : plural(s.matches, "file");
    auto lines = split_lines(o.text);
    for (size_t i = 0; i < lines.size() && i < 6; ++i)
        o.preview.push_back(utf8_clip(lines[i], 300));
    if (lines.size() > 6) o.preview.push_back(fmt("… %zu more lines", lines.size() - 6));
    return o;
}

// ------------------------------------------------------------------ bash

bool g_sandbox = false;

static std::string real_path(const char* p) {
    char* r = realpath(p, nullptr);
    std::string s = r ? r : "";
    free(r);
    return s;
}

// write/edit run inside clil itself, so the same limits are checked here. Symlinks count for where they lead.
static bool sandbox_allows(const std::string& path) {
    std::string p = expand_home(path), real;
    if (p[0] != '/') p = cwd() + "/" + p;
    while ((real = real_path(p.c_str())).empty()) {  // climb to the deepest part that exists
        struct stat st;
        size_t slash = p.rfind('/');
        std::string seg = p.substr(slash + 1);
        if (lstat(p.c_str(), &st) == 0 || seg == "..") return false;  // dangling link, or .. below a missing directory
        p.resize(slash ? slash : 1);
    }
    const char* t = getenv("TMPDIR");
    for (const char* d : {".", t && *t ? t : "/tmp", "/tmp", "/var/tmp"}) {
        std::string root = real_path(d);
        if (!root.empty() && (real == root || root == "/" || starts_with(real, (root + "/").c_str()))) return true;
    }
    return false;
}

[[noreturn]] static void sandbox_fail(const char* why) {
    dprintf(2, "clil: command not run, --sandbox failed: %s (%s)\n", why, strerror(errno));
    _exit(126);
}

// Replaces the forked child with sh, confined to writing in `work`, `tmp` and the system temp directories.
[[noreturn]] static void exec_sandboxed(const char* cmd, const std::string& work, const std::string& tmp) {
#ifdef __APPLE__
    // Paths go in as parameters: quotes or parentheses in a directory name cannot change the profile.
    static const char* kProfile =
        "(version 1)(allow default)(deny file-write*)(allow file-write*"
        "(subpath (param \"WORK\"))(subpath (param \"TMP\"))(subpath \"/private/tmp\")(subpath \"/private/var/tmp\")"
        "(subpath \"/dev/fd\")(literal \"/dev/null\")(literal \"/dev/zero\")(literal \"/dev/tty\")"
        "(literal \"/dev/stdout\")(literal \"/dev/stderr\")(literal \"/dev/dtracehelper\"))";
    execl("/usr/bin/sandbox-exec", "sandbox-exec", "-D", ("WORK=" + work).c_str(), "-D", ("TMP=" + tmp).c_str(), "-p",
          kProfile, "/bin/sh", "-c", cmd, (char*)nullptr);
    sandbox_fail("cannot start /usr/bin/sandbox-exec");
#elif defined(LANDLOCK_CREATE_RULESET_VERSION) && defined(SYS_landlock_create_ruleset)
    long abi = syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) sandbox_fail("no Landlock in this kernel");
    landlock_ruleset_attr rules = {};
    rules.handled_access_fs = LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR |
                              LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_CHAR |
                              LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
                              LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK | LANDLOCK_ACCESS_FS_MAKE_SYM;
    // By number: headers older than the running kernel lack the names.
    const unsigned long long kRefer = 1ULL << 13, kTruncate = 1ULL << 14;
    if (abi >= 2) rules.handled_access_fs |= kRefer;  // without it, moves between directories fail with EXDEV
    if (abi >= 3) rules.handled_access_fs |= kTruncate;
    int rs = (int)syscall(SYS_landlock_create_ruleset, &rules, sizeof rules, 0);
    if (rs < 0) sandbox_fail("cannot create the Landlock rules");
    for (const char* p : {work.c_str(), tmp.c_str(), "/tmp", "/var/tmp", "/dev/shm", "/dev/null", "/dev/zero", "/dev/tty"}) {
        landlock_path_beneath_attr rule = {};
        struct stat st;
        rule.parent_fd = open(p, O_PATH | O_CLOEXEC);
        if (rule.parent_fd < 0) continue;  // a missing rule only makes the sandbox tighter
        rule.allowed_access = rules.handled_access_fs;
        if (fstat(rule.parent_fd, &st) == 0 && !S_ISDIR(st.st_mode))  // other rights are invalid on a file
            rule.allowed_access &= LANDLOCK_ACCESS_FS_WRITE_FILE | kTruncate;
        if (syscall(SYS_landlock_add_rule, rs, LANDLOCK_RULE_PATH_BENEATH, &rule, 0) != 0)
            sandbox_fail("cannot add a Landlock rule");
        close(rule.parent_fd);
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || syscall(SYS_landlock_restrict_self, rs, 0) != 0)
        sandbox_fail("cannot apply the Landlock rules");
    close(rs);
    execl("/bin/sh", "sh", "-c", cmd, (char*)nullptr);
    _exit(127);
#else
    (void)cmd, (void)work, (void)tmp;
    errno = ENOSYS;
    sandbox_fail("built without Landlock support");
#endif
}

ToolOutput run_bash(const std::string& cmd, size_t cap, int timeout_s) {
    if (trim(cmd).empty()) return fail("missing 'command'");
    std::string work, tmp;
    if (g_sandbox) {
        const char* t = getenv("TMPDIR");
        work = real_path("."), tmp = real_path(t && *t ? t : "/tmp");
        if (work.empty() || tmp.empty())
            return fail("command not run, --sandbox failed: cannot resolve the working directory or $TMPDIR");
    }
    int pfd[2];
    if (pipe(pfd) < 0) return fail(std::string("pipe: ") + strerror(errno));
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return fail(std::string("fork: ") + strerror(errno));
    if (pid == 0) {
        setpgid(0, 0);  // own group: ^C and timeouts kill the whole pipeline
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, 0);
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        close(pfd[0]);
        close(pfd[1]);
        setenv("PAGER", "cat", 1);
        setenv("GIT_PAGER", "cat", 1);
        setenv("GIT_TERMINAL_PROMPT", "0", 1);
        setenv("NO_COLOR", "1", 1);
        if (g_sandbox) exec_sandboxed(cmd.c_str(), work, tmp);
        execl("/bin/sh", "sh", "-c", cmd.c_str(), (char*)nullptr);
        _exit(127);
    }
    setpgid(pid, pid);
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);

    std::string out;
    size_t dropped = 0;
    double t0 = now_secs(), exited_at = 0, term_at = 0;
    int status = 0;
    bool done = false, timed_out = false, interrupted = false, eof = false;
    char buf[8192];
    for (;;) {
        if (eof) {
            usleep(2000);
        } else {
            pollfd p{pfd[0], POLLIN, 0};
            if (poll(&p, 1, 100) > 0) {
                ssize_t n = read(pfd[0], buf, sizeof buf);
                if (n > 0) {
                    if (out.size() < (4u << 20))
                        out.append(buf, (size_t)n);
                    else
                        dropped += (size_t)n;
                } else if (n == 0)
                    eof = true;
            }
        }
        if (!done && waitpid(pid, &status, WNOHANG) == pid) done = true, exited_at = now_secs();
        double t = now_secs();
        // Background jobs may keep the pipe open; stop shortly after the shell exits.
        if (done && (eof || t - exited_at > 0.3)) break;
        if (!done && term_at == 0 && (g_interrupted || (timeout_s > 0 && t - t0 > timeout_s))) {
            interrupted = g_interrupted != 0;
            timed_out = !interrupted;
            kill(-pid, SIGTERM);
            term_at = t;
        }
        if (!done && term_at > 0 && t - term_at > 2) kill(-pid, SIGKILL);
    }
    close(pfd[0]);
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);

    std::string text = utf8_clean(clean_terminal_output(out));
    while (!text.empty() && text.back() == '\n')
        text.pop_back();
    size_t nlines = count_lines(text);
    ToolOutput o;
    auto lines = split_lines(text);
    size_t show = std::min<size_t>(lines.size(), 6);
    size_t from = code != 0 ? lines.size() - show : 0;  // failures: the tail matters
    for (size_t i = from; i < from + show; ++i)
        o.preview.push_back(utf8_clip(lines[i], 300));
    if (lines.size() > show) o.preview.push_back(fmt("… %zu more lines", lines.size() - show));

    o.text = head_tail(text, cap);
    if (dropped) o.text += fmt("\n[%zu more bytes not captured]", dropped);
    if (timed_out) o.text += fmt("\n[killed: timed out after %ds]", timeout_s);
    if (interrupted) o.text += "\n[interrupted by user]";
    std::string hint;
    int sig = code - 128;  // sh reports a crashed child this way too
    if ((sig == SIGSEGV || sig == SIGABRT || sig == SIGBUS || sig == SIGFPE) && text.find("Sanitizer") == std::string::npos)
        hint = fmt("\n[crashed: %s; if it is C or C++, rebuild with -g -fsanitize=address,undefined to see where]", strsignal(sig));
    if (code == 127 && timeout_s > 0 && text.find(": timeout: ") != std::string::npos)
        hint = fmt("\n[timeout does not exist here; run the command without it, clil stops commands after %ds]", timeout_s);
    o.text += o.text.empty() ? fmt("(no output) [exit %d]", code) : fmt("\n[exit %d]", code);
    o.text += hint;
    o.summary =
        timed_out ? fmt("timed out after %ds", timeout_s) : fmt("exit %d · %s", code, plural(nlines, "line").c_str());
    o.error = code != 0;
    return o;
}

// ------------------------------------------------------------------ dispatch

ToolOutput tool_run(const std::string& name, const Json& a, size_t cap, int timeout_s) {
    if (!a.is_obj()) return fail("arguments must be a JSON object");
    if (mcp_owns(name)) return mcp_call(name, a, cap, timeout_s);
    if (a.size() == 0) {  // small models sometimes call a tool with {}; show them the shape instead of a bare "missing"
        const char* ex = name == "bash"     ? R"({"command":"make test"})"
                         : name == "read"   ? R"({"path":"src/main.cpp","offset":1,"limit":60})"
                         : name == "search" ? R"({"pattern":"kSchemas","glob":"*.cpp"})"
                         : name == "write"  ? R"({"path":"notes.txt","content":"text"})"
                         : name == "insert" ? R"({"path":"src/a.cpp","line":10,"text":"int x;"})"
                         : name == "edit"   ? R"({"path":"src/a.cpp","old_string":"a","new_string":"b"})"
                                            : nullptr;
        if (ex) return fail("'" + name + "' was called with NO arguments. Fill in the arguments, e.g. " + ex);
    }
    if (name == "bash") return run_bash(arg_str(a, {"command", "cmd"}), cap, timeout_s);
    std::string path = arg_path(a);
    if (path.empty() && (name == "read" || name == "write" || name == "edit" || name == "insert"))
        return fail("missing 'path' (you sent: " + arg_keys(a) + "). Use the exact argument name 'path', e.g. {\"path\":\"src/main.cpp\"}");
    if (g_sandbox && (name == "write" || name == "edit" || name == "insert") && !sandbox_allows(path)) {
        ToolOutput o = fail(path + ": --sandbox allows changes only in the working directory and temp directories");
        o.refused = true;
        return o;
    }
    if (name == "read") return run_read(path, arg_long(a, "offset", 0), arg_long(a, "limit", 0), cap);
    if (name == "search") {
        bool ic = a["ignore_case"].boolean();
        std::string pat = arg_str(a, {"pattern", "query", "regex", "text", "search", "term", "q"});
        std::string glob = arg_str(a, {"glob", "include"});
        if (pat.empty() && glob.empty()) return fail("search needs 'pattern' (text to find) or 'glob' (file names), e.g. {\"pattern\":\"quote\"}");
        return run_search(pat, path, glob, ic, cap);
    }
    if (name == "write") {
        bool has = false;
        std::string content = arg_str(a, {"content", "text"}, &has);
        if (!content.empty() && content.back() != '\n') content += '\n';  // text files end with a newline
        if (path.empty()) return fail("missing 'path'");
        if (!has) return fail("missing 'content'");
        std::string p = expand_home(path), err;
        bool existed = is_file(p);
        backup(p);
        if (!write_file(p, content, err)) return fail(err);
        remember(p);
        ToolOutput o;
        o.text = fmt("%s %s (%s)", existed ? "Overwrote" : "Created", path.c_str(),
                     plural(count_lines(content), "line").c_str());
        o.summary = std::string(existed ? "overwrote · " : "created · ") + plural(count_lines(content), "line");
        return o;
    }
    if (name == "insert") {
        bool has = false;
        std::string text = arg_str(a, {"text", "content", "new_string"}, &has);
        if (!has) return fail("missing 'text'");
        if (!a["line"].is_num() && !a["line"].is_str()) return fail("missing 'line' (insert after this line number; 0 = start)");
        return run_insert(path, arg_long(a, "line", 0), text, cap);
    }
    if (name == "edit") {
        size_t bad;
        auto list = edit_list(a, bad);
        if (bad) return fail(fmt("edits[%zu] has no 'new_string'", bad - 1));
        if (!list.empty()) return run_edits(path, list, cap);
        bool has_new = false;
        std::string nw = arg_str(a, {"new_string", "new"}, &has_new);
        if (!has_new) return fail("missing 'new_string'");
        return run_edit(path, arg_str(a, {"old_string", "old"}), nw, cap);
    }
    return fail("unknown tool '" + name + "'; available: bash, read, search, write, edit, insert");
}
