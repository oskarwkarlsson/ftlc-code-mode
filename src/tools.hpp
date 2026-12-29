#pragma once

#include <sys/stat.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <ftl/sha256.h>

#include "config.hpp"
#include "fs_util.hpp"
#include "json.hpp"
#include "proc.hpp"

namespace cm {

struct StateDelta {
    std::vector<std::string> set_keys;
    std::vector<std::string> del_keys;
};

class SessionState {
public:
    void put(const std::string& key, const std::string& value) {
        std::lock_guard<std::mutex> lk(mu_);
        existed_.try_emplace(key, kv_.contains(key));
        kv_[key] = value;
    }

    std::optional<std::string> get(const std::string& key) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = kv_.find(key);
        if (it == kv_.end()) return std::nullopt;
        return it->second;
    }

    bool del(const std::string& key) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = kv_.find(key);
        if (it == kv_.end()) return false;
        existed_.try_emplace(key, true);
        kv_.erase(it);
        return true;
    }

    std::vector<std::string> keys() const {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<std::string> out;
        out.reserve(kv_.size());
        for (const auto& [k, _] : kv_) out.push_back(k);
        return out;
    }

    std::vector<std::pair<std::string, size_t>> summary() const {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<std::pair<std::string, size_t>> out;
        out.reserve(kv_.size());
        for (const auto& [k, v] : kv_) out.emplace_back(k, v.size());
        return out;
    }

    StateDelta take_delta() {
        std::lock_guard<std::mutex> lk(mu_);
        StateDelta d;
        for (const auto& [key, was_present] : existed_) {
            if (kv_.contains(key)) d.set_keys.push_back(key);
            else if (was_present) d.del_keys.push_back(key);
        }
        existed_.clear();
        return d;
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        kv_.clear();
        existed_.clear();
        defs_.clear();
    }

    void set_defs(const std::string& code) {
        std::lock_guard<std::mutex> lk(mu_);
        defs_ = code;
    }

    void append_defs(const std::string& code) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!defs_.empty() && defs_.back() != '\n') defs_.push_back('\n');
        defs_ += code;
        if (!defs_.empty() && defs_.back() != '\n') defs_.push_back('\n');
    }

    std::string defs() const {
        std::lock_guard<std::mutex> lk(mu_);
        return defs_;
    }

    size_t kv_count() const {
        std::lock_guard<std::mutex> lk(mu_);
        return kv_.size();
    }

private:
    mutable std::mutex mu_;
    std::map<std::string, std::string> kv_;
    // Presence before the first mutation in the current evaluation.
    std::map<std::string, bool> existed_;
    std::string defs_;
};

class ToolHost {
public:
    explicit ToolHost(const Config& cfg)
        : cfg_(cfg), artifact_dir_(cfg.runtime_dir + "/artifacts") {
        fs::mkdir_p(artifact_dir_);
    }

    const std::string& artifact_dir() const { return artifact_dir_; }
    const Config& config() const { return cfg_; }
    // The engine accesses this only before starting or after joining the RPC threads.
    fs::ArtifactBatch& artifacts() { return artifacts_; }

    json::Value call(std::string_view name,
                     const json::Value& args,
                     SessionState* state,
                     std::atomic<bool>* cancel = nullptr) const {
        if (name == "read") return tool_read(args);
        if (name == "write") return tool_write(args);
        if (name == "edit") return tool_edit(args);
        if (name == "patch_lines") return tool_patch_lines(args);
        if (name == "glob") return tool_glob(args, cancel);
        if (name == "grep") return tool_grep(args, cancel);
        if (name == "sh") return tool_sh(args, cancel);
        if (name == "list_tools") return tool_catalog();
        if (name == "artifact_write") return tool_artifact_write(args);
        if (name == "state_get") return tool_state_get(args, state);
        if (name == "state_put") return tool_state_put(args, state);
        if (name == "state_del") return tool_state_del(args, state);
        if (name == "state_keys") return tool_state_keys(state);
        return err_obj("unknown tool: " + std::string(name));
    }

