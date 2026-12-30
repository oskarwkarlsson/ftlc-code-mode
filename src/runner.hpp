#pragma once

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <ftl/sha256.h>

#include "config.hpp"
#include "fs_util.hpp"
#include "json.hpp"
#include "prelude.hpp"
#include "proc.hpp"
#include "tools.hpp"

namespace cm {

struct Diagnostic {
    std::string severity;
    std::string file;
    int64_t line = 0;
    int64_t col = 0;
    std::string message;
    std::string label;
    std::string fixit;
    bool fix_applies = false;
    std::string flag, help;
    std::vector<json::Value> notes, fixes;

    void read_details(const json::Value& v) {
        flag = std::string(v.str_or("flag"));
        help = std::string(v.str_or("help"));
        if (auto* a = v.get("notes"); a && a->is_array()) notes = a->arr;
        if (auto* a = v.get("fixits"); a && a->is_array()) fixes = a->arr;
        if (!fixes.empty()) {
            fixit = std::string(fixes.front().str_or("text"));
            if (auto inc = fixes.front().str_or("include"); !inc.empty())
                fixit = "#include <" + std::string(inc) + ">";
            fix_applies = fixes.front().bool_or("applies");
        }
    }

    std::string render() const {
        std::string out;
        if (line > 0) {
            out = file.empty() ? "line " : file + ":";
            out += std::to_string(line) + ":" + std::to_string(col) + ": ";
        }
        out += severity + ": " + message;
        if (!label.empty()) out += " (" + label + ")";
        if (!fixit.empty()) out += " [fix: " + fixit + "]";
        if (!flag.empty()) out += " [" + flag + "]";
        if (!help.empty()) out += "\n  help: " + help;
        for (size_t i = 1; i < fixes.size(); ++i) {
            auto inc = fixes[i].str_or("include");
            std::string text = inc.empty() ? std::string(fixes[i].str_or("text"))
                                           : "#include <" + std::string(inc) + ">";
            if (!text.empty()) out += "\n  fix: " + text;
        }
        for (const auto& note : notes) {
            out += "\n  note: ";
            if (note.int_or("line") > 0) {
                auto nf = note.str_or("file");
                out += nf.empty() ? "line " : std::string(nf) + ":";
                out += std::to_string(note.int_or("line")) + ":" + std::to_string(note.int_or("col")) + ": ";
            }
            out += note.str_or("message");
        }
        out.push_back('\n');
        json::repair_utf8(out);
        return out;
    }

    json::Value to_json() const {
        json::Value o = json::Value::object();
        o.set("severity", severity);
        if (!file.empty()) o.set("file", file);
        o.set("line", line);
        o.set("col", col);
        o.set("message", message);
        if (!label.empty()) o.set("label", label);
        if (!fixit.empty()) o.set("fixit", fixit);
        if (!flag.empty()) o.set("flag", flag);
        if (!help.empty()) o.set("help", help);
        if (!notes.empty()) o.set("notes", json::Value::array()).arr = notes;
        if (!fixes.empty()) o.set("fixits", json::Value::array()).arr = fixes;
        if (fix_applies) o.set("fix_applies", true);
        return o;
    }
};

struct EvalRequest {
    std::string code;
    std::string session = "default";
    std::string opt;         // "", "0", "1", "2", "3", "s"
    int64_t timeout_ms = 0;  // 0 = config default
    size_t max_output_bytes = 0;  // 0 = config default
    bool reset = false;
    bool check = false;
    bool diff_opt = false;
    bool cache = true;
    bool extra_check = false;  // -Wall and -Wperf
    bool ubsan = false;        // -fsanitize=undefined
    std::vector<std::string> args;
};

struct EvalResponse {
    bool ok = false;
    bool check = false;
    int64_t ubsan_errors = 0;
    bool cache_hit = false;
    bool compile_failed = false;
    bool timed_out = false;
    bool diff_opt_mismatch = false;
    int exit_code = -1;
    std::string session = "default";
    std::string opt = "3";
    int64_t compile_ms = 0;
    int64_t run_ms = 0;
    int64_t total_ms = 0;
    std::string stdout_text;
    std::string stderr_text;
    std::string error;
    std::vector<Diagnostic> diagnostics;
    std::vector<std::string> artifacts;
    std::vector<std::string> state_set;
    std::vector<std::string> state_del;
    size_t state_total = 0;
    size_t defs_bytes = 0;
    size_t text_limit = 0;
    size_t dropped_out = 0;
    size_t dropped_err = 0;

    json::Value to_json() const {
        json::Value o = json::Value::object();
        o.set("ok", ok);
        if (check) o.set("check", true);
        if (ubsan_errors) o.set("ubsan_errors", ubsan_errors);
        o.set("cache_hit", cache_hit);
        o.set("compile_failed", compile_failed);
        o.set("timed_out", timed_out);
        o.set("diff_opt_mismatch", diff_opt_mismatch);
        o.set("exit_code", exit_code);
        o.set("session", session);
        o.set("opt", opt);
        o.set("compile_ms", compile_ms);
        o.set("run_ms", run_ms);
        o.set("total_ms", total_ms);
        o.set("stdout", stdout_text);
        o.set("stderr", stderr_text);
        o.set("max_output_bytes", static_cast<int64_t>(text_limit));
        if (dropped_out) o.set("stdout_dropped_bytes", static_cast<int64_t>(dropped_out));
        if (dropped_err) o.set("stderr_dropped_bytes", static_cast<int64_t>(dropped_err));
        if (!error.empty()) o.set("error", error);
        if (!diagnostics.empty()) {
            json::Value ds = json::Value::array();
            for (const auto& d : diagnostics) ds.push(d.to_json());
            o.set("diagnostics", std::move(ds));
        }
        if (!artifacts.empty()) {
            json::Value as = json::Value::array();
            for (const auto& a : artifacts) as.push(a);
            o.set("artifacts", std::move(as));
        }
        if (!state_set.empty()) {
            json::Value ss = json::Value::array();
            for (const auto& k : state_set) ss.push(k);
            o.set("state_set", std::move(ss));
        }
        if (!state_del.empty()) {
            json::Value sd = json::Value::array();
            for (const auto& k : state_del) sd.push(k);
            o.set("state_del", std::move(sd));
        }
        o.set("state_total", static_cast<int64_t>(state_total));
        o.set("defs_bytes", static_cast<int64_t>(defs_bytes));
        return o;
    }

    static EvalResponse from_json(const json::Value& v) {
        EvalResponse r;
        r.ok = v.bool_or("ok");
        r.check = v.bool_or("check");
        r.ubsan_errors = v.int_or("ubsan_errors");
        r.cache_hit = v.bool_or("cache_hit");
        r.compile_failed = v.bool_or("compile_failed");
        r.timed_out = v.bool_or("timed_out");
        r.diff_opt_mismatch = v.bool_or("diff_opt_mismatch");
        r.exit_code = static_cast<int>(v.int_or("exit_code", -1));
        r.session = std::string(v.str_or("session", "default"));
        r.opt = std::string(v.str_or("opt", "3"));
        r.compile_ms = v.int_or("compile_ms");
        r.run_ms = v.int_or("run_ms");
        r.total_ms = v.int_or("total_ms");
        r.stdout_text = std::string(v.str_or("stdout"));
        r.stderr_text = std::string(v.str_or("stderr"));
        r.text_limit = static_cast<size_t>(v.int_or("max_output_bytes"));
        r.dropped_out = static_cast<size_t>(v.int_or("stdout_dropped_bytes"));
        r.dropped_err = static_cast<size_t>(v.int_or("stderr_dropped_bytes"));
        r.error = std::string(v.str_or("error"));
        if (const auto* ds = v.get("diagnostics"); ds && ds->is_array()) {
            for (const auto& item : ds->arr) {
                Diagnostic d;
                d.severity = std::string(item.str_or("severity"));
                d.file = std::string(item.str_or("file"));
                d.line = item.int_or("line");
                d.col = item.int_or("col");
                d.message = std::string(item.str_or("message"));
                d.label = std::string(item.str_or("label"));
                d.fixit = std::string(item.str_or("fixit"));
                d.fix_applies = item.bool_or("fix_applies");
                d.read_details(item);
                r.diagnostics.push_back(std::move(d));
            }
        }
        if (const auto* as = v.get("artifacts"); as && as->is_array()) {
            for (const auto& a : as->arr) {
                if (a.is_string()) r.artifacts.push_back(a.s);
            }
        }
        if (const auto* ss = v.get("state_set"); ss && ss->is_array()) {
            for (const auto& k : ss->arr) {
                if (k.is_string()) r.state_set.push_back(k.s);
            }
        }
        if (const auto* sd = v.get("state_del"); sd && sd->is_array()) {
            for (const auto& k : sd->arr) {
                if (k.is_string()) r.state_del.push_back(k.s);
            }
        }
        r.state_total = static_cast<size_t>(v.int_or("state_total"));
        r.defs_bytes = static_cast<size_t>(v.int_or("defs_bytes"));
        return r;
    }

    // Compact, token-efficient rendering for LLMs and terminals.
    std::string format_text() const {
        std::string out;
        if (!stdout_text.empty()) {
            out += stdout_text;
            if (out.back() != '\n') out.push_back('\n');
        }
        if (!stderr_text.empty()) {
            out += "[stderr]\n" + stderr_text;
            if (out.back() != '\n') out.push_back('\n');
        }
        for (const auto& d : diagnostics) out += d.render();
        if (!error.empty()) {
            out += "[error] " + error + "\n";
        }
        auto footer = format_footer();
        json::repair_utf8(out);
        if (text_limit && out.size() + footer.size() > text_limit) {
            size_t omitted = 0;
            out = fs::truncate_head_tail(out, text_limit - footer.size(), omitted);
        }
        return out + footer;
    }

    std::string format_footer() const {
        std::string out = "[";
        if (timed_out) out += "timeout";
        else if (compile_failed) out += "compile-err";
        else if (diff_opt_mismatch) out += "diff-opt-mismatch";
        else if (ubsan_errors) {
            out += "ubsan-error";
            if (exit_code != 0) out += " exit " + std::to_string(exit_code);
        }
        else if (ok) out += check ? "checked" : "ok";
        else out += "exit " + std::to_string(exit_code);
        out += " | -O" + opt + " ";
        if (cache_hit) out += "hit ";
        else out += "compile " + std::to_string(compile_ms) + "ms ";
        if (check) out += "not run";
        else out += "run " + std::to_string(run_ms) + "ms";
        if (ubsan_errors) out += " | ubsan " + std::to_string(ubsan_errors);
        if (dropped_out) out += " | stdout lost " + std::to_string(dropped_out) + "B";
        if (dropped_err) out += " | stderr lost " + std::to_string(dropped_err) + "B";
        if (!state_set.empty() || !state_del.empty()) {
            out += " | state";
            if (!state_set.empty()) {
                out += " +";
                for (size_t i = 0; i < state_set.size(); ++i) {
                    if (i) out.push_back(',');
                    out += state_set[i];
                }
            }
            if (!state_del.empty()) {
                out += " -";
                for (size_t i = 0; i < state_del.size(); ++i) {
                    if (i) out.push_back(',');
                    out += state_del[i];
                }
            }
        }
        out += "]\n";
        json::repair_utf8(out);
        if (text_limit && out.size() > text_limit / 2) {
            size_t omitted = 0;
            return fs::truncate_head_tail(out, text_limit / 2, omitted);
        }
        return out;
    }
};

// Lightweight poll-based Unix-socket loopback server for a single eval invocation.
class LoopbackServer {
public:
    LoopbackServer(const ToolHost& tools, SessionState* state, const std::string& sock_path)
        : tools_(tools), state_(state), sock_path_(sock_path) {}

    ~LoopbackServer() { stop(); }

    bool start(std::string& err) {
        if (pipe2(wake_pipe_, O_CLOEXEC | O_NONBLOCK) != 0) {
            err = std::string("pipe2 failed: ") + std::strerror(errno);
            return false;
        }
        unlink(sock_path_.c_str());
        listen_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (listen_fd_ < 0) {
            err = std::string("socket failed: ") + std::strerror(errno);
            close_wake();
            return false;
        }
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (sock_path_.size() >= sizeof(addr.sun_path)) {
            err = "loopback socket path too long: " + sock_path_;
            close(listen_fd_);
            listen_fd_ = -1;
            close_wake();
            return false;
        }
        std::strcpy(addr.sun_path, sock_path_.c_str());
        mode_t old_umask = umask(0077);
        int bind_rc = bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
        int bind_err = errno;
        umask(old_umask);
        if (bind_rc != 0) {
            err = std::string("bind loopback failed: ") + std::strerror(bind_err);
            close(listen_fd_);
            listen_fd_ = -1;
            close_wake();
            return false;
        }
        (void)chmod(sock_path_.c_str(), 0600);
        if (listen(listen_fd_, 16) != 0) {
            err = std::string("listen loopback failed: ") + std::strerror(errno);
            close(listen_fd_);
            listen_fd_ = -1;
            unlink(sock_path_.c_str());
            close_wake();
            return false;
        }
        running_.store(true);
        accept_thread_ = std::thread([this] { accept_loop(); });
        return true;
    }

