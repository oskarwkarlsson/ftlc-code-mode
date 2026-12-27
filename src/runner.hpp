#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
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

    json::Value to_json() const {
        json::Value o = json::Value::object();
        o.set("severity", severity);
        if (!file.empty()) o.set("file", file);
        o.set("line", line);
        o.set("col", col);
        o.set("message", message);
        if (!label.empty()) o.set("label", label);
        if (!fixit.empty()) o.set("fixit", fixit);
        if (fix_applies) o.set("fix_applies", true);
        return o;
    }
};

struct EvalRequest {
    std::string code;
    std::string session = "default";
    std::string opt;         // "", "0", "1", "2", "3", "s"
    int64_t timeout_ms = 0;  // 0 = config default
    bool reset = false;
    bool diff_opt = false;
    bool cache = true;
    bool extra_check = false;  // -Wall
    bool ubsan = false;        // -fsanitize=undefined
    std::vector<std::string> args;
};

struct EvalResponse {
    bool ok = false;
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

    json::Value to_json() const {
        json::Value o = json::Value::object();
        o.set("ok", ok);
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
        if (!diagnostics.empty()) {
            for (const auto& d : diagnostics) {
                if (!d.file.empty() && d.line > 0) {
                    out += d.file + ":" + std::to_string(d.line) + ":" + std::to_string(d.col) + ": ";
                } else if (d.line > 0) {
                    out += "line " + std::to_string(d.line) + ":" + std::to_string(d.col) + ": ";
                }
                out += d.severity + ": " + d.message;
                if (!d.label.empty()) out += " (" + d.label + ")";
                if (!d.fixit.empty()) out += " [fix: " + d.fixit + "]";
                out.push_back('\n');
            }
        }
        if (!error.empty()) {
            out += "[error] " + error + "\n";
        }
        // Single compact status footer with delta-only state info.
        out += "[";
        if (timed_out) out += "timeout";
        else if (compile_failed) out += "compile-err";
        else if (diff_opt_mismatch) out += "diff-opt-mismatch";
        else if (ok) out += "ok";
        else out += "exit " + std::to_string(exit_code);
        out += " | -O" + opt + " ";
        if (cache_hit) out += "hit ";
        else out += "compile " + std::to_string(compile_ms) + "ms ";
        out += "run " + std::to_string(run_ms) + "ms";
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
        if (bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            err = std::string("bind loopback failed: ") + std::strerror(errno);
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
        if (wake_pipe_[1] >= 0) {
            char b = 1;
            (void)!write(wake_pipe_[1], &b, 1);
        }
        if (accept_thread_.joinable()) accept_thread_.join();
        for (auto& t : client_threads_) {
            if (t.joinable()) t.join();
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
    const ToolHost& tools_;
    SessionState* state_;
    std::string sock_path_;
    int listen_fd_ = -1;
    int wake_pipe_[2] = {-1, -1};
    std::atomic<bool> running_{false};
    std::thread accept_thread_;
    std::vector<std::thread> client_threads_;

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
                for (;;) {
                    int cfd = accept(listen_fd_, nullptr, nullptr);
                    if (cfd < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        break;
                    }
                    // Ensure client fd is blocking with close-on-exec.
                    int fl = fcntl(cfd, F_GETFL, 0);
                    if (fl >= 0) (void)fcntl(cfd, F_SETFL, fl & ~O_NONBLOCK);
                    (void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
                    client_threads_.emplace_back([this, cfd] { handle_client(cfd); });
                }
            }
        }
    }

    void handle_client(int cfd) {
        std::string buf;
        char chunk[8192];
        for (;;) {
            size_t nl = buf.find('\n');
            if (nl != std::string::npos) {
                std::string line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                json::Value req;
                std::string err;
                json::Value resp;
                if (!json::parse(line, req, err) || !req.is_object()) {
                    resp = json::Value::object();
                    resp.set("ok", false);
                    resp.set("error", "invalid RPC JSON: " + err);
                } else {
                    std::string_view tool = req.str_or("tool");
                    const json::Value* args = req.get("args");
                    json::Value empty = json::Value::object();
                    resp = tools_.call(tool, (args && args->is_object()) ? *args : empty, state_);
                }
                std::string wire = json::dump(resp);
                wire.push_back('\n');
                size_t off = 0;
                while (off < wire.size()) {
                    ssize_t n = send(cfd, wire.data() + off, wire.size() - off, MSG_NOSIGNAL);
                    if (n <= 0) {
                        close(cfd);
                        return;
                    }
                    off += static_cast<size_t>(n);
                }
                continue;
            }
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
                if (n <= 0) break;
                buf.append(chunk, static_cast<size_t>(n));
            }
        }
        close(cfd);
    }
};