    json::Value tool_catalog() const {
        json::Value arr = json::Value::array();
        auto add = [&](const char* name, const char* sig, const char* desc) {
            json::Value o = json::Value::object();
            o.set("name", name);
            o.set("signature", sig);
            o.set("description", desc);
            arr.push(std::move(o));
        };
        add("read", "cm::read(path, start_line=0, end_line=0, hashed=-1)",
            "Read a workspace file or spilled artifact (1-indexed inclusive range).");
        add("write", "cm::write(path, content)", "Atomically create or overwrite a workspace file.");
        add("edit", "cm::edit(path, old_str, new_str, replace_all=false)",
            "Exact replacement; fails if missing or ambiguous unless replace_all=true.");
        if (cfg_.hashline != HashlineMode::Off) {
            add("patch_lines", "cm::patch_lines(path, ops)",
                "Atomic bottom-up hash-verified line edits using line:hh anchors.");
        }
        add("glob", "cm::glob(pattern, limit=200, info=nullptr)",
            "List matching files. Pass cm::SearchInfo* to inspect truncated() instead of stderr warnings.");
        add("grep_json", "cm::grep_json(pattern, path=\"\", glob=\"\", limit=100, hashed=-1, info=nullptr)",
            "Regex search returning a JSON array. Pass cm::SearchInfo* to inspect truncated().");
        if (cfg_.allow_shell) {
            add("sh", "cm::sh(cmd, cwd=\"\", timeout_ms=0)",
                "Run shell command in workspace with scrubbed env; returns {code, ok, timed_out, elapsed_ms, stdout_str, stderr_str}.");
        }
        add("state_get", "cm::state_get(key)", "Read a cross-cell string value from host session state.");
        add("state_put", "cm::state_put(key, value)", "Store a cross-cell string value in host session state.");
        add("state_del", "cm::state_del(key)", "Delete a key from host session state.");
        add("state_keys", "cm::state_keys()", "List keys in host session state.");
        add("artifact_write", "cm::artifact_write(tag, content, ext=\"log\")",
            "Save large data/viz to an artifact file with sanitized extension and return its path.");
        add("parallel", "cm::parallel(fn1, fn2, ...)", "Run callables concurrently on std::thread inside the cell.");
        return ok_obj(std::move(arr));
    }

private:
    Config cfg_;
    std::string artifact_dir_;
    mutable std::mutex artifact_mutex_;
    mutable fs::ArtifactBatch artifacts_;

    static json::Value ok_obj(json::Value data) {
        json::Value r = json::Value::object();
        r.set("ok", true);
        r.set("data", std::move(data));
        return r;
    }

    static json::Value err_obj(std::string msg) {
        json::Value r = json::Value::object();
        r.set("ok", false);
        r.set("error", std::move(msg));
        return r;
    }

    bool resolve_hashed_flag(const json::Value& args, bool& hashed, std::string& err) const {
        const json::Value* hv = args.get("hashed");
        if (hv && !hv->is_null()) {
            if (!hv->is_bool()) {
                err = "'hashed' must be a boolean";
                return false;
            }
            if (hv->b && cfg_.hashline == HashlineMode::Off) {
                err = "hashline mode is disabled (--hashline off)";
                return false;
            }
            hashed = hv->b;
            return true;
        }
        hashed = (cfg_.hashline == HashlineMode::Default);
        return true;
    }

    json::Value tool_read(const json::Value& args) const {
        std::string_view path = args.str_or("path");
        if (path.empty()) return err_obj("missing 'path'");
        bool hashed = false;
        std::string err;
        if (!resolve_hashed_flag(args, hashed, err)) return err_obj(err);

        std::string abs;
        if (!fs::resolve_existing_confined(cfg_.workspace, artifact_dir_, path, true, abs, err)) {
            return err_obj(err);
        }
        std::string content;
        if (!fs::read_file(abs, content, err)) return err_obj(err);

        int64_t start = args.int_or("start_line", 0);
        int64_t end = args.int_or("end_line", 0);
        if (start <= 0 && end <= 0 && !hashed) {
            return ok_obj(json::Value(std::move(content)));
        }

        auto lines = fs::split_lines_keep(content);
        int64_t lo = (start > 0) ? start : 1;
        int64_t hi = (end > 0) ? std::min<int64_t>(end, static_cast<int64_t>(lines.size()))
                               : static_cast<int64_t>(lines.size());
        if (lo > static_cast<int64_t>(lines.size()) || hi < lo) {
            return ok_obj(json::Value(std::string("")));
        }

        std::string out;
        out.reserve(content.size() / 2 + 64);
        for (int64_t ln = lo; ln <= hi; ++ln) {
            std::string_view raw = lines[static_cast<size_t>(ln - 1)];
            if (hashed) {
                std::string_view body = fs::strip_eol(raw);
                out += std::to_string(ln);
                out.push_back(':');
                out += fs::line_hash(body);
                out.push_back('|');
                out.append(body);
                out.push_back('\n');
            } else {
                out.append(raw);
            }
        }
        return ok_obj(json::Value(std::move(out)));
    }