    void stop() {
        bool expected = true;
        if (!running_.compare_exchange_strong(expected, false)) return;
        cancel_.store(true, std::memory_order_release);
        if (wake_pipe_[1] >= 0) {
            char b = 1;
            (void)!write(wake_pipe_[1], &b, 1);
        }
        if (accept_thread_.joinable()) accept_thread_.join();
        for (auto& ct : client_threads_) {
            if (ct.thread.joinable()) ct.thread.join();
        }
        client_threads_.clear();
        if (listen_fd_ >= 0) {
            close(listen_fd_);
            listen_fd_ = -1;
        }
        unlink(sock_path_.c_str());
        close_wake();
    }

private:
    struct ClientThread {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    const ToolHost& tools_;
    SessionState* state_;
    std::string sock_path_;
    int listen_fd_ = -1;
    int wake_pipe_[2] = {-1, -1};
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_{false};
    std::thread accept_thread_;
    std::vector<ClientThread> client_threads_;

    void reap_finished_clients() {
        for (size_t i = 0; i < client_threads_.size();) {
            if (client_threads_[i].done->load(std::memory_order_acquire)) {
                if (client_threads_[i].thread.joinable()) client_threads_[i].thread.join();
                client_threads_.erase(client_threads_.begin() + static_cast<ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }

    void close_wake() {
        if (wake_pipe_[0] >= 0) {
            close(wake_pipe_[0]);
            wake_pipe_[0] = -1;
        }
        if (wake_pipe_[1] >= 0) {
            close(wake_pipe_[1]);
            wake_pipe_[1] = -1;
        }
    }

    void accept_loop() {
        while (running_.load()) {
            struct pollfd pfds[2]{};
            pfds[0].fd = listen_fd_;
            pfds[0].events = POLLIN;
            pfds[1].fd = wake_pipe_[0];
            pfds[1].events = POLLIN;
            int r = poll(pfds, 2, -1);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pfds[1].revents & POLLIN) break;
            if (pfds[0].revents & POLLIN) {
                static constexpr size_t kMaxClientThreads = 64;
                for (;;) {
                    int cfd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
                    if (cfd < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        break;
                    }
                    reap_finished_clients();
                    if (client_threads_.size() >= kMaxClientThreads) {
                        close(cfd);
                        continue;
                    }
                    auto done = std::make_shared<std::atomic<bool>>(false);
                    try {
                        std::thread th([this, cfd, done] {
                            try {
                                handle_client(cfd);
                            } catch (...) {
                                close(cfd);
                            }
                            done->store(true, std::memory_order_release);
                        });
                        client_threads_.push_back({std::move(th), done});
                    } catch (...) {
                        close(cfd);
                    }
                }
            }
        }
    }

    bool send_all_cancellable(int cfd, std::string_view wire) const {
        size_t off = 0;
        while (off < wire.size()) {
            if (cancel_.load(std::memory_order_acquire)) return false;
            ssize_t n = send(cfd, wire.data() + off, wire.size() - off, MSG_NOSIGNAL);
            if (n > 0) {
                off += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfds[2]{};
                pfds[0].fd = cfd;
                pfds[0].events = POLLOUT;
                pfds[1].fd = wake_pipe_[0];
                pfds[1].events = POLLIN;
                int r = poll(pfds, 2, 100);
                if (r < 0 && errno == EINTR) continue;
                if (r > 0 && (pfds[1].revents & POLLIN)) return false;
                continue;
            }
            return false;
        }
        return true;
    }

    void handle_client(int cfd) {
        static constexpr size_t kMaxRpcLineBytes = 68 * 1024 * 1024;
        std::string buf;
        size_t scan_from = 0;
        char chunk[8192];
        for (;;) {
            if (cancel_.load(std::memory_order_acquire)) break;
            size_t nl = buf.find('\n', scan_from);
            if (nl != std::string::npos) {
                std::string line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                scan_from = 0;
                json::Value req;
                std::string err;
                json::Value resp;
                try {
                    if (!json::parse(line, req, err) || !req.is_object()) {
                        resp = json::Value::object();
                        resp.set("ok", false);
                        resp.set("error", "invalid RPC JSON: " + err);
                    } else {
                        std::string_view tool = req.str_or("tool");
                        const json::Value* args = req.get("args");
                        json::Value empty = json::Value::object();
                        resp = tools_.call(tool, (args && args->is_object()) ? *args : empty, state_, &cancel_);
                    }
                } catch (const std::exception& e) {
                    resp = json::Value::object();
                    resp.set("ok", false);
                    resp.set("error", std::string("host tool exception: ") + e.what());
                }
                std::string wire = json::dump(resp);
                wire.push_back('\n');
                if (!send_all_cancellable(cfd, wire)) {
                    close(cfd);
                    return;
                }
                continue;
            }
            scan_from = buf.size();
            struct pollfd pfds[2]{};
            pfds[0].fd = cfd;
            pfds[0].events = POLLIN;
            pfds[1].fd = wake_pipe_[0];
            pfds[1].events = POLLIN;
            int r = poll(pfds, 2, -1);
            if (r <= 0) {
                if (r < 0 && errno == EINTR) continue;
                break;
            }
            if (pfds[1].revents & POLLIN) break;
            if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n = recv(cfd, chunk, sizeof(chunk), 0);
                if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                if (n <= 0) break;
                if (buf.size() + static_cast<size_t>(n) > kMaxRpcLineBytes) {
                    json::Value resp = json::Value::object();
                    resp.set("ok", false);
                    resp.set("error", "RPC request exceeds max size (" + std::to_string(kMaxRpcLineBytes) + " bytes)");
                    std::string wire = json::dump(resp);
                    wire.push_back('\n');
                    (void)send_all_cancellable(cfd, wire);
                    break;
                }
                buf.append(chunk, static_cast<size_t>(n));
            }
        }
        close(cfd);
    }
};

class EvalEngine {
public:
    explicit EvalEngine(Config cfg) : cfg_(std::move(cfg)), tools_(cfg_) {
        fs::mkdir_p_private(cfg_.runtime_dir);
        fs::mkdir_p_private(cfg_.cache_dir);
        prelude_hash_ = ftl::sha256_hex(kPreludeHeader);
        // Quoted includes search the source directory first. Isolate both
        // files so an older daemon can keep using its own prelude.
        source_dir_ = cfg_.runtime_dir + "/src-" + prelude_hash_.substr(0, 24);
        fs::mkdir_p(source_dir_);
        std::string prelude_path = source_dir_ + "/cm_prelude.hpp";
        std::string existing, err;
        if (!fs::read_file(prelude_path, existing, err) || existing != kPreludeHeader) {
            fs::write_atomic(prelude_path, kPreludeHeader, err);
        }
        refresh_compiler();
    }

    const Config& config() const { return cfg_; }
    const std::string& ftlc_version() const { return ftlc_version_; }

    json::Value status() {
        refresh_compiler();
        std::lock_guard<std::mutex> lk(sessions_mu_);
        json::Value o = json::Value::object();
        o.set("ftlc", cfg_.ftlc_bin);
        o.set("ftlc_version", ftlc_version_);
        o.set("workspace", cfg_.workspace);
        o.set("cache_dir", cfg_.cache_dir);
        o.set("hashline", hashline_name(cfg_.hashline));
        o.set("default_opt", cfg_.default_opt);
        o.set("allow_shell", cfg_.allow_shell);
        o.set("max_output_bytes", static_cast<int64_t>(cfg_.max_output_bytes));
        json::Value sess = json::Value::object();
        for (const auto& [name, st] : sessions_) {
            json::Value so = json::Value::object();
            so.set("state_keys", static_cast<int64_t>(st.kv_count()));
            so.set("defs_bytes", static_cast<int64_t>(st.defs().size()));
            json::Value keys = json::Value::array();
            for (const auto& [k, sz] : st.summary()) {
                keys.push(k + "(" + std::to_string(sz) + "B)");
            }
            so.set("keys", std::move(keys));
            sess.set(name, std::move(so));
        }
        o.set("sessions", std::move(sess));
        return o;
    }

    void reset_session(const std::string& name) {
        std::lock_guard<std::mutex> lk(sessions_mu_);
        sessions_.erase(name);
    }

    size_t set_session_defs(const std::string& name, const std::string& code, bool append) {
        SessionState& st = get_session(name);
        if (append) st.append_defs(code);
        else st.set_defs(code);
        return st.defs().size();
    }

    json::Value state_op(const std::string& session,
                         const std::string& op,
                         const std::string& key,
                         const std::string& value) {
        SessionState& st = get_session(session);
        json::Value args = json::Value::object();
        if (!key.empty()) args.set("key", key);
        if (op == "put") args.set("value", value);
        std::string tool_name = "state_" + op;
        return tools_.call(tool_name, args, &st);
    }