class EvalEngine {
public:
    explicit EvalEngine(Config cfg) : cfg_(std::move(cfg)), tools_(cfg_) {
        fs::mkdir_p(cfg_.runtime_dir);
        fs::mkdir_p(cfg_.cache_dir);
        prelude_path_ = cfg_.runtime_dir + "/cm_prelude.hpp";
        prelude_hash_ = ftl::sha256_hex(kPreludeHeader);
        std::string existing, err;
        if (!fs::read_file(prelude_path_, existing, err) || existing != kPreludeHeader) {
            fs::write_atomic(prelude_path_, kPreludeHeader, err);
        }
        // Query FTLC version once for build cache keying.
        auto vr = proc::run({cfg_.ftlc_bin, "--version"}, cfg_.workspace, filter_env(cfg_.allow_env), 5000);
        ftlc_version_ = vr.ok() ? std::string(fs::strip_eol(vr.out)) : "ftlc-unknown";
    }

    const Config& config() const { return cfg_; }
    const std::string& ftlc_version() const { return ftlc_version_; }

    json::Value status() {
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
        auto it = sessions_.find(name);
        if (it != sessions_.end()) it->second.clear();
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

    EvalResponse eval(const EvalRequest& req) {
        auto total_t0 = std::chrono::steady_clock::now();
        EvalResponse resp;
        resp.session = req.session.empty() ? "default" : req.session;
        resp.opt = normalize_opt(req.opt.empty() ? cfg_.default_opt : req.opt);
        int64_t timeout_ms = req.timeout_ms > 0 ? req.timeout_ms : cfg_.timeout_ms;

        SessionState& state = get_session(resp.session);
        if (req.reset) state.clear();
        (void)state.take_delta();  // clear stale deltas before this run

        std::string defs = state.defs();
        resp.defs_bytes = defs.size();

        int user_line_offset = 0;
        std::string src = wrap_cell(req.code, defs, user_line_offset);

        std::string key_input = ftlc_version_ + "\n" + resp.opt + "\n" +
                                (req.extra_check ? "W" : "") + (req.ubsan ? "U" : "") + "\n" +
                                prelude_hash_ + "\n" + src;
        std::string key = ftl::sha256_hex(key_input).substr(0, 24);
        std::string src_path = cfg_.runtime_dir + "/cell-" + key + ".cpp";
        std::string bin_path = cfg_.cache_dir + "/cell-" + key;

        bool use_cache = req.cache && cfg_.cache_enabled && !req.diff_opt;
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
                resp.error = env_err;
                finalize_total(resp, total_t0);
                return resp;
            }
            auto envp = filter_env(cfg_.allow_env, {
                {"CM_SOCK", sock_path},
                {"CM_WORKSPACE", cfg_.workspace},
                {"FTLC_DIFF_TIMEOUT", std::to_string(std::max<int64_t>(1, timeout_ms / 1000))},
            });
            std::vector<std::string> argv = {
                cfg_.ftlc_bin, "--diff-opt", "--diagnostics-format=json",
                "-O" + resp.opt, "-I", cfg_.runtime_dir, src_path,
            };
            for (const auto& a : req.args) argv.push_back(a);
            auto dr = proc::run(argv, cfg_.workspace, envp, timeout_ms * 2 + 5000);
            lb.stop();
            unlink(src_path.c_str());
            resp.run_ms = dr.elapsed_ms;
            resp.exit_code = dr.exit_code;
            resp.timed_out = dr.timed_out;
            parse_diagnostics(dr.err, src_path, user_line_offset, resp);
            resp.stdout_text = fs::clean_terminal_output(dr.out);
            if (dr.exit_code != 0) {
                resp.diff_opt_mismatch = dr.err.contains("differs");
                if (!resp.diff_opt_mismatch && !resp.diagnostics.empty()) resp.compile_failed = true;
            }
            resp.ok = dr.ok();
            apply_state_and_budget(resp, state);
            finalize_total(resp, total_t0);
            return resp;
        }

        bool have_bin = false;
        if (use_cache && access(bin_path.c_str(), X_OK) == 0) {
            resp.cache_hit = true;
            have_bin = true;
            (void)utimensat(AT_FDCWD, bin_path.c_str(), nullptr, 0);
        }