    json::Value tool_write(const json::Value& args) const {
        std::string_view path = args.str_or("path");
        const json::Value* cv = args.get("content");
        if (path.empty() || !cv || !cv->is_string()) return err_obj("missing 'path' or string 'content'");
        std::string abs, err;
        if (!fs::resolve_writable_confined(cfg_.workspace, path, abs, err)) return err_obj(err);
        if (!fs::write_atomic(abs, cv->s, err, 0644, true)) return err_obj(err);
        json::Value d = json::Value::object();
        d.set("path", fs::rel_path(cfg_.workspace, abs));
        d.set("bytes", static_cast<int64_t>(cv->s.size()));
        return ok_obj(std::move(d));
    }

    json::Value tool_edit(const json::Value& args) const {
        std::string_view path = args.str_or("path");
        const json::Value* ov = args.get("old");
        const json::Value* nv = args.get("new");
        bool replace_all = args.bool_or("replace_all", false);
        if (path.empty() || !ov || !ov->is_string() || !nv || !nv->is_string()) {
            return err_obj("missing 'path', 'old', or 'new'");
        }
        if (ov->s.empty()) return err_obj("'old' must not be empty");
        std::string abs, err;
        if (!fs::resolve_existing_confined(cfg_.workspace, artifact_dir_, path, false, abs, err)) {
            return err_obj(err);
        }
        std::string content;
        if (!fs::read_file(abs, content, err)) return err_obj(err);

        size_t count = 0;
        size_t pos = 0;
        while ((pos = content.find(ov->s, pos)) != std::string::npos) {
            ++count;
            pos += ov->s.size();
        }
        if (count == 0) return err_obj("target text not found in " + std::string(path));
        if (count > 1 && !replace_all) {
            return err_obj("target text matched " + std::to_string(count) +
                           " times; pass replace_all=true or add context");
        }

        std::string out;
        out.reserve(content.size() + (nv->s.size() > ov->s.size() ? (nv->s.size() - ov->s.size()) * count : 0));
        pos = 0;
        size_t last = 0;
        while ((pos = content.find(ov->s, last)) != std::string::npos) {
            out.append(content, last, pos - last);
            out.append(nv->s);
            last = pos + ov->s.size();
            if (!replace_all) break;
        }
        out.append(content, last, content.size() - last);

        if (!fs::write_atomic(abs, out, err, 0644, true)) return err_obj(err);
        json::Value d = json::Value::object();
        d.set("path", fs::rel_path(cfg_.workspace, abs));
        d.set("replacements", static_cast<int64_t>(count));
        return ok_obj(std::move(d));
    }

    static bool parse_anchor(std::string_view anchor, int64_t& line_out, std::string& hash_out) {
        size_t colon = anchor.find(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 >= anchor.size()) return false;
        int64_t ln = 0;
        for (size_t i = 0; i < colon; ++i) {
            char c = anchor[i];
            if (c < '0' || c > '9') return false;
            int digit = c - '0';
            if (ln > (INT64_MAX - digit) / 10) return false;
            ln = ln * 10 + digit;
        }
        if (ln <= 0) return false;
        line_out = ln;
        hash_out = std::string(anchor.substr(colon + 1));
        return true;
    }

    static std::string stale_context(const std::vector<std::string_view>& lines, int64_t target_line) {
        int64_t lo = std::max<int64_t>(1, target_line - 3);
        int64_t hi = std::min<int64_t>(static_cast<int64_t>(lines.size()), target_line + 3);
        std::string ctx;
        for (int64_t ln = lo; ln <= hi; ++ln) {
            std::string_view body = fs::strip_eol(lines[static_cast<size_t>(ln - 1)]);
            ctx += std::to_string(ln) + ":" + fs::line_hash(body) + "|" + std::string(body) + "\n";
        }
        return ctx;
    }