    EvalResponse eval(const EvalRequest& req, std::atomic<bool>* cancel = nullptr) {
        auto total_t0 = std::chrono::steady_clock::now();
        EvalResponse resp;
        tools_.artifacts() = {};
        resp.text_limit = req.max_output_bytes >= 256 ? req.max_output_bytes : cfg_.max_output_bytes;
        resp.session = req.session.empty() ? "default" : req.session;
        resp.opt = normalize_opt(req.opt.empty() ? cfg_.default_opt : req.opt);
        constexpr int64_t kMaxTimeoutMs = 86'400'000;
        int64_t raw_timeout = req.timeout_ms > 0 ? req.timeout_ms : cfg_.timeout_ms;
        int64_t timeout_ms = std::clamp<int64_t>(raw_timeout > 0 ? raw_timeout : 30000, 1, kMaxTimeoutMs);

        resp.check = req.check;
        if (req.check && (req.reset || req.diff_opt)) {
            resp.error = "check cannot be combined with reset or diff_opt";
            finalize_total(resp, total_t0);
            return resp;
        }
        if (req.ubsan && req.diff_opt) {
            resp.error = "run ubsan separately from diff_opt to capture sanitizer reports";
            finalize_total(resp, total_t0);
            return resp;
        }
        refresh_compiler();
        SessionState& state = get_session(resp.session);
        if (req.reset) state.clear();
        (void)state.take_delta();  // clear stale deltas before this run

        std::string defs = state.defs();
        resp.defs_bytes = defs.size();

        int user_line_offset = 0;
        int defs_lines = count_newlines(defs) + (!defs.empty() && defs.back() != '\n' ? 1 : 0);
        int top_lines = 0;
        int preamble_lines = 1;  // #include "cm_prelude.hpp"\n
        std::string src = wrap_cell(req.code, defs, user_line_offset, top_lines);

        std::string key_input = compiler_id_ + "\n" + ftlc_version_ + "\n" + resp.opt + "\n" +
                                (req.extra_check ? "W" : "") + (req.ubsan ? "U" : "") + "\n" +
                                (req.ubsan ? source_dir_ + "\n" : std::string{}) +
                                prelude_hash_ + "\n" + src;
        std::string key = ftl::sha256_hex(key_input).substr(0, 24);
        uint64_t src_id = ++sock_seq_;
        std::string src_path = source_dir_ + "/cell-" + key + "-" + std::to_string(getpid()) + "-" +
                               std::to_string(src_id) + ".cpp";
        SourceMap mapping{src_path, preamble_lines, defs_lines, top_lines, user_line_offset};
        std::string bin_path = cfg_.cache_dir + "/cell-" + key;
        std::string deps_path = cfg_.cache_dir + "/cell-" + key + ".deps";

        // Cells without preprocessor markers use the fast direct cache path (cell-<key>) unless
        // they contain uncertain constructs (e.g. inline asm/.incbin or time macros).
        // Cells with preprocessor markers use two-level dependency-aware caching (cell-<key>.deps
        // -> content-addressed cell-<final_key>) via FTLC -MD -MF, retaining conservative bypass
        // whenever dependency discovery is uncertain (__has_include, __has_embed, asm/.incbin,
        // token pasting, include_next, macro-computed includes, or shadowable quoted includes).
        auto has_pp_marker = [](std::string_view s) {
            return s.contains('#') || s.contains("%:") || s.contains("%\\") || s.contains("??=");
        };
        bool use_cache = !compiler_id_.empty() && req.cache && cfg_.cache_enabled && !req.diff_opt && !req.extra_check;
        bool needs_dep_cache = has_pp_marker(req.code) || has_pp_marker(defs);
        DepSafetyResult src_safety;
        if (use_cache) {
            src_safety = analyze_dep_safety(src);
            if (!src_safety.safe) use_cache = false;
        }
        std::string env_err;

        // Handle --diff-opt (compile & compare -O0 vs -O<opt> via FTLC).
        if (req.diff_opt) {
            if (!fs::write_atomic(src_path, src, env_err)) {
                resp.error = env_err;
                finalize_total(resp, total_t0);
                return resp;
            }
            uint64_t id = ++sock_seq_;
            std::string sock_path = cfg_.runtime_dir + "/lb-" + std::to_string(getpid()) + "-" + std::to_string(id) + ".sock";
            LoopbackServer lb(tools_, &state, sock_path);
            if (!lb.start(env_err)) {
                unlink(src_path.c_str());
                resp.error = env_err;
                finalize_total(resp, total_t0);
                return resp;
            }
            auto envp = filter_env(cfg_.allow_env, {
                {"CM_SOCK", sock_path},
                {"CM_WORKSPACE", cfg_.workspace},
                {"CM_ARTIFACT_DIR", tools_.artifact_dir()},
                {"FTLC_DIFF_TIMEOUT", std::to_string(std::max<int64_t>(1, timeout_ms / 1000))},
            });
            std::vector<std::string> argv = {
                cfg_.ftlc_bin, "--diff-opt", "--diagnostics-format=json",
                "-O" + resp.opt, "-I", source_dir_,
            };
            if (req.extra_check) {
                argv.push_back("-Wall");
                argv.push_back("-Wperf");
            }
            argv.push_back(src_path);
            if (!req.args.empty()) {
                argv.push_back("--");
                for (const auto& a : req.args) argv.push_back(a);
            }
            auto dr = proc::run(argv, cfg_.workspace, envp, timeout_ms * 2 + 5000, cfg_.max_artifact_total_bytes, cancel);
            resp.dropped_out = dr.dropped_out;
            resp.dropped_err = dr.dropped_err;
            lb.stop();
            unlink(src_path.c_str());
            resp.run_ms = dr.elapsed_ms;
            resp.exit_code = dr.exit_code;
            resp.timed_out = dr.timed_out;
            parse_diagnostics(dr.err, mapping, resp);
            resp.stdout_text = fs::clean_terminal_output(dr.out);
            if (dr.timed_out) {
                resp.error = "diff-opt timed out after " + std::to_string(timeout_ms * 2 + 5000) + "ms";
            } else if (dr.exit_code != 0) {
                bool has_err_diag = false;
                for (const auto& d : resp.diagnostics) {
                    if (d.severity == "error" || d.severity == "fatal") {
                        has_err_diag = true;
                        break;
                    }
                }
                bool has_diff_marker = dr.err.contains("differs at line") || dr.err.contains("exit status differs");
                resp.diff_opt_mismatch = !has_err_diag && has_diff_marker;
                if (!resp.diff_opt_mismatch && has_err_diag) resp.compile_failed = true;
            }
            resp.ok = dr.ok();
            apply_state_and_budget(resp, state);
            finalize_total(resp, total_t0);
            return resp;
        }

        bool have_bin = false;
        std::vector<std::string> ubsan_files;
        bool have_ubsan_deps = true;
        std::string prelude_path = source_dir_ + "/cm_prelude.hpp";
        if (use_cache) {
            if (!needs_dep_cache) {
                if (access(bin_path.c_str(), X_OK) == 0) {
                    resp.cache_hit = true;
                    have_bin = true;
                    (void)utimensat(AT_FDCWD, bin_path.c_str(), nullptr, 0);
                }
            } else {
                std::string resolved_bin;
                std::vector<std::string> cached_deps;
                if (load_dep_cache(deps_path, cfg_.cache_dir, resolved_bin, cached_deps)) {
                    bin_path = std::move(resolved_bin);
                    resp.cache_hit = true;
                    have_bin = true;
                    if (req.ubsan && !req.check) {
                        ubsan_files = std::move(cached_deps);
                        sort_and_dedup_paths(ubsan_files);
                        collect_line_directive_files(src, ubsan_files);
                        collect_header_line_directives(ubsan_files, src_path, prelude_path);
                    }
                }
            }
        }

        if (!have_bin) {
            auto comp_t0 = std::chrono::steady_clock::now();
            if (!fs::write_atomic(src_path, src, env_err)) {
                resp.error = env_err;
                finalize_total(resp, total_t0);
                return resp;
            }
            std::string tmp_bin = cfg_.cache_dir + "/.cell-" + key + ".tmp." + std::to_string(getpid()) + "." + std::to_string(++sock_seq_);
            std::string dep_path;
            std::vector<std::string> argv = {
                cfg_.ftlc_bin,
                "-O" + resp.opt,
                "--diagnostics-format=json",
                "-I", source_dir_,
            };
            if (req.extra_check) {
                argv.push_back("-Wall");
                argv.push_back("-Wperf");
            }
            if (req.ubsan) argv.push_back("-fsanitize=undefined");
            bool want_depfile = (use_cache && needs_dep_cache) || (req.ubsan && !req.check);
            if (want_depfile) {
                dep_path = src_path + ".d";
                argv.push_back("-MD");
                argv.push_back("-MF");
                argv.push_back(dep_path);
            }
            argv.push_back("-o");
            argv.push_back(tmp_bin);
            argv.push_back(src_path);

            auto envp = filter_env(cfg_.allow_env);
            std::map<std::string, VerifiedFile> pre_snaps;
            if (use_cache && needs_dep_cache) {
                snapshot_direct_targets(src_safety, source_dir_, prelude_path, pre_snaps);
            }
            struct timespec compile_t0 {};
            bool have_compile_t0 = (clock_gettime(CLOCK_REALTIME, &compile_t0) == 0);
            auto cr = proc::run(argv, cfg_.workspace, envp, std::max<int64_t>(timeout_ms, 60000), 4 * 1024 * 1024, cancel);
            resp.dropped_err = cr.dropped_err;
            unlink(src_path.c_str());
            std::vector<std::string> raw_dep_files;
            bool depfile_ok = false;
            if (!dep_path.empty()) {
                if (cr.ok()) {
                    depfile_ok = read_depfile(dep_path, raw_dep_files);
                    if (req.ubsan && !req.check) {
                        have_ubsan_deps = depfile_ok;
                        ubsan_files = raw_dep_files;
                        collect_line_directive_files(src, ubsan_files);
                        collect_header_line_directives(ubsan_files, src_path, prelude_path);
                    }
                }
                unlink(dep_path.c_str());
            }
            resp.compile_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - comp_t0)
                                  .count();
            parse_diagnostics(cr.err, mapping, resp);
            if (!cr.ok()) {
                unlink(tmp_bin.c_str());
                resp.compile_failed = true;
                resp.exit_code = cr.exit_code;
                resp.timed_out = cr.timed_out;
                if (resp.diagnostics.empty() && !cr.err.empty()) {
                    resp.stderr_text = fs::clean_terminal_output(cr.err);
                }
                apply_state_and_budget(resp, state);
                finalize_total(resp, total_t0);
                return resp;
            }
            if (use_cache && compiler_identity() != compiler_id_) use_cache = false;
            // Do not cache builds that emitted compiler diagnostics or compiler stderr,
            // so repeat check/eval calls always preserve warnings and compiler messages.
            if (use_cache && (!resp.diagnostics.empty() || !resp.stderr_text.empty() || cr.dropped_err > 0)) {
                use_cache = false;
            }
            if (use_cache && !needs_dep_cache) {
                if (rename(tmp_bin.c_str(), bin_path.c_str()) != 0) {
                    use_cache = false;
                    bin_path = tmp_bin;
                } else {
                    (void)utimensat(AT_FDCWD, bin_path.c_str(), nullptr, 0);
                    fs::ArtifactBatch keep;
                    keep.paths.push_back(bin_path);
                    fs::evict_artifacts(cfg_.cache_dir, cfg_.max_cache_files, cfg_.max_cache_bytes, &keep);
                }
            } else if (use_cache && needs_dep_cache) {
                std::string manifest_body;
                if (depfile_ok && have_compile_t0 &&
                    build_verified_dep_manifest(raw_dep_files, src_path, prelude_path, source_dir_,
                                                src_safety, pre_snaps, compile_t0, manifest_body)) {
                    std::string final_key = ftl::sha256_hex(key + "\n" + manifest_body).substr(0, 24);
                    std::string final_bin = cfg_.cache_dir + "/cell-" + final_key;
                    std::string manifest = "v2 " + final_key + "\n" + manifest_body;
                    if (rename(tmp_bin.c_str(), final_bin.c_str()) == 0) {
                        bin_path = final_bin;
                        std::string werr;
                        (void)fs::write_atomic(deps_path, manifest, werr, 0600);
                        (void)utimensat(AT_FDCWD, final_bin.c_str(), nullptr, 0);
                        fs::ArtifactBatch keep;
                        keep.paths.push_back(final_bin);
                        keep.paths.push_back(deps_path);
                        fs::evict_artifacts(cfg_.cache_dir, cfg_.max_cache_files, cfg_.max_cache_bytes, &keep);
                    } else {
                        use_cache = false;
                        bin_path = tmp_bin;
                    }
                } else {
                    use_cache = false;
                    bin_path = tmp_bin;
                }
            } else {
                bin_path = tmp_bin;
            }
        }

        if (req.check) {
            if (!use_cache) unlink(bin_path.c_str());
            resp.ok = true;
            resp.exit_code = 0;
            apply_state_and_budget(resp, state);
            finalize_total(resp, total_t0);
            return resp;
        }

        // Start loopback server and execute the compiled binary directly.
        uint64_t id = ++sock_seq_;
        std::string sock_path = cfg_.runtime_dir + "/lb-" + std::to_string(getpid()) + "-" + std::to_string(id) + ".sock";
        LoopbackServer lb(tools_, &state, sock_path);
        if (!lb.start(env_err)) {
            if (!use_cache) unlink(bin_path.c_str());
            resp.error = env_err;
            finalize_total(resp, total_t0);
            return resp;
        }

        auto envp = filter_env(cfg_.allow_env, {
            {"CM_SOCK", sock_path},
            {"CM_WORKSPACE", cfg_.workspace},
            {"CM_ARTIFACT_DIR", tools_.artifact_dir()},
        });
        std::vector<std::string> run_argv;
        run_argv.push_back(bin_path);
        for (const auto& a : req.args) run_argv.push_back(a);

        UbsanMatcher ubsan_matcher(mapping, source_dir_, key, ubsan_files, have_ubsan_deps);
        UbsanTracker ubsan_tracker(ubsan_matcher, cfg_.max_artifact_total_bytes);
        proc::StreamObserver err_obs{};
        if (req.ubsan) {
            err_obs = {&ubsan_tracker, &UbsanTracker::on_chunk_trampoline};
        }

        auto rr = proc::run(run_argv, cfg_.workspace, envp, timeout_ms, cfg_.max_artifact_total_bytes, cancel, err_obs);
        if (req.ubsan) ubsan_tracker.finish();
        resp.dropped_out = rr.dropped_out;
        resp.dropped_err += rr.dropped_err;
        lb.stop();
        if (!use_cache) unlink(bin_path.c_str());

        resp.run_ms = rr.elapsed_ms;
        resp.exit_code = rr.exit_code;
        resp.timed_out = rr.timed_out;
        resp.ok = rr.ok();
        resp.stdout_text = fs::clean_terminal_output(rr.out);
        std::string run_err = fs::clean_terminal_output(rr.err);
        if (req.ubsan) {
            run_err = ubsan_matcher.rewrite_text(run_err);
            resp.ubsan_errors = ubsan_tracker.total_count();
            if (resp.ubsan_errors > 0) {
                resp.ok = false;
                if (ubsan_tracker.dropped_count() > 0 && resp.error.empty()) {
                    resp.error = "ubsan detected " + std::to_string(ubsan_tracker.dropped_count()) +
                                 " report(s) beyond stderr capture limit";
                    if (!ubsan_tracker.dropped_preview().empty()) {
                        resp.error += ":\n" + ubsan_tracker.dropped_preview();
                    }
                }
            }
        }
        resp.stderr_text += run_err;
        if (resp.timed_out) {
            resp.error = "execution timed out after " + std::to_string(timeout_ms) + "ms";
        }

        apply_state_and_budget(resp, state);
        finalize_total(resp, total_t0);
        return resp;
    }

private:
    Config cfg_;
    ToolHost tools_;
    std::string source_dir_;
    std::string prelude_hash_;
    std::string ftlc_version_;
    std::string compiler_id_;

    std::string compiler_identity() const {
        std::string path = cfg_.ftlc_bin;
        if (!path.contains('/')) path = proc::resolve_executable(path, filter_env(cfg_.allow_env));
        if (path.empty()) return {};
        // proc::run changes to the workspace before executing a relative path.
        if (path.front() != '/') path = cfg_.workspace + "/" + path;
        struct stat st {};
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
        return path + ":" + std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino)
            + ":" + std::to_string(st.st_size) + ":" + std::to_string(st.st_mtim.tv_sec)
            + ":" + std::to_string(st.st_mtim.tv_nsec) + ":" + std::to_string(st.st_ctim.tv_sec)
            + ":" + std::to_string(st.st_ctim.tv_nsec);
    }

    void refresh_compiler() {
        auto id = compiler_identity();
        if (!id.empty() && id == compiler_id_) return;
        auto vr = proc::run({cfg_.ftlc_bin, "--version"}, cfg_.workspace, filter_env(cfg_.allow_env), 5000);
        ftlc_version_ = vr.ok() ? std::string(fs::strip_eol(vr.out)) : "ftlc-unknown:" + cfg_.ftlc_bin;
        compiler_id_ = vr.ok() && id == compiler_identity() ? id : std::string{};
    }

    std::mutex sessions_mu_;
    std::map<std::string, SessionState> sessions_;
    std::atomic<uint64_t> sock_seq_{0};

    SessionState& get_session(const std::string& name) {
        std::lock_guard<std::mutex> lk(sessions_mu_);
        return sessions_[name];
    }

    static std::string normalize_opt(std::string_view raw) {
        if (raw == "0" || raw == "1" || raw == "2" || raw == "3" || raw == "s" || raw == "z") {
            return std::string(raw);
        }
        return "3";
    }