        if (!have_bin) {
            auto comp_t0 = std::chrono::steady_clock::now();
            if (!fs::write_atomic(src_path, src, env_err)) {
                resp.error = env_err;
                finalize_total(resp, total_t0);
                return resp;
            }
            std::string tmp_bin = bin_path + ".tmp." + std::to_string(getpid()) + "." + std::to_string(++sock_seq_);
            std::vector<std::string> argv = {
                cfg_.ftlc_bin,
                "-O" + resp.opt,
                "--diagnostics-format=json",
                "-I", cfg_.runtime_dir,
            };
            if (req.extra_check) argv.push_back("-Wall");
            if (req.ubsan) argv.push_back("-fsanitize=undefined");
            argv.push_back("-o");
            argv.push_back(tmp_bin);
            argv.push_back(src_path);

            auto envp = filter_env(cfg_.allow_env);
            auto cr = proc::run(argv, cfg_.workspace, envp, std::max<int64_t>(timeout_ms, 60000));
            unlink(src_path.c_str());
            resp.compile_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - comp_t0)
                                  .count();
            parse_diagnostics(cr.err, src_path, user_line_offset, resp);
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
            if (use_cache) {
                if (rename(tmp_bin.c_str(), bin_path.c_str()) != 0) {
                    bin_path = tmp_bin;
                } else {
                    fs::evict_artifacts(cfg_.cache_dir, cfg_.max_cache_files, cfg_.max_cache_bytes);
                }
            } else {
                bin_path = tmp_bin;
            }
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
        });
        std::vector<std::string> run_argv;
        run_argv.push_back(bin_path);
        for (const auto& a : req.args) run_argv.push_back(a);

        auto rr = proc::run(run_argv, cfg_.workspace, envp, timeout_ms);
        lb.stop();
        if (!use_cache) unlink(bin_path.c_str());

        resp.run_ms = rr.elapsed_ms;
        resp.exit_code = rr.exit_code;
        resp.timed_out = rr.timed_out;
        resp.ok = rr.ok();
        resp.stdout_text = fs::clean_terminal_output(rr.out);
        resp.stderr_text = fs::clean_terminal_output(rr.err);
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
    std::string prelude_path_;
    std::string prelude_hash_;
    std::string ftlc_version_;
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

    // Detects if user code already defines a top-level main() function (ignoring strings/comments).
    static bool has_main_function(std::string_view code) {
        int brace = 0;
        size_t i = 0;
        while (i < code.size()) {
            char c = code[i];
            if (c == '/' && i + 1 < code.size() && code[i + 1] == '/') {
                i += 2;
                while (i < code.size() && code[i] != '\n') ++i;
                continue;
            }
            if (c == '/' && i + 1 < code.size() && code[i + 1] == '*') {
                i += 2;
                while (i + 1 < code.size() && !(code[i] == '*' && code[i + 1] == '/')) ++i;
                i += 2;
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
                continue;
            }
            if (c == '{') {
                ++brace;
                ++i;
                continue;
            }
            if (c == '}') {
                if (brace > 0) --brace;
                ++i;
                continue;
            }
            if (brace == 0 && (std::isalpha(static_cast<unsigned char>(c)) || c == '_')) {
                size_t st = i;
                while (i < code.size() && (std::isalnum(static_cast<unsigned char>(code[i])) || code[i] == '_')) ++i;
                std::string_view ident = code.substr(st, i - st);
                if (ident == "main") {
                    size_t j = i;
                    while (j < code.size() && (code[j] == ' ' || code[j] == '\t' || code[j] == '\n' || code[j] == '\r')) ++j;
                    if (j < code.size() && code[j] == '(') return true;
                }
                continue;
            }
            ++i;
        }
        return false;
    }

    static std::string wrap_cell(const std::string& code, const std::string& defs, int& line_offset_out) {
        std::string header = "#include \"cm_prelude.hpp\"\n";
        if (!defs.empty()) {
            header += defs;
            if (header.back() != '\n') header.push_back('\n');
        }
        if (has_main_function(code)) {
            line_offset_out = count_newlines(header);
            return header + code + "\n";
        }
        // Hoist leading #include / #define / #pragma / using lines out of main().
        std::string top;
        std::string body;
        size_t pos = 0;
        bool in_top = true;
        while (pos < code.size()) {
            size_t nl = code.find('\n', pos);
            std::string_view line = (nl == std::string::npos) ? std::string_view(code).substr(pos)
                                                              : std::string_view(code).substr(pos, nl - pos + 1);
            size_t ws = 0;
            while (ws < line.size() && (line[ws] == ' ' || line[ws] == '\t')) ++ws;
            std::string_view trimmed = line.substr(ws);
            if (in_top && (trimmed.starts_with("#include") || trimmed.starts_with("#pragma") ||
                           trimmed.starts_with("#define") || trimmed.starts_with("using namespace ") ||
                           trimmed.empty() || trimmed == "\n" || trimmed == "\r\n")) {
                top.append(line);
            } else {
                in_top = false;
                body.append(line);
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        std::string prefix = header + top + "int main(int argc, char** argv) {\n(void)argc; (void)argv;\n";
        // Approximate line offset so single-body cells map cleanly to cell line 1.
        line_offset_out = count_newlines(prefix) - count_newlines(top);
        return prefix + body + "\nreturn 0;\n}\n";
    }

    static void parse_diagnostics(const std::string& raw_err,
                                  const std::string& src_path,
                                  int line_offset,
                                  EvalResponse& resp) {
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
                        std::string f(dv.str_or("file"));
                        int64_t ln = dv.int_or("line");
                        d.col = dv.int_or("col");
                        if (f == src_path) {
                            d.file = "cell";
                            d.line = std::max<int64_t>(1, ln - line_offset);
                        } else {
                            d.file = f;
                            d.line = ln;
                        }
                        d.message = std::string(dv.str_or("message"));
                        d.label = std::string(dv.str_or("label"));
                        if (const auto* fx = dv.get("fixits"); fx && fx->is_array() && !fx->arr.empty()) {
                            const auto& first = fx->arr[0];
                            d.fixit = std::string(first.str_or("text"));
                            d.fix_applies = first.bool_or("applies");
                        }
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

    // Single TOTAL output budget across stdout, stderr, and error text.
    void apply_state_and_budget(EvalResponse& resp, SessionState& state) {
        StateDelta delta = state.take_delta();
        resp.state_set = std::move(delta.set_keys);
        resp.state_del = std::move(delta.del_keys);
        resp.state_total = state.kv_count();

        size_t total_limit = cfg_.max_output_bytes;
        size_t diag_bytes = 0;
        for (const auto& d : resp.diagnostics) diag_bytes += d.message.size() + d.fixit.size() + 32;
        size_t remaining = (diag_bytes < total_limit) ? (total_limit - diag_bytes) : (total_limit / 4);

        auto cap_field = [&](std::string& field, std::string_view tag, size_t budget) {
            if (field.size() <= budget) return;
            std::string art = fs::spill_artifact(
                tools_.artifact_dir(), tag, field, cfg_.max_artifacts, cfg_.max_artifact_total_bytes);
            size_t omitted = 0;
            field = fs::truncate_head_tail(field, budget, omitted);
            if (!art.empty()) {
                resp.artifacts.push_back(art);
                field += "\n[full " + std::string(tag) + ": " + art + "]";
            }
        };

        size_t out_budget = resp.stderr_text.empty() ? remaining : (remaining * 2) / 3;
        size_t err_budget = remaining > out_budget ? remaining - out_budget : remaining / 3;
        if (resp.stdout_text.size() <= out_budget && resp.stderr_text.size() > err_budget) {
            // Reclaim unused stdout budget for stderr.
            err_budget = remaining - resp.stdout_text.size();
        } else if (resp.stderr_text.size() <= err_budget && resp.stdout_text.size() > out_budget) {
            out_budget = remaining - resp.stderr_text.size();
        }

        cap_field(resp.stdout_text, "stdout", out_budget);
        cap_field(resp.stderr_text, "stderr", err_budget);
        if (resp.error.size() > 2048) {
            cap_field(resp.error, "error", 2048);
        }
        if (resp.diagnostics.size() > 25) {
            size_t dropped = resp.diagnostics.size() - 25;
            resp.diagnostics.resize(25);
            Diagnostic more;
            more.severity = "note";
            more.message = std::to_string(dropped) + " more diagnostics omitted";
            resp.diagnostics.push_back(std::move(more));
        }
    }

    static void finalize_total(EvalResponse& resp, std::chrono::steady_clock::time_point t0) {
        resp.total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    }
};

}  // namespace cm