    json::Value tool_patch_lines(const json::Value& args) const {
        if (cfg_.hashline == HashlineMode::Off) {
            return err_obj("patch_lines is disabled (--hashline off)");
        }
        std::string_view path = args.str_or("path");
        const json::Value* ops_v = args.get("ops");
        if (path.empty() || !ops_v || !ops_v->is_array()) {
            return err_obj("missing 'path' or array 'ops'");
        }
        std::string abs, err;
        if (!fs::resolve_existing_confined(cfg_.workspace, artifact_dir_, path, false, abs, err)) {
            return err_obj(err);
        }
        std::string content;
        if (!fs::read_file(abs, content, err)) return err_obj(err);
        bool had_trailing_nl = !content.empty() && content.back() == '\n';
        std::string eol = content.contains("\r\n") ? "\r\n" : "\n";
        auto raw_lines = fs::split_lines_keep(content);
        std::vector<std::string> lines;
        lines.reserve(raw_lines.size());
        for (auto sv : raw_lines) lines.emplace_back(fs::strip_eol(sv));

        struct ParsedOp {
            std::string kind;
            int64_t start = 0;
            int64_t end = 0;
            std::string text;
            size_t orig_idx = 0;
        };
        std::vector<ParsedOp> ops;
        ops.reserve(ops_v->arr.size());

        auto verify_anchor = [&](std::string_view a, int64_t& out_ln) -> bool {
            std::string h;
            if (!parse_anchor(a, out_ln, h)) {
                err = "invalid anchor '" + std::string(a) + "' (expected line:hh)";
                return false;
            }
            if (out_ln < 1 || out_ln > static_cast<int64_t>(lines.size())) {
                err = "anchor line out of range: " + std::string(a) + " (file has " + std::to_string(lines.size()) +
                      " lines)";
                return false;
            }
            std::string actual = fs::line_hash(lines[static_cast<size_t>(out_ln - 1)]);
            if (actual != h) {
                err = "stale anchor " + std::string(a) + " (actual " + std::to_string(out_ln) + ":" + actual +
                      "). Current context:\n" + stale_context(raw_lines, out_ln);
                return false;
            }
            return true;
        };

        for (const auto& opv : ops_v->arr) {
            if (!opv.is_object()) return err_obj("each op must be an object");
            ParsedOp p;
            p.kind = std::string(opv.str_or("op"));
            p.text = std::string(opv.str_or("content"));
            if (p.kind == "replace" || p.kind == "delete") {
                std::string_view st = opv.str_or("start");
                std::string_view en = opv.str_or("end");
                if (st.empty()) st = opv.str_or("anchor");
                if (!verify_anchor(st, p.start)) return err_obj(err);
                if (en.empty()) p.end = p.start;
                else if (!verify_anchor(en, p.end)) return err_obj(err);
                if (p.end < p.start) return err_obj("op end before start");
            } else if (p.kind == "insert_after" || p.kind == "insert_before") {
                std::string_view a = opv.str_or("anchor");
                if (a.empty()) a = opv.str_or("start");
                if (!verify_anchor(a, p.start)) return err_obj(err);
                p.end = p.start;
            } else {
                return err_obj("unknown patch_lines op: " + p.kind);
            }
            p.orig_idx = ops.size();
            ops.push_back(std::move(p));
        }

        // Pairwise overlap check across ALL ops (including insert_* vs delete/replace).
        auto is_edit = [](const ParsedOp& o) { return o.kind == "replace" || o.kind == "delete"; };
        for (size_t i = 0; i < ops.size(); ++i) {
            for (size_t j = i + 1; j < ops.size(); ++j) {
                const auto& a = ops[i];
                const auto& b = ops[j];
                if (is_edit(a) && is_edit(b)) {
                    if (!(a.end < b.start || b.end < a.start)) {
                        return err_obj("overlapping patch_lines edits");
                    }
                } else if (is_edit(a) || is_edit(b)) {
                    const auto& ed = is_edit(a) ? a : b;
                    const auto& ins = is_edit(a) ? b : a;
                    if (ins.start >= ed.start && ins.start <= ed.end) {
                        return err_obj("overlapping patch_lines insert and edit on same range");
                    }
                }
            }
        }

        // Apply bottom-up so earlier line indices remain valid.
        // For identical anchor lines: run insert_after before insert_before, and apply
        // multiple same-kind inserts in reverse caller order so repeated inserts at the
        // same index preserve caller order in the final file.
        std::stable_sort(ops.begin(), ops.end(), [](const ParsedOp& a, const ParsedOp& b) {
            if (a.start != b.start) return a.start > b.start;
            if (a.end != b.end) return a.end > b.end;
            bool a_after = (a.kind == "insert_after");
            bool b_after = (b.kind == "insert_after");
            if (a_after != b_after) return a_after;
            return a.orig_idx > b.orig_idx;
        });

        auto split_insert = [](const std::string& text) {
            std::vector<std::string> res;
            if (text.empty()) return res;
            size_t start = 0;
            while (start <= text.size()) {
                size_t nl = text.find('\n', start);
                if (nl == std::string::npos) {
                    res.push_back(text.substr(start));
                    break;
                }
                std::string line = text.substr(start, nl - start);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                res.push_back(std::move(line));
                if (nl + 1 == text.size()) break;
                start = nl + 1;
            }
            return res;
        };

        for (const auto& op : ops) {
            size_t sidx = static_cast<size_t>(op.start - 1);
            size_t eidx = static_cast<size_t>(op.end);
            if (op.kind == "delete") {
                if (eidx > lines.size() || sidx > eidx) return err_obj("patch_lines index out of bounds");
                lines.erase(lines.begin() + static_cast<ptrdiff_t>(sidx),
                            lines.begin() + static_cast<ptrdiff_t>(eidx));
            } else if (op.kind == "replace") {
                if (eidx > lines.size() || sidx > eidx) return err_obj("patch_lines index out of bounds");
                auto repl = split_insert(op.text);
                lines.erase(lines.begin() + static_cast<ptrdiff_t>(sidx),
                            lines.begin() + static_cast<ptrdiff_t>(eidx));
                lines.insert(lines.begin() + static_cast<ptrdiff_t>(sidx), repl.begin(), repl.end());
            } else if (op.kind == "insert_after") {
                if (sidx + 1 > lines.size()) return err_obj("patch_lines index out of bounds");
                auto ins = split_insert(op.text);
                lines.insert(lines.begin() + static_cast<ptrdiff_t>(sidx + 1), ins.begin(), ins.end());
            } else if (op.kind == "insert_before") {
                if (sidx > lines.size()) return err_obj("patch_lines index out of bounds");
                auto ins = split_insert(op.text);
                lines.insert(lines.begin() + static_cast<ptrdiff_t>(sidx), ins.begin(), ins.end());
            }
        }

        std::string rebuilt;
        rebuilt.reserve(content.size() + 64);
        for (size_t i = 0; i < lines.size(); ++i) {
            rebuilt += lines[i];
            if (i + 1 < lines.size() || had_trailing_nl) rebuilt += eol;
        }
        if (!fs::write_atomic(abs, rebuilt, err, 0644, true)) return err_obj(err);
        json::Value d = json::Value::object();
        d.set("path", fs::rel_path(cfg_.workspace, abs));
        d.set("ops_applied", static_cast<int64_t>(ops.size()));
        d.set("line_count", static_cast<int64_t>(lines.size()));
        return ok_obj(std::move(d));
    }