    static int count_newlines(std::string_view s) {
        int n = 0;
        for (char c : s) {
            if (c == '\n') ++n;
        }
        return n;
    }

    // Detects if user code defines a top-level main() function.
    // Handles digit separators (1'000), raw strings (R"d(...)d"), #if 0 blocks,
    // comments between main and '(', and excludes qualified calls (ns::main()).
    static bool has_main_function(std::string_view code) {
        int brace = 0;
        int pp_skip_depth = 0;
        bool at_line_start = true;
        char prev_nonws = 0;
        size_t i = 0;
        while (i < code.size()) {
            char c = code[i];
            if (c == '\n') {
                at_line_start = true;
                ++i;
                continue;
            }
            if (at_line_start && (c == ' ' || c == '\t' || c == '\r')) {
                ++i;
                continue;
            }
            if (at_line_start && c == '#') {
                size_t ls = i;
                while (i < code.size() && code[i] != '\n') {
                    if (code[i] == '\\' && i + 1 < code.size() && code[i + 1] == '\n') i += 2;
                    else ++i;
                }
                std::string_view dir = code.substr(ls + 1, i - ls - 1);
                while (!dir.empty() && (dir.front() == ' ' || dir.front() == '\t')) dir.remove_prefix(1);
                if (pp_skip_depth > 0) {
                    if (dir.starts_with("if")) ++pp_skip_depth;
                    else if (dir.starts_with("endif")) --pp_skip_depth;
                    else if (pp_skip_depth == 1 && (dir.starts_with("else") || dir.starts_with("elif"))) {
                        pp_skip_depth = 0;
                    }
                } else if (dir.starts_with("if") && dir.size() > 2 && (dir[2] == ' ' || dir[2] == '\t')) {
                    size_t k = 2;
                    while (k < dir.size() && (dir[k] == ' ' || dir[k] == '\t')) ++k;
                    if (k < dir.size() && dir[k] == '0' &&
                        (k + 1 == dir.size() || !std::isalnum(static_cast<unsigned char>(dir[k + 1])))) {
                        pp_skip_depth = 1;
                    }
                }
                at_line_start = true;
                continue;
            }
            at_line_start = false;
            if (pp_skip_depth > 0) {
                ++i;
                continue;
            }
            if (c == '/' && i + 1 < code.size() && code[i + 1] == '/') {
                i += 2;
                while (i < code.size() && code[i] != '\n') ++i;
                continue;
            }
            if (c == '/' && i + 1 < code.size() && code[i + 1] == '*') {
                i += 2;
                while (i + 1 < code.size() && !(code[i] == '*' && code[i + 1] == '/')) ++i;
                i = std::min(code.size(), i + 2);
                continue;
            }
            // Raw string literal: (R|LR|uR|UR|u8R)"delim(...)delim"
            if (i == 0 || !is_ident_char(code[i - 1])) {
                size_t rpos = std::string_view::npos;
                if (code.substr(i).starts_with("u8R\"")) rpos = i + 2;
                else if ((c == 'L' || c == 'u' || c == 'U') && i + 2 < code.size() &&
                         code[i + 1] == 'R' && code[i + 2] == '"') rpos = i + 1;
                else if (c == 'R' && i + 1 < code.size() && code[i + 1] == '"') rpos = i;
                if (rpos != std::string_view::npos) {
                    size_t dstart = rpos + 2;
                    size_t paren = code.find('(', dstart);
                    if (paren != std::string_view::npos && paren - dstart <= 16 &&
                        is_valid_raw_delim(code.substr(dstart, paren - dstart))) {
                        std::string end_tok = ")" + std::string(code.substr(dstart, paren - dstart)) + "\"";
                        size_t close_pos = code.find(end_tok, paren + 1);
                        i = (close_pos == std::string_view::npos) ? code.size() : close_pos + end_tok.size();
                        prev_nonws = '"';
                        continue;
                    }
                }
            }
            // Numeric literal (including C++14 digit separators like 1'000 and 0xFF'AA).
            if (std::isdigit(static_cast<unsigned char>(c)) && (i == 0 || !is_ident_char(code[i - 1]))) {
                ++i;
                while (i < code.size() &&
                       (std::isalnum(static_cast<unsigned char>(code[i])) || code[i] == '\'' || code[i] == '.')) {
                    ++i;
                }
                prev_nonws = '0';
                continue;
            }
            if (c == '"' || c == '\'') {
                char q = c;
                ++i;
                while (i < code.size()) {
                    if (code[i] == '\\') i += 2;
                    else if (code[i] == q) {
                        ++i;
                        break;
                    } else {
                        ++i;
                    }
                }
                prev_nonws = q;
                continue;
            }
            if (c == '{') {
                ++brace;
                prev_nonws = c;
                ++i;
                continue;
            }
            if (c == '}') {
                if (brace > 0) --brace;
                prev_nonws = c;
                ++i;
                continue;
            }
            if (brace == 0 && (std::isalpha(static_cast<unsigned char>(c)) || c == '_')) {
                size_t st = i;
                while (i < code.size() && (std::isalnum(static_cast<unsigned char>(code[i])) || code[i] == '_')) ++i;
                std::string_view ident = code.substr(st, i - st);
                if (ident == "main" && prev_nonws != ':' && prev_nonws != '.' && prev_nonws != '>') {
                    // Skip whitespace and comments between 'main' and '('.
                    size_t j = i;
                    while (j < code.size()) {
                        char jc = code[j];
                        if (jc == ' ' || jc == '\t' || jc == '\n' || jc == '\r') {
                            ++j;
                        } else if (jc == '/' && j + 1 < code.size() && code[j + 1] == '/') {
                            j += 2;
                            while (j < code.size() && code[j] != '\n') ++j;
                        } else if (jc == '/' && j + 1 < code.size() && code[j + 1] == '*') {
                            j += 2;
                            while (j + 1 < code.size() && !(code[j] == '*' && code[j + 1] == '/')) ++j;
                            j = std::min(code.size(), j + 2);
                        } else {
                            break;
                        }
                    }
                    if (j < code.size() && code[j] == '(') return true;
                }
                prev_nonws = ident.back();
                continue;
            }
            if (c != ' ' && c != '\t' && c != '\r') prev_nonws = c;
            ++i;
        }
        return false;
    }

    static std::string wrap_cell(const std::string& code,
                                 const std::string& defs,
                                 int& body_line_offset_out,
                                 int& top_lines_out) {
        std::string header = "#include \"cm_prelude.hpp\"\n";
        if (!defs.empty()) {
            header += defs;
            if (header.back() != '\n') header.push_back('\n');
        }
        if (has_main_function(code)) {
            top_lines_out = 0;
            body_line_offset_out = count_newlines(header);
            return header + code + "\n";
        }
        // Hoist leading #include / #define (incl. backslash continuations) / #pragma / using / comments out of main().
        std::string top;
        std::string body;
        size_t pos = 0;
        bool in_top = true;
        bool in_cont = false;
        while (pos < code.size()) {
            size_t nl = code.find('\n', pos);
            std::string_view line = (nl == std::string::npos) ? std::string_view(code).substr(pos)
                                                              : std::string_view(code).substr(pos, nl - pos + 1);
            size_t ws = 0;
            while (ws < line.size() && (line[ws] == ' ' || line[ws] == '\t')) ++ws;
            std::string_view trimmed = line.substr(ws);
            bool cont_here = false;
            {
                std::string_view no_eol = fs::strip_eol(line);
                while (!no_eol.empty() && (no_eol.back() == ' ' || no_eol.back() == '\t')) no_eol.remove_suffix(1);
                if (!no_eol.empty() && no_eol.back() == '\\') cont_here = true;
            }
            auto is_hoistable_pp = [](std::string_view t) {
                if (t.starts_with("#")) t.remove_prefix(1);
                else if (t.starts_with("%:")) t.remove_prefix(2);
                else return false;
                while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
                return t.starts_with("include") || t.starts_with("pragma") || t.starts_with("define");
            };
            if (in_top && (in_cont || is_hoistable_pp(trimmed) || trimmed.starts_with("using namespace ") ||
                           trimmed.starts_with("//") || trimmed.empty() || trimmed == "\n" || trimmed == "\r\n")) {
                top.append(line);
                in_cont = cont_here;
            } else {
                in_top = false;
                in_cont = false;
                body.append(line);
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        if (!top.empty() && top.back() != '\n') top.push_back('\n');
        top_lines_out = count_newlines(top);
        std::string prefix = header + top + "int main(int argc, char** argv) {\n(void)argc; (void)argv;\n";
        body_line_offset_out = count_newlines(prefix) - top_lines_out;
        return prefix + body + "\nreturn 0;\n}\n";
    }

    struct SourceMap {
        const std::string& path;
        int preamble, defs, top, body;

        void map(std::string& file, int64_t& line) const {
            if (file != path) return;
            if (line <= preamble) file = "prelude";
            else if (line <= preamble + defs) {
                file = "defs";
                line -= preamble;
            } else {
                file = "cell";
                line = std::max<int64_t>(1, line - (line <= preamble + defs + top ? preamble + defs : body));
            }
        }

        void map(json::Value& item) const {
            std::string file(item.str_or("file"));
            if (file != path) return;
            int64_t line = item.int_or("line");
            map(file, line);
            item.set("file", file);
            item.set("line", line);
        }
    };

    struct DepSafetyResult {
        bool safe = true;
        std::vector<std::string> quoted_includes;
        std::vector<std::string> quoted_embeds;
        std::vector<std::string> angle_includes;
    };

    struct VerifiedFile {
        std::string real_path;
        std::string sha256;
        std::string body;
        dev_t dev = 0;
        ino_t ino = 0;
    };

    // C++23 phase-2 line splicing: FTLC splices backslash followed by [ \t]*\r?\n.
    // Flag ambiguous \v/\f continuations so analyze_dep_safety conservatively bypasses
    // regardless of whether a compiler splices vertical tab / form feed.
    static std::string_view splice_backslash_newlines(std::string_view raw,
                                                      std::string& storage,
                                                      bool& did_splice,
                                                      bool& ambiguous_splice) {
        did_splice = false;
        ambiguous_splice = false;
        if (!raw.contains('\\')) return raw;
        storage.clear();
        storage.reserve(raw.size());
        for (size_t i = 0; i < raw.size();) {
            if (raw[i] == '\\') {
                size_t j = i + 1;
                bool saw_vf = false;
                while (j < raw.size() && (raw[j] == ' ' || raw[j] == '\t' || raw[j] == '\v' || raw[j] == '\f')) {
                    if (raw[j] == '\v' || raw[j] == '\f') saw_vf = true;
                    ++j;
                }
                if (j < raw.size() && raw[j] == '\r') ++j;
                if (j < raw.size() && raw[j] == '\n') {
                    if (saw_vf) {
                        ambiguous_splice = true;
                    } else {
                        did_splice = true;
                        i = j + 1;
                        continue;
                    }
                }
            }
            storage.push_back(raw[i++]);
        }
        return did_splice ? std::string_view(storage) : raw;
    }

    static bool is_ident_char(char c) {
        unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) || u == '_';
    }

    static bool is_valid_raw_delim(std::string_view d) {
        if (d.size() > 16) return false;
        for (char c : d) {
            unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x21 || u > 0x7E || c == '(' || c == ')' || c == '\\') return false;
        }
        return true;
    }

    static bool contains_ident_token(std::string_view s, std::string_view tok) {
        size_t pos = 0;
        while ((pos = s.find(tok, pos)) != std::string_view::npos) {
            bool left_ok = (pos == 0) || !is_ident_char(s[pos - 1]);
            bool right_ok = (pos + tok.size() == s.size()) || !is_ident_char(s[pos + tok.size()]);
            if (left_ok && right_ok) return true;
            pos += tok.size();
        }
        return false;
    }