    json::Value search_result(json::Value items, const fs::WalkStatus& walk, bool more) const {
        json::Value result = ok_obj(std::move(items));
        result.set("more_matches", more);
        result.set("walk_limited", walk.limited);
        result.set("skipped", walk.skipped);
        if (walk.skipped) result.set("first_skipped", fs::rel_path(cfg_.workspace, walk.first_skipped));
        return result;
    }

    json::Value tool_glob(const json::Value& args, std::atomic<bool>* cancel = nullptr) const {
        std::string_view pattern = args.str_or("pattern");
        int64_t limit = std::max<int64_t>(1, args.int_or("limit", 200));
        std::vector<std::string> files;
        fs::WalkStatus walk;
        fs::walk_files(cfg_.workspace, files, walk, cancel);
        if (cancel && cancel->load(std::memory_order_relaxed)) return err_obj("cancelled");
        json::Value out = json::Value::array();
        for (const auto& abs : files) {
            if (cancel && cancel->load(std::memory_order_relaxed)) return err_obj("cancelled");
            std::string rel = fs::rel_path(cfg_.workspace, abs);
            if (pattern.empty() || fs::match_glob(pattern, rel)) {
                if (static_cast<int64_t>(out.arr.size()) >= limit)
                    return search_result(std::move(out), walk, true);
                out.push(json::Value(std::move(rel)));
            }
        }
        return search_result(std::move(out), walk, false);
    }