    // Conservatively analyzes source text for constructs that FTLC -MD -MF cannot
    // track reliably (absent optional headers/embeds, inline asm/.incbin, dynamic
    // date/time macros, macro token pasting, include_next, macro-computed includes).
    // Collects all quoted #include / #embed targets for post-compile resolution checks.
    static DepSafetyResult analyze_dep_safety(std::string_view raw) {
        DepSafetyResult res;
        std::string spliced_buf;
        bool did_splice = false;
        bool ambiguous_splice = false;
        std::string_view s = splice_backslash_newlines(raw, spliced_buf, did_splice, ambiguous_splice);

        // Bypass on ambiguous \v/\f continuations, or if both a spliced line continuation
        // and a raw string appear in the same source (raw strings revert phase-2 splicing).
        if (ambiguous_splice || (did_splice && s.contains("R\""))) {
            res.safe = false;
            return res;
        }

        if (s.contains("__has_include") || s.contains("__has_embed") || s.contains("include_next") ||
            s.contains(".incbin") || s.contains("__DATE__") || s.contains("__TIME__") ||
            s.contains("__TIMESTAMP__") || s.contains("??=") || s.contains("??/") ||
            contains_ident_token(s, "asm") || contains_ident_token(s, "__asm") ||
            contains_ident_token(s, "__asm__")) {
            res.safe = false;
            return res;
        }

        bool at_line_start = true;
        size_t i = 0;
        while (i < s.size()) {
            char c = s[i];
            if (c == '\n') {
                at_line_start = true;
                ++i;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
                ++i;
                continue;
            }
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') {
                i += 2;
                while (i < s.size() && s[i] != '\n') ++i;
                continue;
            }
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
                i += 2;
                while (i + 1 < s.size() && !(s[i] == '*' && s[i + 1] == '/')) {
                    if (s[i] == '\n') at_line_start = true;
                    ++i;
                }
                i = std::min(s.size(), i + 2);
                continue;
            }
            if (at_line_start && (c == '#' || (c == '%' && i + 1 < s.size() && s[i + 1] == ':'))) {
                size_t dir_start = (c == '#') ? (i + 1) : (i + 2);
                size_t nl = s.find('\n', dir_start);
                std::string_view line = (nl == std::string_view::npos) ? s.substr(dir_start)
                                                                       : s.substr(dir_start, nl - dir_start);
                // Token pasting (including mixed digraph forms #%:, %:#) in any directive can
                // synthesize __has_include, asm, etc. Raw strings in directives can span lines.
                if (line.contains("##") || line.contains("%:%:") || line.contains("#%:") ||
                    line.contains("%:#") || line.contains("R\"")) {
                    res.safe = false;
                    return res;
                }
                // Reject multi-line block comments or unclosed quotes starting inside a directive.
                for (size_t m = 0; m < line.size();) {
                    if (line[m] == '/' && m + 1 < line.size() && line[m + 1] == '/') break;
                    if (line[m] == '/' && m + 1 < line.size() && line[m + 1] == '*') {
                        size_t close = line.find("*/", m + 2);
                        if (close == std::string_view::npos) {
                            res.safe = false;
                            return res;
                        }
                        m = close + 2;
                        continue;
                    }
                    if (std::isdigit(static_cast<unsigned char>(line[m])) &&
                        (m == 0 || !is_ident_char(line[m - 1]))) {
                        ++m;
                        while (m < line.size() && (is_ident_char(line[m]) || line[m] == '\'' || line[m] == '.')) ++m;
                        continue;
                    }
                    if (line[m] == '"' || line[m] == '\'') {
                        char q = line[m++];
                        bool closed = false;
                        while (m < line.size()) {
                            if (line[m] == '\\' && m + 1 < line.size()) m += 2;
                            else if (line[m] == q) {
                                ++m;
                                closed = true;
                                break;
                            } else {
                                ++m;
                            }
                        }
                        if (!closed) {
                            res.safe = false;
                            return res;
                        }
                        continue;
                    }
                    ++m;
                }
                auto skip_ws_comments = [](std::string_view lv, size_t& k) {
                    while (k < lv.size()) {
                        if (lv[k] == ' ' || lv[k] == '\t' || lv[k] == '\r' || lv[k] == '\v' || lv[k] == '\f') {
                            ++k;
                        } else if (k + 1 < lv.size() && lv[k] == '/' && lv[k + 1] == '*') {
                            k += 2;
                            while (k + 1 < lv.size() && !(lv[k] == '*' && lv[k + 1] == '/')) ++k;
                            k = std::min(lv.size(), k + 2);
                        } else if (k + 1 < lv.size() && lv[k] == '/' && lv[k + 1] == '/') {
                            k = lv.size();
                        } else {
                            break;
                        }
                    }
                };
                size_t k = 0;
                skip_ws_comments(line, k);
                size_t name_start = k;
                while (k < line.size() && is_ident_char(line[k])) ++k;
                std::string_view dir = line.substr(name_start, k - name_start);
                if (dir == "include_next" || dir == "import" || dir == "module") {
                    res.safe = false;
                    return res;
                }
                if (dir == "include" || dir == "embed") {
                    skip_ws_comments(line, k);
                    if (k >= line.size()) {
                        res.safe = false;
                        return res;
                    }
                    if (line[k] == '<') {
                        size_t close_a = line.find('>', k + 1);
                        if (dir == "embed" || close_a == std::string_view::npos || close_a == k + 1) {
                            res.safe = false;
                            return res;
                        }
                        res.angle_includes.emplace_back(line.substr(k + 1, close_a - k - 1));
                    } else if (line[k] == '"') {
                        size_t close_q = line.find('"', k + 1);
                        if (close_q == std::string_view::npos || close_q == k + 1) {
                            res.safe = false;
                            return res;
                        }
                        std::string_view target = line.substr(k + 1, close_q - k - 1);
                        if (target.contains('\r') || target.contains('\n')) {
                            res.safe = false;
                            return res;
                        }
                        if (dir == "include") res.quoted_includes.emplace_back(target);
                        else res.quoted_embeds.emplace_back(target);
                    } else {
                        // Macro-computed #include / #embed: bypass on uncertainty.
                        res.safe = false;
                        return res;
                    }
                }
                i = (nl == std::string_view::npos) ? s.size() : nl + 1;
                at_line_start = true;
                continue;
            }
            at_line_start = false;
            // Raw string literal: (R|LR|uR|UR|u8R)"delim(...)delim"
            if (i == 0 || !is_ident_char(s[i - 1])) {
                size_t rpos = std::string_view::npos;
                if (s.substr(i).starts_with("u8R\"")) rpos = i + 2;
                else if ((c == 'L' || c == 'u' || c == 'U') && i + 2 < s.size() &&
                         s[i + 1] == 'R' && s[i + 2] == '"') rpos = i + 1;
                else if (c == 'R' && i + 1 < s.size() && s[i + 1] == '"') rpos = i;
                if (rpos != std::string_view::npos) {
                    size_t dstart = rpos + 2;
                    size_t paren = s.find('(', dstart);
                    if (paren != std::string_view::npos && paren - dstart <= 16 &&
                        is_valid_raw_delim(s.substr(dstart, paren - dstart))) {
                        std::string end_tok = ")" + std::string(s.substr(dstart, paren - dstart)) + "\"";
                        size_t close_pos = s.find(end_tok, paren + 1);
                        if (close_pos == std::string_view::npos) {
                            res.safe = false;
                            return res;
                        }
                        i = close_pos + end_tok.size();
                        continue;
                    }
                }
            }
            if (std::isdigit(static_cast<unsigned char>(c)) && (i == 0 || !is_ident_char(s[i - 1]))) {
                ++i;
                while (i < s.size() && (is_ident_char(s[i]) || s[i] == '\'' || s[i] == '.')) ++i;
                continue;
            }
            if (c == '"' || c == '\'') {
                char q = c;
                ++i;
                while (i < s.size() && s[i] != '\n') {
                    if (s[i] == '\\' && i + 1 < s.size()) i += 2;
                    else if (s[i] == q) {
                        ++i;
                        break;
                    } else {
                        ++i;
                    }
                }
                continue;
            }
            ++i;
        }
        return res;
    }

    static bool is_lower_hex(std::string_view s, size_t exact_len) {
        if (s.size() != exact_len) return false;
        for (char c : s) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        }
        return true;
    }

    static bool timespec_after(const struct timespec& a, const struct timespec& b) {
        return a.tv_sec > b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec > b.tv_nsec);
    }

    static bool same_stat_identity(const struct stat& a, const struct stat& b) {
        return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size &&
               a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
               a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
    }

    static bool check_path_symlinks_not_after(const std::string& path, const struct timespec& limit) {
        if (path.empty() || path.front() != '/') return false;
        size_t pos = 1;
        while (pos < path.size()) {
            while (pos < path.size() && path[pos] == '/') ++pos;
            if (pos >= path.size()) break;
            size_t slash = path.find('/', pos);
            size_t end = (slash == std::string::npos) ? path.size() : slash;
            std::string prefix = path.substr(0, end);
            struct stat lst {};
            if (lstat(prefix.c_str(), &lst) != 0) return false;
            if (S_ISLNK(lst.st_mode) &&
                (timespec_after(lst.st_mtim, limit) || timespec_after(lst.st_ctim, limit))) {
                return false;
            }
            pos = end;
        }
        return true;
    }

    // Single-fd verified regular-file read: checks symlink ancestors (when compile_t0 is set),
    // fstat before/after reading, path re-stat, and realpath identity so content and metadata match.
    static bool read_regular_file_verified(const std::string& path,
                                           size_t max_bytes,
                                           const struct timespec* compile_t0,
                                           bool keep_body,
                                           VerifiedFile& out) {
        if (path.empty() || path.front() != '/' || path.contains('\r') || path.contains('\n')) return false;
        if (compile_t0 && !check_path_symlinks_not_after(path, *compile_t0)) return false;

        int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) return false;
        struct FdGuard {
            int fd;
            ~FdGuard() {
                if (fd >= 0) close(fd);
            }
        } guard{fd};

        struct stat st1 {};
        if (fstat(fd, &st1) != 0 || !S_ISREG(st1.st_mode) ||
            st1.st_size < 0 || static_cast<size_t>(st1.st_size) > max_bytes) {
            return false;
        }
        if (compile_t0 && (timespec_after(st1.st_mtim, *compile_t0) || timespec_after(st1.st_ctim, *compile_t0))) {
            return false;
        }

        std::string buf;
        buf.reserve(static_cast<size_t>(st1.st_size));
        char chunk[16384];
        for (;;) {
            ssize_t n = read(fd, chunk, sizeof(chunk));
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) break;
            if (buf.size() + static_cast<size_t>(n) > max_bytes) return false;
            buf.append(chunk, static_cast<size_t>(n));
        }

        struct stat st2 {};
        if (fstat(fd, &st2) != 0 || !same_stat_identity(st1, st2) ||
            buf.size() != static_cast<size_t>(st2.st_size)) {
            return false;
        }
        struct stat st3 {};
        if (stat(path.c_str(), &st3) != 0 || !same_stat_identity(st1, st3)) return false;
        char rp[PATH_MAX];
        if (!realpath(path.c_str(), rp)) return false;
        struct stat st4 {};
        if (stat(rp, &st4) != 0 || st4.st_dev != st1.st_dev || st4.st_ino != st1.st_ino) return false;

        out.real_path = rp;
        out.sha256 = ftl::sha256_hex(buf);
        out.dev = st1.st_dev;
        out.ino = st1.st_ino;
        if (keep_body) out.body = std::move(buf);
        else out.body.clear();
        return true;
    }

    static void snapshot_direct_targets(const DepSafetyResult& src_safety,
                                        const std::string& source_dir,
                                        const std::string& prelude_path,
                                        std::map<std::string, VerifiedFile>& out) {
        constexpr size_t kMaxDepBytes = 8 * 1024 * 1024;
        std::string prelude_real;
        {
            char rp[PATH_MAX];
            if (realpath(prelude_path.c_str(), rp)) prelude_real = rp;
        }
        auto snap_list = [&](const std::vector<std::string>& targets) {
            for (const auto& t : targets) {
                if (t.empty() || t.contains('\r') || t.contains('\n')) continue;
                std::string cand = (t.front() == '/') ? t : fs::join_path(source_dir, t);
                if (out.contains(cand)) continue;
                VerifiedFile vf;
                if (read_regular_file_verified(cand, kMaxDepBytes, nullptr, false, vf)) {
                    if (!prelude_real.empty() && vf.real_path == prelude_real) continue;
                    out.emplace(std::move(cand), std::move(vf));
                }
            }
        };
        snap_list(src_safety.quoted_includes);
        snap_list(src_safety.quoted_embeds);
    }

    static bool verify_quoted_targets(const std::vector<std::string>& targets,
                                      const std::string& file_dir,
                                      const std::vector<std::string>& resolved_deps,
                                      const std::string& allow_prelude_real,
                                      const struct timespec& compile_t0,
                                      std::vector<std::string>& extra_watch_paths,
                                      std::vector<std::string>* resolved_out = nullptr) {
        for (const auto& t : targets) {
            if (t.empty() || t.contains('\r') || t.contains('\n')) return false;
            std::string cand = (t.front() == '/') ? t : fs::join_path(file_dir, t);
            if (cand.empty() || cand.front() != '/') return false;
            if (!check_path_symlinks_not_after(cand, compile_t0)) return false;
            struct stat st {};
            if (stat(cand.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
            if (timespec_after(st.st_mtim, compile_t0) || timespec_after(st.st_ctim, compile_t0)) return false;
            char rp[PATH_MAX];
            if (!realpath(cand.c_str(), rp)) return false;
            std::string real(rp);
            if (!allow_prelude_real.empty() && real == allow_prelude_real) continue;
            if (!std::binary_search(resolved_deps.begin(), resolved_deps.end(), real)) return false;
            if (resolved_out) resolved_out->push_back(real);
            extra_watch_paths.push_back(std::move(cand));
        }
        return true;
    }

    static bool build_verified_dep_manifest(const std::vector<std::string>& raw_dep_files,
                                            const std::string& src_path,
                                            const std::string& prelude_path,
                                            const std::string& source_dir,
                                            const DepSafetyResult& src_safety,
                                            const std::map<std::string, VerifiedFile>& pre_snaps,
                                            const struct timespec& compile_t0,
                                            std::string& manifest_body_out) {
        constexpr size_t kMaxDepFiles = 128;
        constexpr size_t kMaxDepBytes = 8 * 1024 * 1024;
        std::vector<std::string> ext_deps;
        for (const auto& d : raw_dep_files) {
            if (d == src_path || d == prelude_path) continue;
            if (d.empty() || d.front() != '/' || d.contains('\n') || d.contains('\r')) return false;
            ext_deps.push_back(d);
        }
        std::sort(ext_deps.begin(), ext_deps.end());
        ext_deps.erase(std::unique(ext_deps.begin(), ext_deps.end()), ext_deps.end());
        if (ext_deps.size() > kMaxDepFiles) return false;

        std::string prelude_real;
        {
            char rp[PATH_MAX];
            if (realpath(prelude_path.c_str(), rp)) prelude_real = rp;
        }
        std::vector<std::string> resolved_deps;
        resolved_deps.reserve(ext_deps.size());
        std::map<std::string, VerifiedFile> verified_deps;
        for (const auto& d : ext_deps) {
            VerifiedFile vf;
            if (!read_regular_file_verified(d, kMaxDepBytes, &compile_t0, true, vf)) return false;
            resolved_deps.push_back(vf.real_path);
            verified_deps.emplace(d, std::move(vf));
        }
        std::sort(resolved_deps.begin(), resolved_deps.end());
        resolved_deps.erase(std::unique(resolved_deps.begin(), resolved_deps.end()), resolved_deps.end());

        std::vector<std::string> extra_watch;
        std::vector<std::string> included_reals;
        std::vector<std::string> embed_reals;
        if (!verify_quoted_targets(src_safety.quoted_includes, source_dir, resolved_deps, prelude_real,
                                   compile_t0, extra_watch, &included_reals)) {
            return false;
        }
        if (!verify_quoted_targets(src_safety.quoted_embeds, source_dir, resolved_deps, prelude_real,
                                   compile_t0, extra_watch, &embed_reals)) {
            return false;
        }

        // Mark any angle-bracket #include that could refer to an external disk file as included.
        auto mark_angle_includes = [&](const std::vector<std::string>& angles) {
            for (const auto& t : angles) {
                if (t.empty()) continue;
                std::string cand = (t.front() == '/') ? t : fs::join_path(source_dir, t);
                char rp[PATH_MAX];
                if (realpath(cand.c_str(), rp)) included_reals.emplace_back(rp);
                for (const auto& r : resolved_deps) {
                    if (r == t || (r.size() > t.size() && r.ends_with(t) && r[r.size() - t.size() - 1] == '/')) {
                        included_reals.push_back(r);
                    }
                }
            }
        };
        mark_angle_includes(src_safety.angle_includes);

        // Scan included headers iteratively; files strictly referenced only by #embed (never
        // #include) are raw byte payloads and skip C++ preprocessor scanning while still being
        // verified by SHA-256, (dev, ino), and realpath.
        std::vector<std::string> scanned_headers;
        auto is_in_vec = [](const std::vector<std::string>& v, const std::string& x) {
            return std::find(v.begin(), v.end(), x) != v.end();
        };
        bool progress = true;
        while (progress) {
            progress = false;
            for (const auto& [d, vf] : verified_deps) {
                if (is_in_vec(scanned_headers, d)) continue;
                bool strictly_embed_only = !is_in_vec(included_reals, vf.real_path) &&
                                           is_in_vec(embed_reals, vf.real_path);
                if (strictly_embed_only) continue;
                scanned_headers.push_back(d);
                progress = true;
                auto ds = analyze_dep_safety(vf.body);
                if (!ds.safe) return false;
                if (!verify_quoted_targets(ds.quoted_includes, fs::parent_dir(d), resolved_deps, "",
                                           compile_t0, extra_watch, &included_reals)) {
                    return false;
                }
                if (!verify_quoted_targets(ds.quoted_embeds, fs::parent_dir(d), resolved_deps, "",
                                           compile_t0, extra_watch, &embed_reals)) {
                    return false;
                }
                mark_angle_includes(ds.angle_includes);
            }
        }

        // Also record any quoted path spelling that differs from FTLC's depfile output
        // (e.g., symlink paths if a compiler resolves them) so symlink retargets invalidate.
        for (const auto& wp : extra_watch) {
            if (verified_deps.contains(wp)) continue;
            if (verified_deps.size() >= kMaxDepFiles) return false;
            VerifiedFile vf;
            if (!read_regular_file_verified(wp, kMaxDepBytes, &compile_t0, false, vf)) return false;
            verified_deps.emplace(wp, std::move(vf));
        }

        // Verify direct targets did not change content, inode, or symlink resolution during compile.
        for (const auto& [cand, pre] : pre_snaps) {
            auto it = verified_deps.find(cand);
            if (it == verified_deps.end()) return false;
            const auto& post = it->second;
            if (post.dev != pre.dev || post.ino != pre.ino ||
                post.real_path != pre.real_path || post.sha256 != pre.sha256) {
                return false;
            }
        }

        manifest_body_out.clear();
        for (const auto& [d, vf] : verified_deps) {
            manifest_body_out += vf.sha256;
            manifest_body_out.push_back(' ');
            manifest_body_out += std::to_string(static_cast<uint64_t>(vf.dev));
            manifest_body_out.push_back(':');
            manifest_body_out += std::to_string(static_cast<uint64_t>(vf.ino));
            manifest_body_out.push_back(' ');
            manifest_body_out += std::to_string(d.size());
            manifest_body_out.push_back(':');
            manifest_body_out += d;
            manifest_body_out.push_back(' ');
            manifest_body_out += std::to_string(vf.real_path.size());
            manifest_body_out.push_back(':');
            manifest_body_out += vf.real_path;
            manifest_body_out.push_back('\n');
        }
        return true;
    }

    static bool parse_u64_until(std::string_view line, size_t& pos, char delim, uint64_t& out) {
        size_t start = pos;
        uint64_t v = 0;
        while (pos < line.size() && line[pos] != delim) {
            char c = line[pos];
            if (c < '0' || c > '9') return false;
            uint64_t d = static_cast<uint64_t>(c - '0');
            if (v > (UINT64_MAX - d) / 10) return false;
            v = v * 10 + d;
            ++pos;
        }
        if (pos == start || pos >= line.size() || line[pos] != delim) return false;
        ++pos;
        out = v;
        return true;
    }

    static bool load_dep_cache(const std::string& deps_path,
                               const std::string& cache_dir,
                               std::string& out_bin_path,
                               std::vector<std::string>& out_ext_deps) {
        constexpr size_t kMaxDepFiles = 128;
        constexpr size_t kMaxDepBytes = 8 * 1024 * 1024;
        std::string raw, err;
        if (!fs::read_file(deps_path, raw, err, 1024 * 1024)) return false;
        size_t nl = raw.find('\n');
        std::string_view header = (nl == std::string::npos) ? std::string_view(raw) : std::string_view(raw).substr(0, nl);
        if (!header.starts_with("v2 ")) return false;
        std::string_view final_key = header.substr(3);
        if (!is_lower_hex(final_key, 24)) return false;
        std::string cand_bin = cache_dir + "/cell-" + std::string(final_key);
        struct stat bst {};
        if (stat(cand_bin.c_str(), &bst) != 0 || !S_ISREG(bst.st_mode) || access(cand_bin.c_str(), X_OK) != 0) {
            return false;
        }

        out_ext_deps.clear();
        if (nl != std::string::npos) {
            size_t pos = nl + 1;
            while (pos < raw.size()) {
                size_t end = raw.find('\n', pos);
                std::string_view line = (end == std::string::npos) ? std::string_view(raw).substr(pos)
                                                                   : std::string_view(raw).substr(pos, end - pos);
                if (!line.empty()) {
                    if (out_ext_deps.size() >= kMaxDepFiles) return false;
                    if (line.size() < 70 || line[64] != ' ') return false;
                    std::string_view want_sha = line.substr(0, 64);
                    if (!is_lower_hex(want_sha, 64)) return false;
                    size_t p = 65;
                    uint64_t want_dev = 0, want_ino = 0, path_len = 0, real_len = 0;
                    if (!parse_u64_until(line, p, ':', want_dev)) return false;
                    if (!parse_u64_until(line, p, ' ', want_ino)) return false;
                    if (!parse_u64_until(line, p, ':', path_len)) return false;
                    if (path_len == 0 || path_len > PATH_MAX || p + path_len >= line.size() ||
                        line[p + path_len] != ' ') {
                        return false;
                    }
                    std::string dep(line.substr(p, static_cast<size_t>(path_len)));
                    p += static_cast<size_t>(path_len) + 1;
                    if (!parse_u64_until(line, p, ':', real_len)) return false;
                    if (real_len == 0 || real_len > PATH_MAX || p + real_len != line.size()) return false;
                    std::string_view want_real = line.substr(p, static_cast<size_t>(real_len));
                    if (dep.front() != '/' || want_real.front() != '/') return false;

                    VerifiedFile vf;
                    if (!read_regular_file_verified(dep, kMaxDepBytes, nullptr, false, vf)) return false;
                    if (static_cast<uint64_t>(vf.dev) != want_dev ||
                        static_cast<uint64_t>(vf.ino) != want_ino ||
                        vf.real_path != want_real ||
                        vf.sha256 != want_sha) {
                        return false;
                    }
                    out_ext_deps.push_back(std::move(dep));
                }
                if (end == std::string::npos) break;
                pos = end + 1;
            }
        }
        (void)utimensat(AT_FDCWD, deps_path.c_str(), nullptr, 0);
        (void)utimensat(AT_FDCWD, cand_bin.c_str(), nullptr, 0);
        out_bin_path = std::move(cand_bin);
        return true;
    }

    static bool read_depfile(const std::string& dep_path, std::vector<std::string>& out) {
        std::string raw, err;
        if (!fs::read_file(dep_path, raw, err)) return false;
        size_t i = 0;
        bool found_colon = false;
        while (i < raw.size()) {
            if (raw[i] == '\\' && i + 1 < raw.size()) {
                i += 2;
                continue;
            }
            if (raw[i] == ':' && (i + 1 == raw.size() || raw[i + 1] == ' ' || raw[i + 1] == '\t' ||
                                  raw[i + 1] == '\r' || raw[i + 1] == '\n' ||
                                  (raw[i + 1] == '\\' && i + 2 < raw.size() &&
                                   (raw[i + 2] == '\n' ||
                                    (raw[i + 2] == '\r' && i + 3 < raw.size() && raw[i + 3] == '\n'))))) {
                ++i;
                found_colon = true;
                break;
            }
            ++i;
        }
        if (!found_colon) return false;
        while (i < raw.size()) {
            while (i < raw.size()) {
                if (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\r' || raw[i] == '\n') {
                    ++i;
                } else if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\n') {
                    i += 2;
                } else if (raw[i] == '\\' && i + 2 < raw.size() && raw[i + 1] == '\r' && raw[i + 2] == '\n') {
                    i += 3;
                } else {
                    break;
                }
            }
            if (i >= raw.size()) break;
            std::string tok;
            while (i < raw.size()) {
                char c = raw[i];
                if (c == '\\' && i + 1 < raw.size()) {
                    char next = raw[i + 1];
                    if (next == '\n') {
                        i += 2;
                        break;
                    }
                    if (next == '\r' && i + 2 < raw.size() && raw[i + 2] == '\n') {
                        i += 3;
                        break;
                    }
                    if (next == ' ' || next == '#' || next == ':' || next == '\\') {
                        tok.push_back(next);
                        i += 2;
                        continue;
                    }
                }
                if (c == '$' && i + 1 < raw.size() && raw[i + 1] == '$') {
                    tok.push_back('$');
                    i += 2;
                    continue;
                }
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n') break;
                tok.push_back(c);
                ++i;
            }
            if (!tok.empty()) out.push_back(std::move(tok));
        }
        sort_and_dedup_paths(out);
        return true;
    }

    static void collect_line_directive_files(std::string_view src, std::vector<std::string>& out) {
        size_t pos = 0;
        bool added = false;
        while (pos < src.size()) {
            size_t nl = src.find('\n', pos);
            std::string_view line = (nl == std::string_view::npos) ? src.substr(pos) : src.substr(pos, nl - pos);
            size_t i = 0;
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
            bool is_dir = false;
            if (i < line.size() && line[i] == '#') {
                ++i;
                is_dir = true;
            } else if (i + 1 < line.size() && line[i] == '%' && line[i + 1] == ':') {
                i += 2;
                is_dir = true;
            }
            if (is_dir) {
                while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
                bool matched_kind = false;
                if (line.substr(i).starts_with("line")) {
                    i += 4;
                    if (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
                        // Accept both numeric and macro-expanded #line arguments before "...".
                        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
                        size_t tok_start = i;
                        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '"') ++i;
                        matched_kind = (i > tok_start);
                    }
                } else if (i < line.size() && line[i] >= '0' && line[i] <= '9') {
                    // GCC linemarker: # <line> "file" [flags]
                    while (i < line.size() && line[i] >= '0' && line[i] <= '9') ++i;
                    matched_kind = (i < line.size() && (line[i] == ' ' || line[i] == '\t'));
                }
                if (matched_kind) {
                    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
                    if (i < line.size() && line[i] == '"') {
                        ++i;
                        std::string fname;
                        while (i < line.size() && line[i] != '"') {
                            if (line[i] == '\\' && i + 1 < line.size()) {
                                fname.push_back(line[i + 1]);
                                i += 2;
                            } else {
                                fname.push_back(line[i++]);
                            }
                        }
                        if (i < line.size() && line[i] == '"' && !fname.empty()) {
                            out.push_back(std::move(fname));
                            added = true;
                        }
                    }
                }
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 1;
        }
        if (added) sort_and_dedup_paths(out);
    }

    static void collect_header_line_directives(std::vector<std::string>& files,
                                               const std::string& src_path,
                                               const std::string& prelude_path) {
        size_t initial = std::min<size_t>(files.size(), 128);
        std::vector<std::string> extra;
        for (size_t i = 0; i < initial; ++i) {
            if (files[i] == src_path || files[i] == prelude_path) continue;
            std::string body, err;
            if (fs::read_file(files[i], body, err, 4 * 1024 * 1024)) {
                collect_line_directive_files(body, extra);
            }
        }
        if (!extra.empty()) {
            for (auto& f : extra) files.push_back(std::move(f));
            sort_and_dedup_paths(files);
        }
    }

    static void sort_and_dedup_paths(std::vector<std::string>& out) {
        std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
            if (a.size() != b.size()) return a.size() > b.size();
            return a < b;
        });
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }

    // Matches FTLC's recoverable UBSan reports against compiled source/header paths
    // so ordinary program stderr text is not miscounted, while preserving any text
    // written earlier on the same line.
    struct UbsanMatcher {
        static constexpr std::string_view kMarker = ": runtime error: ";
        const SourceMap& src;
        std::string cell_prefix;
        std::string prelude_path;
        const std::vector<std::string>& extra_files;
        bool have_deps = true;
        size_t max_path_len = 0;

        UbsanMatcher(const SourceMap& s,
                     const std::string& source_dir,
                     const std::string& key,
                     const std::vector<std::string>& deps,
                     bool deps_ok)
            : src(s),
              cell_prefix(source_dir + "/cell-" + key + "-"),
              prelude_path(source_dir + "/cm_prelude.hpp"),
              extra_files(deps),
              have_deps(deps_ok) {
            max_path_len = std::max(cell_prefix.size() + 64, prelude_path.size());
            for (const auto& f : extra_files) max_path_len = std::max(max_path_len, f.size());
        }

        struct Match {
            size_t start = 0;
            size_t row_colon = 0;
            size_t col_colon = 0;
            size_t marker_pos = 0;
            int64_t line_no = 0;
            bool is_cell = false;
        };

        static int64_t parse_num(std::string_view s) {
            if (s.empty() || s.size() > 10) return -1;
            int64_t n = 0;
            for (char c : s) {
                if (c < '0' || c > '9') return -1;
                n = n * 10 + (c - '0');
            }
            return n;
        }

        static bool is_digits(std::string_view s) {
            if (s.empty() || s.size() > 20) return false;
            for (char c : s) {
                if (c < '0' || c > '9') return false;
            }
            return true;
        }

        static bool is_cell_suffix(std::string_view s) {
            if (!s.ends_with(".cpp")) return false;
            s.remove_suffix(4);
            size_t dash = s.find('-');
            if (dash == std::string_view::npos) return false;
            return is_digits(s.substr(0, dash)) && is_digits(s.substr(dash + 1));
        }

        static bool has_non_ws(std::string_view s) {
            for (char c : s) {
                if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return true;
            }
            return false;
        }

        static bool is_known_ubsan_message(std::string_view msg) {
            static constexpr std::string_view kPrefixes[] = {
                "index ",
                "signed integer overflow",
                "division by zero",
                "division of ",
                "negation of ",
                "shift exponent ",
                "left shift of ",
                "load of ",
                "store to ",
                "member access within ",
                "reference binding to ",
                "null pointer ",
                "applying ",
                "pointer index expression ",
                "execution reached ",
                "variable length array ",
                "passing zero to ",
                "call to function ",
                "downcast of ",
                "member call on ",
                "constructor call on ",
            };
            for (auto p : kPrefixes) {
                if (msg.starts_with(p)) return true;
            }
            return msg.contains(" is outside the range of representable values of type ");
        }

        static size_t fallback_path_start(std::string_view before_row) {
            size_t st = before_row.size();
            size_t floor = before_row.size() > 256 ? before_row.size() - 256 : 0;
            while (st > floor) {
                unsigned char c = static_cast<unsigned char>(before_row[st - 1]);
                if (c <= 0x20 || c == 0x7F) break;
                --st;
            }
            return st;
        }

        bool find_next(std::string_view line, size_t from, Match& out) const {
            size_t pos = from;
            while (pos < line.size()) {
                size_t msg = line.find(kMarker, pos);
                if (msg == std::string_view::npos) return false;
                pos = msg + kMarker.size();
                if (msg == 0) continue;
                std::string_view rest = line.substr(pos);
                if (!has_non_ws(rest)) continue;
                size_t col = line.rfind(':', msg - 1);
                if (col == std::string_view::npos || col == 0) continue;
                size_t row = line.rfind(':', col - 1);
                if (row == std::string_view::npos || row == 0) continue;
                if (parse_num(line.substr(col + 1, msg - col - 1)) < 0) continue;
                int64_t ln = parse_num(line.substr(row + 1, col - row - 1));
                if (ln <= 0) continue;

                std::string_view before_row = line.substr(0, row);
                if (size_t cp = before_row.rfind(cell_prefix);
                    cp != std::string_view::npos && is_cell_suffix(before_row.substr(cp + cell_prefix.size()))) {
                    out = {cp, row, col, msg, ln, true};
                    return true;
                }
                if (before_row.ends_with(prelude_path)) {
                    out = {before_row.size() - prelude_path.size(), row, col, msg, ln, false};
                    return true;
                }
                for (const auto& f : extra_files) {
                    if (f.empty() || !before_row.ends_with(f)) continue;
                    out = {before_row.size() - f.size(), row, col, msg, ln, false};
                    return true;
                }
                // Match embedded virtual stdlib/runtime headers like <vector> when paired with a UBSan message.
                if (before_row.ends_with('>') && is_known_ubsan_message(rest)) {
                    size_t floor = before_row.size() > 64 ? before_row.size() - 64 : 0;
                    size_t lt = before_row.rfind('<');
                    if (lt != std::string_view::npos && lt >= floor && lt + 1 < before_row.size() - 1) {
                        std::string_view inner = before_row.substr(lt + 1, before_row.size() - lt - 2);
                        if (!inner.contains(':') && !inner.contains('\n')) {
                            out = {lt, row, col, msg, ln, false};
                            return true;
                        }
                    }
                }
                if (!have_deps) {
                    out = {fallback_path_start(before_row), row, col, msg, ln, false};
                    return true;
                }
            }
            return false;
        }

        std::string format_match(std::string_view line, const Match& m) const {
            std::string_view tail = fs::strip_eol(line);
            if (m.is_cell) {
                std::string mapped = src.path;
                int64_t ln = m.line_no;
                src.map(mapped, ln);
                std::string out = mapped + ":" + std::to_string(ln);
                out.append(tail.substr(m.col_colon));
                return out;
            }
            return std::string(tail.substr(m.start));
        }

        std::string rewrite_text(std::string_view text) const {
            if (!text.contains(kMarker)) return std::string(text);
            std::string result;
            result.reserve(text.size());
            while (!text.empty()) {
                size_t end = text.find('\n');
                std::string_view line = text.substr(0, end == std::string_view::npos ? text.size() : end + 1);
                text.remove_prefix(line.size());
                size_t emit_from = 0;
                size_t search_from = 0;
                Match m;
                while (find_next(line, search_from, m)) {
                    if (m.is_cell && m.start >= emit_from) {
                        result.append(line.substr(emit_from, m.start - emit_from));
                        std::string mapped = src.path;
                        int64_t ln = m.line_no;
                        src.map(mapped, ln);
                        result += mapped + ":" + std::to_string(ln);
                        emit_from = m.col_colon;
                    }
                    search_from = m.marker_pos + kMarker.size();
                }
                result.append(line.substr(emit_from));
            }
            return result;
        }
    };

    // Scans raw runtime stderr chunks before proc::run capture truncation.
    class UbsanTracker {
    public:
        UbsanTracker(const UbsanMatcher& matcher, size_t capture_limit)
            : matcher_(matcher),
              capture_limit_(capture_limit),
              tail_keep_(std::max<size_t>(matcher.max_path_len + 512, 4096)),
              max_buf_(tail_keep_ * 2 + 4096) {}

        static void on_chunk_trampoline(void* ctx, std::string_view chunk) {
            static_cast<UbsanTracker*>(ctx)->feed(chunk);
        }

        void feed(std::string_view chunk) {
            size_t pos = 0;
            while (pos < chunk.size()) {
                size_t nl = chunk.find('\n', pos);
                if (nl == std::string_view::npos) {
                    append_segment(chunk.substr(pos));
                    break;
                }
                append_segment(chunk.substr(pos, nl - pos));
                flush_line();
                stream_pos_ += 1;
                buf_start_pos_ = stream_pos_;
                pos = nl + 1;
            }
        }

        void finish() {
            if (!line_buf_.empty()) flush_line();
        }

        int64_t total_count() const { return total_count_; }
        int64_t dropped_count() const { return dropped_count_; }
        const std::string& dropped_preview() const { return dropped_preview_; }

    private:
        const UbsanMatcher& matcher_;
        size_t capture_limit_ = 0;
        size_t tail_keep_ = 4096;
        size_t max_buf_ = 16384;
        uint64_t stream_pos_ = 0;
        uint64_t buf_start_pos_ = 0;
        std::string line_buf_;
        int64_t total_count_ = 0;
        int64_t dropped_count_ = 0;
        std::string dropped_preview_;

        void record_match(std::string_view line, const UbsanMatcher::Match& m, bool dropped) {
            ++total_count_;
            if (dropped) {
                ++dropped_count_;
                if (dropped_preview_.size() < 2048) {
                    std::string formatted = fs::clean_terminal_output(matcher_.format_match(line, m));
                    json::repair_utf8(formatted);
                    if (formatted.size() > 512) {
                        size_t cut = 512;
                        while (cut > 0 && (static_cast<unsigned char>(formatted[cut]) & 0xC0) == 0x80) --cut;
                        formatted.resize(cut);
                    }
                    if (!dropped_preview_.empty()) dropped_preview_.push_back('\n');
                    dropped_preview_ += formatted;
                }
            }
        }

        void append_segment(std::string_view seg) {
            while (!seg.empty()) {
                size_t room = max_buf_ > line_buf_.size() ? max_buf_ - line_buf_.size() : 0;
                if (room == 0) {
                    trim_overlong_line();
                    room = max_buf_ - line_buf_.size();
                }
                size_t take = std::min(seg.size(), room);
                line_buf_.append(seg.data(), take);
                stream_pos_ += take;
                seg.remove_prefix(take);
            }
        }

        void trim_overlong_line() {
            size_t cut = line_buf_.size() - tail_keep_;
            if (std::string_view(line_buf_).contains(UbsanMatcher::kMarker)) {
                size_t search_from = 0;
                UbsanMatcher::Match m;
                while (matcher_.find_next(line_buf_, search_from, m)) {
                    if (m.start >= cut) break;
                    size_t marker_end = m.marker_pos + UbsanMatcher::kMarker.size();
                    size_t snippet_end = std::min(line_buf_.size(), marker_end + 256);
                    bool dropped = (buf_start_pos_ + snippet_end > capture_limit_);
                    record_match(std::string_view(line_buf_).substr(0, snippet_end), m, dropped);
                    cut = std::max(cut, std::min(line_buf_.size(), marker_end));
                    search_from = marker_end;
                }
            }
            line_buf_.erase(0, cut);
            buf_start_pos_ += cut;
        }

        void flush_line() {
            size_t search_from = 0;
            UbsanMatcher::Match m;
            bool line_dropped = (buf_start_pos_ + line_buf_.size() > capture_limit_);
            while (matcher_.find_next(line_buf_, search_from, m)) {
                record_match(line_buf_, m, line_dropped);
                search_from = m.marker_pos + UbsanMatcher::kMarker.size();
            }
            line_buf_.clear();
        }
    };

    static void parse_diagnostics(const std::string& raw_err, const SourceMap& src, EvalResponse& resp) {
        size_t pos = 0;
        std::string non_json;
        while (pos < raw_err.size()) {
            size_t nl = raw_err.find('\n', pos);
            std::string_view line = (nl == std::string::npos) ? std::string_view(raw_err).substr(pos)
                                                              : std::string_view(raw_err).substr(pos, nl - pos);
            if (!line.empty() && line.front() == '{') {
                json::Value dv;
                std::string jerr;
                if (json::parse(line, dv, jerr) && dv.is_object()) {
                    if (dv.str_or("kind") == "fix_summary") {
                        // Skip summary noise unless needed.
                    } else {
                        Diagnostic d;
                        d.severity = std::string(dv.str_or("severity", "error"));
                        d.file = std::string(dv.str_or("file"));
                        d.line = dv.int_or("line");
                        d.col = dv.int_or("col");
                        src.map(d.file, d.line);
                        d.message = std::string(dv.str_or("message"));
                        d.label = std::string(dv.str_or("label"));
                        d.read_details(dv);
                        for (auto& note : d.notes) src.map(note);
                        for (auto& fix : d.fixes) src.map(fix);
                        resp.diagnostics.push_back(std::move(d));
                    }
                } else {
                    non_json.append(line);
                    non_json.push_back('\n');
                }
            } else if (!line.empty()) {
                non_json.append(line);
                non_json.push_back('\n');
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        if (!non_json.empty()) {
            resp.stderr_text += fs::clean_terminal_output(non_json);
        }
    }

    // Strict total output budget across diagnostics, stdout, stderr, and error text.
    void apply_state_and_budget(EvalResponse& resp, SessionState& state) {
        StateDelta delta = state.take_delta();
        resp.state_set = std::move(delta.set_keys);
        resp.state_del = std::move(delta.del_keys);
        resp.state_total = state.kv_count();

        auto& batch = tools_.artifacts();
        auto spill = [&](std::string_view tag, std::string_view text) {
            if (text.empty()) return std::string{};
            auto path = fs::spill_artifact(tools_.artifact_dir(), batch, tag, text,
                                           cfg_.max_artifacts, cfg_.max_artifact_total_bytes);
            if (!path.empty()) resp.artifacts.push_back(path);
            return path;
        };

        // Size what the user sees, not the JSON serialization of each fixit.
        size_t remaining = resp.text_limit - resp.format_footer().size();
        if (!resp.stdout_text.empty()) remaining -= 1;
        if (!resp.stderr_text.empty()) remaining -= 10;
        if (!resp.error.empty()) remaining -= 9;
        auto& ds = resp.diagnostics;
        size_t diag_budget = remaining;
        if (!resp.stdout_text.empty() || !resp.stderr_text.empty() || !resp.error.empty())
            diag_budget /= 2;
        size_t diag_bytes = 0;
        for (const auto& d : ds) diag_bytes += d.render().size();
        if (ds.size() > 25 || diag_bytes > diag_budget) {
            std::string report;
            for (const auto& d : ds) report += json::dump(d.to_json()) + "\n";
            auto path = spill("diagnostics", report);
            std::stable_partition(ds.begin(), ds.end(), [](const Diagnostic& d) {
                return d.severity == "error" || d.severity == "fatal";
            });

            // Fix path format once from worst-case label length so omission_note(n) is
            // monotonic in n and final note size never exceeds the reserved budget.
            std::string path_suffix;
            if (!path.empty()) {
                size_t max_label_len = std::max<size_t>(15, std::to_string(ds.size()).size() + 25);
                if (max_label_len + path.size() + 64 <= diag_budget)
                    path_suffix = " [" + path + "]";
                else if (max_label_len + 90 <= diag_budget)
                    path_suffix = " [" + path.substr(path.rfind('/') + 1) + "]";
            }
            auto omission_note = [&](size_t n) {
                Diagnostic note;
                note.severity = "note";
                if (n) note.message = std::to_string(n) + " more diagnostics omitted";
                if (!path_suffix.empty()) {
                    std::string label = note.message.empty() ? "full diagnostic" : note.message;
                    note.message = label + path_suffix;
                }
                return note;
            };
            const auto reserved_max = omission_note(ds.size());
            const auto reserved_zero = omission_note(0);
            size_t reserve = std::max(
                reserved_max.message.empty() ? size_t{0} : reserved_max.render().size(),
                reserved_zero.message.empty() ? size_t{0} : reserved_zero.render().size());
            size_t room = diag_budget > reserve ? diag_budget - reserve : 0;
            size_t limit = std::min<size_t>(ds.size(), 25);

            size_t full_keep = 0;
            size_t full_bytes = 0;
            while (full_keep < limit) {
                size_t len = ds[full_keep].render().size();
                if (full_bytes + len > room) break;
                full_bytes += len;
                ++full_keep;
            }

            size_t count = ds.size();
            size_t keep = full_keep;
            diag_bytes = full_bytes;

            if (full_keep < limit) {
                struct SavedDetails {
                    std::string help;
                    std::vector<json::Value> notes;
                };
                std::vector<SavedDetails> saved(limit);
                for (size_t i = 0; i < limit; ++i) {
                    saved[i].help = std::move(ds[i].help);
                    saved[i].notes = std::move(ds[i].notes);
                    ds[i].help.clear();
                    ds[i].notes.clear();
                }
                size_t stripped_keep = 0;
                size_t stripped_bytes = 0;
                while (stripped_keep < limit) {
                    size_t len = ds[stripped_keep].render().size();
                    if (stripped_bytes + len > room) break;
                    stripped_bytes += len;
                    ++stripped_keep;
                }
                if (stripped_keep > 0) {
                    keep = stripped_keep;
                    diag_bytes = stripped_bytes;
                    for (size_t i = 0; i < keep; ++i) {
                        if (!saved[i].help.empty()) {
                            size_t before_sz = ds[i].render().size();
                            ds[i].help = std::move(saved[i].help);
                            size_t after_sz = ds[i].render().size();
                            if (diag_bytes + (after_sz - before_sz) <= room) {
                                diag_bytes += (after_sz - before_sz);
                            } else {
                                ds[i].help.clear();
                            }
                        }
                        for (auto& n : saved[i].notes) {
                            size_t before_sz = ds[i].render().size();
                            ds[i].notes.push_back(std::move(n));
                            size_t after_sz = ds[i].render().size();
                            if (diag_bytes + (after_sz - before_sz) <= room) {
                                diag_bytes += (after_sz - before_sz);
                            } else {
                                ds[i].notes.pop_back();
                                break;
                            }
                        }
                    }
                } else {
                    keep = 0;
                }
            }

            if (!keep) {
                auto& first = ds.front();
                first.notes.clear();
                first.help.clear();
                size_t target_room = room;
                if (ds.size() > 1) {
                    size_t next_len = ds[1].render().size();
                    if (next_len < room / 2) target_room = room - next_len;
                }
                auto try_truncate = [&](Diagnostic& d, size_t budget_here) -> bool {
                    std::string orig_msg = d.message;
                    json::repair_utf8(orig_msg);
                    d.message = "[truncated]";
                    size_t overhead = d.render().size();
                    if (overhead > budget_here) {
                        d.message = std::move(orig_msg);
                        return false;
                    }
                    size_t omitted = 0;
                    d.message = fs::truncate_head_tail(orig_msg, budget_here - overhead, omitted) + "[truncated]";
                    return true;
                };
                if (!try_truncate(first, target_room)) {
                    // Strip secondary metadata first so the primary fixit survives tight budgets.
                    first.label.clear();
                    first.flag.clear();
                    if (first.fixes.size() > 1) first.fixes.resize(1);
                    if (!try_truncate(first, target_room)) {
                        first.fixit.clear();
                        first.fix_applies = false;
                        first.fixes.clear();
                        std::string msg = std::move(first.message);
                        json::repair_utf8(msg);
                        first.message = "[truncated]";
                        size_t overhead = first.render().size();
                        size_t omitted = 0;
                        if (target_room > overhead)
                            first.message = fs::truncate_head_tail(msg, target_room - overhead, omitted) + first.message;
                    }
                }
                diag_bytes = first.render().size();
                keep = 1;
                while (keep < limit) {
                    size_t len = ds[keep].render().size();
                    if (diag_bytes + len > room) break;
                    diag_bytes += len;
                    ++keep;
                }
            }
            ds.resize(keep);
            auto note = omission_note(count - keep);
            if (!note.message.empty()) {
                diag_bytes += note.render().size();
                ds.push_back(std::move(note));
            }
        }
        remaining -= std::min(remaining, diag_bytes);

        // Reserve storage for stderr before stdout. Size the preview after
        // UTF-8 repair, but always spill the original captured bytes.
        auto cap_field = [&](std::string& field, std::string_view tag, size_t budget,
                             size_t storage, size_t& lost) {
            if (field.size() <= budget) {
                std::string clean = field;
                json::repair_utf8(clean);
                if (clean.size() <= budget) {
                    field = std::move(clean);
                    return;
                }
            }
            size_t saved = std::min(storage, field.size());
            auto path = spill(tag, std::string_view(field).substr(0, saved));
            if (path.empty()) saved = 0;
            std::string trailer;
            if (saved) {
                trailer = (lost || saved < field.size()) ? "\n[partial " : "\n[full ";
                trailer += std::string(tag) + ": " + path + "]";
            } else {
                trailer = "\n[truncated: no artifact]";
            }
            if (trailer.size() > budget && saved)
                trailer = "\n[" + path.substr(path.rfind('/') + 1) + "]";
            if (trailer.size() > budget) trailer = "[truncated]";
            if (trailer.size() > budget) trailer.clear();
            size_t room = budget - trailer.size();
            size_t omitted = 0;
            std::string_view visible(field);
            if (saved < field.size()) visible.remove_prefix(saved);
            auto preview = fs::truncate_head_tail(visible, room, omitted);
            json::repair_utf8(preview);
            if (preview.size() > room) {
                auto utf8_repaired_step = [](std::string_view s, size_t pos, size_t& rep_len) -> size_t {
                    unsigned char c = static_cast<unsigned char>(s[pos]);
                    if (c < 0x80) { rep_len = 1; return 1; }
                    if (size_t w = json::utf8_width(s, pos)) { rep_len = w; return w; }
                    rep_len = 3;
                    return 1;
                };
                if (room < 96) {
                    std::string out;
                    size_t pos = 0;
                    while (pos < visible.size()) {
                        size_t rl = 0;
                        size_t raw = utf8_repaired_step(visible, pos, rl);
                        if (out.size() + rl > room) break;
                        if (rl == 3 && raw == 1) out += "\xEF\xBF\xBD";
                        else out.append(visible.data() + pos, raw);
                        pos += raw;
                    }
                    omitted = visible.size() - pos;
                    preview = std::move(out);
                } else {
                    constexpr size_t kMarkerReserve = 48;
                    size_t content_budget = room - kMarkerReserve;
                    size_t tail_budget = std::min<size_t>(content_budget / 3, 4096);
                    size_t head_budget = content_budget - tail_budget;
                    std::string head;
                    size_t hpos = 0;
                    while (hpos < visible.size()) {
                        size_t rl = 0;
                        size_t raw = utf8_repaired_step(visible, hpos, rl);
                        if (head.size() + rl > head_budget) break;
                        if (rl == 3 && raw == 1) head += "\xEF\xBF\xBD";
                        else head.append(visible.data() + hpos, raw);
                        hpos += raw;
                    }
                    size_t tail_scan_start = visible.size() > hpos + tail_budget ? visible.size() - tail_budget : hpos;
                    std::string tail_rep;
                    std::vector<std::pair<size_t, size_t>> tok_offsets;
                    for (size_t p = tail_scan_start; p < visible.size();) {
                        tok_offsets.emplace_back(p, tail_rep.size());
                        size_t rl = 0;
                        size_t raw = utf8_repaired_step(visible, p, rl);
                        if (rl == 3 && raw == 1) tail_rep += "\xEF\xBF\xBD";
                        else tail_rep.append(visible.data() + p, raw);
                        p += raw;
                    }
                    size_t t_raw = visible.size();
                    size_t t_rep = tail_rep.size();
                    for (auto it = tok_offsets.rbegin(); it != tok_offsets.rend(); ++it) {
                        if (tail_rep.size() - it->second > tail_budget) break;
                        t_raw = it->first;
                        t_rep = it->second;
                    }
                    omitted = t_raw > hpos ? t_raw - hpos : 0;
                    if (omitted == 0) {
                        preview = head + tail_rep.substr(t_rep);
                    } else {
                        preview = head + "\n... [" + std::to_string(omitted) + " bytes omitted] ...\n" +
                                  tail_rep.substr(t_rep);
                    }
                }
            }
            if (saved < field.size()) lost += omitted;
            field = std::move(preview) + trailer;
        };

        auto available = [&]() {
            return batch.paths.size() >= cfg_.max_artifacts ? size_t{0} :
                   cfg_.max_artifact_total_bytes - batch.bytes;
        };
        size_t error_lost = 0;
        cap_field(resp.error, "error", remaining / 4, available(), error_lost);
        remaining -= resp.error.size();
        // Leave space for the loss counts even if both captures fit individually or artifact count is near max.
        if (resp.stdout_text.size() + resp.stderr_text.size() > available() ||
            batch.paths.size() + 2 > cfg_.max_artifacts) {
            remaining -= std::min(remaining, size_t{48});
        }
        size_t err_budget = resp.stderr_text.empty() ? 0 : remaining / 3;
        size_t reserve = resp.stderr_text.size();
        if (reserve <= err_budget) {
            auto clean = resp.stderr_text;
            json::repair_utf8(clean);
            if (clean.size() <= err_budget) {
                err_budget = clean.size();
                reserve = 0;
            }
        }
        size_t storage = available();
        if (reserve && batch.paths.size() + 1 >= cfg_.max_artifacts) storage = 0;
        cap_field(resp.stdout_text, "stdout", remaining - err_budget,
                  storage - std::min(storage, reserve), resp.dropped_out);
        cap_field(resp.stderr_text, "stderr", remaining - resp.stdout_text.size(),
                  available(), resp.dropped_err);
    }

    static void finalize_total(EvalResponse& resp, std::chrono::steady_clock::time_point t0) {
        resp.total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    }
};

}  // namespace cm