    json::Value tool_grep(const json::Value& args, std::atomic<bool>* cancel = nullptr) const {
        std::string_view pat = args.str_or("pattern");
        if (pat.empty()) return err_obj("missing 'pattern'");
        bool hashed = false;
        std::string err;
        if (!resolve_hashed_flag(args, hashed, err)) return err_obj(err);

        std::string_view sub_path = args.str_or("path");
        std::string_view glob_pat = args.str_or("glob");
        int64_t limit = std::max<int64_t>(1, args.int_or("limit", 100));
        size_t max_line = static_cast<size_t>(std::max<int64_t>(40, args.int_or("max_line_chars", static_cast<int64_t>(cfg_.grep_max_line_chars))));

        std::regex re;
        try {
            re = std::regex(std::string(pat), std::regex::ECMAScript | std::regex::nosubs);
        } catch (const std::exception& e) {
            return err_obj(std::string("invalid regex: ") + e.what());
        }

        std::vector<std::string> files;
        fs::WalkStatus walk;
        if (!sub_path.empty()) {
            std::string abs;
            if (!fs::resolve_existing_confined(cfg_.workspace, artifact_dir_, sub_path, true, abs, err)) {
                return err_obj(err);
            }
            struct stat st {};
            if (stat(abs.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                files.push_back(std::move(abs));
            } else {
                fs::walk_files(abs, files, walk, cancel);
            }
        } else {
            fs::walk_files(cfg_.workspace, files, walk, cancel);
        }
        if (cancel && cancel->load(std::memory_order_relaxed)) return err_obj("cancelled");

        json::Value matches = json::Value::array();
        for (const auto& abs : files) {
            if (cancel && cancel->load(std::memory_order_relaxed)) return err_obj("cancelled");
            std::string rel = fs::rel_path(cfg_.workspace, abs);
            if (!glob_pat.empty() && !fs::match_glob(glob_pat, rel)) continue;
            struct stat st {};
            std::string content;
            if (stat(abs.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                walk.skip(abs);
                continue;
            }
            constexpr size_t max_input = 8 * 1024 * 1024;
            if (st.st_size > static_cast<int64_t>(max_input)) {
                if (!fs::read_file(abs, content, err, 8192, true) || !content.contains('\0'))
                    walk.skip(abs);
                continue;
            }
            if (!fs::read_file(abs, content, err, max_input)) {
                walk.skip(abs);
                continue;
            }
            if (content.contains('\0')) continue;  // skip binary files

            auto lines = fs::split_lines_keep(content);
            for (size_t i = 0; i < lines.size(); ++i) {
                if ((i & 255) == 0 && cancel && cancel->load(std::memory_order_relaxed)) {
                    return err_obj("cancelled");
                }
                std::string_view line = fs::strip_eol(lines[i]);
                bool matched = false;
                try {
                    matched = std::regex_search(line.data(), line.data() + line.size(), re);
                } catch (const std::exception& e) {
                    return err_obj(std::string("regex match error: ") + e.what());
                }
                if (matched) {
                    if (static_cast<int64_t>(matches.arr.size()) >= limit)
                        return search_result(std::move(matches), walk, true);
                    json::Value m = json::Value::object();
                    m.set("file", rel);
                    m.set("line", static_cast<int64_t>(i + 1));
                    if (hashed) {
                        m.set("anchor", std::to_string(i + 1) + ":" + fs::line_hash(line));
                    }
                    if (line.size() > max_line) {
                        size_t cut = max_line;
                        while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) --cut;
                        m.set("text", std::string(line.substr(0, cut)) + "...[truncated]");
                    } else {
                        m.set("text", std::string(line));
                    }
                    matches.push(std::move(m));
                }
            }
        }
        return search_result(std::move(matches), walk, false);
    }

    json::Value tool_sh(const json::Value& args, std::atomic<bool>* cancel = nullptr) const {
        if (!cfg_.allow_shell) return err_obj("shell tool is disabled (--no-shell)");
        std::string_view cmd = args.str_or("cmd");
        if (cmd.empty()) return err_obj("missing 'cmd'");
        std::string cwd = cfg_.workspace;
        std::string_view rel_cwd = args.str_or("cwd");
        if (!rel_cwd.empty()) {
            std::string err;
            if (!fs::resolve_existing_confined(cfg_.workspace, artifact_dir_, rel_cwd, false, cwd, err)) {
                return err_obj(err);
            }
        }
        int64_t tmo = args.int_or("timeout_ms", cfg_.timeout_ms);
        if (tmo <= 0) tmo = cfg_.timeout_ms;
        auto envp = filter_env(cfg_.allow_env);
        auto r = proc::run({"/bin/sh", "-c", std::string(cmd)}, cwd, envp, tmo, 4 * 1024 * 1024, cancel);
        if (r.dropped_out) r.out += "\n[stdout truncated: " + std::to_string(r.dropped_out) + " bytes discarded]";
        if (r.dropped_err) r.err += "\n[stderr truncated: " + std::to_string(r.dropped_err) + " bytes discarded]";

        json::Value d = json::Value::object();
        d.set("code", r.exit_code);
        d.set("ok", r.ok());
        d.set("timed_out", r.timed_out);
        d.set("elapsed_ms", r.elapsed_ms);
        d.set("stdout", fs::clean_terminal_output(r.out));
        d.set("stderr", fs::clean_terminal_output(r.err));
        return ok_obj(std::move(d));
    }

    json::Value tool_artifact_write(const json::Value& args) const {
        std::string_view tag = args.str_or("tag", "data");
        std::string_view ext = args.str_or("ext", "log");
        const json::Value* cv = args.get("content");
        if (!cv || !cv->is_string()) return err_obj("missing string 'content'");
        std::string safe_tag;
        for (char c : tag) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
                safe_tag.push_back(c);
            }
        }
        if (safe_tag.empty()) safe_tag = "data";
        if (safe_tag.size() > 64) safe_tag.resize(64);
        std::lock_guard<std::mutex> lock(artifact_mutex_);
        bool quota_exceeded = false;
        std::string path = fs::spill_artifact(artifact_dir_, artifacts_, safe_tag, cv->s,
                                              cfg_.max_artifacts, cfg_.max_artifact_total_bytes,
                                              ext, &quota_exceeded);
        if (quota_exceeded)
            return err_obj("artifact_write exceeds per-evaluation limit of " +
                           std::to_string(cfg_.max_artifacts) + " files or " +
                           std::to_string(cfg_.max_artifact_total_bytes) + " bytes");
        if (path.empty()) return err_obj("failed to write artifact in " + artifact_dir_);
        json::Value d = json::Value::object();
        d.set("path", path);
        d.set("bytes", static_cast<int64_t>(cv->s.size()));
        return ok_obj(std::move(d));
    }

    static json::Value tool_state_get(const json::Value& args, SessionState* state) {
        if (!state) return err_obj("session state unavailable");
        std::string key(args.str_or("key"));
        if (key.empty()) return err_obj("missing 'key'");
        auto v = state->get(key);
        if (!v) return ok_obj(json::Value(nullptr));
        return ok_obj(json::Value(std::move(*v)));
    }

    static json::Value tool_state_put(const json::Value& args, SessionState* state) {
        if (!state) return err_obj("session state unavailable");
        std::string key(args.str_or("key"));
        const json::Value* vv = args.get("value");
        if (key.empty() || !vv || !vv->is_string()) return err_obj("missing 'key' or string 'value'");
        state->put(key, vv->s);
        json::Value d = json::Value::object();
        d.set("key", key);
        d.set("bytes", static_cast<int64_t>(vv->s.size()));
        return ok_obj(std::move(d));
    }

    static json::Value tool_state_del(const json::Value& args, SessionState* state) {
        if (!state) return err_obj("session state unavailable");
        std::string key(args.str_or("key"));
        if (key.empty()) return err_obj("missing 'key'");
        return ok_obj(json::Value(state->del(key)));
    }

    static json::Value tool_state_keys(SessionState* state) {
        if (!state) return err_obj("session state unavailable");
        json::Value arr = json::Value::array();
        for (const auto& k : state->keys()) arr.push(json::Value(k));
        return ok_obj(std::move(arr));
    }
};

}  // namespace cm
