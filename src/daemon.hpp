#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "fs_util.hpp"
#include "json.hpp"
#include "runner.hpp"

namespace cm::daemon {

inline volatile sig_atomic_t g_stop_signal = 0;
inline std::atomic<bool> g_stop_flag{false};
inline int g_sig_pipe[2] = {-1, -1};

inline void handle_stop_signal(int sig) {
    g_stop_signal = sig;
    g_stop_flag.store(true, std::memory_order_relaxed);
    if (g_sig_pipe[1] >= 0) {
        char b = 1;
        (void)!write(g_sig_pipe[1], &b, 1);
    }
}

inline void install_signal_handlers() {
    if (pipe2(g_sig_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        g_sig_pipe[0] = g_sig_pipe[1] = -1;
    }
    struct sigaction sa {};
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)sigaction(SIGINT, &sa, nullptr);
    (void)sigaction(SIGTERM, &sa, nullptr);
}

inline void close_sig_pipe() {
    if (g_sig_pipe[0] >= 0) {
        close(g_sig_pipe[0]);
        g_sig_pipe[0] = -1;
    }
    if (g_sig_pipe[1] >= 0) {
        close(g_sig_pipe[1]);
        g_sig_pipe[1] = -1;
    }
}

inline void set_sock_timeout(int fd, int seconds) {
    struct timeval tv {};
    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

inline bool write_all(int fd, std::string_view data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

inline bool read_line(int fd, std::string& out, size_t max_bytes = 32 * 1024 * 1024, int* out_errno = nullptr) {
    if (out_errno) *out_errno = 0;
    out.clear();
    char buf[8192];
    for (;;) {
        if (g_stop_signal) return false;
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR) {
                if (g_stop_signal) return false;
                continue;
            }
            if (out_errno) *out_errno = errno;
            return false;
        }
        if (n == 0) return !out.empty();
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') return true;
            out.push_back(buf[i]);
            if (out.size() > max_bytes) return false;
        }
    }
}

inline bool socket_is_alive(const std::string& sock_path) {
    struct stat st {};
    if (lstat(sock_path.c_str(), &st) != 0) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sock_path.size() >= sizeof(addr.sun_path)) {
        close(fd);
        return false;
    }
    std::strcpy(addr.sun_path, sock_path.c_str());
    bool alive = (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
    close(fd);
    return alive;
}

// Single-encode NDJSON request/response helper for CLI clients.
inline bool send_request(const std::string& sock_path,
                         const json::Value& req,
                         json::Value& resp,
                         std::string& err,
                         int* out_connect_errno = nullptr,
                         int recv_timeout_sec = 120) {
    if (out_connect_errno) *out_connect_errno = 0;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        err = std::strerror(errno);
        return false;
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sock_path.size() >= sizeof(addr.sun_path)) {
        close(fd);
        err = "socket path too long";
        return false;
    }
    std::strcpy(addr.sun_path, sock_path.c_str());
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        int ce = errno;
        if (out_connect_errno) *out_connect_errno = ce;
        err = std::strerror(ce);
        close(fd);
        return false;
    }
    set_sock_timeout(fd, recv_timeout_sec < 120 ? 120 : recv_timeout_sec);
    std::string wire = json::dump(req);
    wire.push_back('\n');
    if (!write_all(fd, wire)) {
        err = "send failed";
        close(fd);
        return false;
    }
    std::string line;
    int read_errno = 0;
    bool ok = read_line(fd, line, 32 * 1024 * 1024, &read_errno);
    close(fd);
    if (!ok) {
        err = (read_errno == EAGAIN || read_errno == EWOULDBLOCK) ? "daemon response timed out"
                                                                  : "daemon closed connection";
        return false;
    }
    if (!json::parse(line, resp, err)) {
        err = "invalid daemon response: " + err;
        return false;
    }
    return true;
}

inline int serve(const Config& cfg) {
    fs::mkdir_p(fs::parent_dir(cfg.socket_path), 0700);
    std::string lock_path = cfg.socket_path + ".lock";
    int lock_fd = open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        std::fprintf(stderr, "ftlc-code-mode: cannot open lockfile '%s': %s\n", lock_path.c_str(), std::strerror(errno));
        return 1;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        std::fprintf(stderr, "ftlc-code-mode: daemon already running for %s\n", cfg.socket_path.c_str());
        close(lock_fd);
        return 1;
    }
    if (socket_is_alive(cfg.socket_path)) {
        std::fprintf(stderr, "ftlc-code-mode: daemon already listening on %s\n", cfg.socket_path.c_str());
        close(lock_fd);
        return 1;
    }

    g_stop_signal = 0;
    g_stop_flag.store(false, std::memory_order_relaxed);
    install_signal_handlers();
    EvalEngine engine(cfg);
    unlink(cfg.socket_path.c_str());

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (sfd < 0) {
        std::fprintf(stderr, "ftlc-code-mode: socket failed: %s\n", std::strerror(errno));
        close_sig_pipe();
        close(lock_fd);
        return 1;
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (cfg.socket_path.size() >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "ftlc-code-mode: socket path too long: %s\n", cfg.socket_path.c_str());
        close(sfd);
        close_sig_pipe();
        close(lock_fd);
        return 1;
    }
    std::strcpy(addr.sun_path, cfg.socket_path.c_str());
    mode_t old_umask = umask(0077);
    int bind_rc = bind(sfd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    int bind_err = errno;
    umask(old_umask);
    if (bind_rc != 0) {
        std::fprintf(stderr, "ftlc-code-mode: bind failed: %s\n", std::strerror(bind_err));
        close(sfd);
        close_sig_pipe();
        close(lock_fd);
        return 1;
    }
    if (listen(sfd, 16) != 0) {
        std::fprintf(stderr, "ftlc-code-mode: listen failed: %s\n", std::strerror(errno));
        close(sfd);
        unlink(cfg.socket_path.c_str());
        close_sig_pipe();
        close(lock_fd);
        return 1;
    }

    std::fprintf(stderr, "ftlc-code-mode daemon listening on %s (workspace=%s, %s)\n",
                 cfg.socket_path.c_str(), cfg.workspace.c_str(), engine.ftlc_version().c_str());
    std::fflush(stderr);

    bool stop_requested = false;
    while (!stop_requested && !g_stop_signal) {
        struct pollfd pfds[2]{};
        pfds[0].fd = sfd;
        pfds[0].events = POLLIN;
        nfds_t nfds = 1;
        if (g_sig_pipe[0] >= 0) {
            pfds[1].fd = g_sig_pipe[0];
            pfds[1].events = POLLIN;
            nfds = 2;
        }
        int pr = poll(pfds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (nfds == 2 && (pfds[1].revents & POLLIN)) break;
        if (!(pfds[0].revents & POLLIN)) continue;

        int cfd = accept4(sfd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        set_sock_timeout(cfd, 10);
        std::string line;
        json::Value resp = json::Value::object();
        if (!read_line(cfd, line)) {
            close(cfd);
            continue;
        }
        json::Value req;
        std::string err;
        if (!json::parse(line, req, err) || !req.is_object()) {
            resp.set("ok", false);
            resp.set("error", "invalid JSON: " + err);
        } else {
            std::string_view cmd = req.str_or("cmd");
            if (cmd == "eval" || cmd == "check") {
                const auto* cv = req.get("code");
                if (cmd == "eval" && req.get("check") != nullptr) {
                    resp.set("ok", false);
                    resp.set("error", "use cmd 'check' instead of eval with 'check'");
                } else if (!cv || !cv->is_string()) {
                    resp.set("ok", false);
                    resp.set("error", "missing string 'code'");
                } else {
                    EvalRequest er;
                    er.check = cmd == "check";
                    er.code = cv->s;
                    er.session = std::string(req.str_or("session", "default"));
                    er.opt = std::string(req.str_or("opt"));
                    er.timeout_ms = req.int_or("timeout_ms", 0);
                    if (const auto* mobv = req.get("max_output_bytes"); mobv && !mobv->is_null()) {
                        auto mob = req.opt_int("max_output_bytes");
                        if (!mob || *mob < 256) {
                            resp.set("ok", false);
                            resp.set("error", "invalid 'max_output_bytes' (expected integer >= 256)");
                            std::string wire = json::dump(resp);
                            wire.push_back('\n');
                            (void)write_all(cfd, wire);
                            close(cfd);
                            continue;
                        }
                        er.max_output_bytes = static_cast<size_t>(*mob);
                    }
                    er.reset = req.bool_or("reset", false);
                    er.diff_opt = req.bool_or("diff_opt", false);
                    er.cache = req.bool_or("cache", true);
                    er.extra_check = req.bool_or("wall", false);
                    er.ubsan = req.bool_or("ubsan", false);
                    if (const auto* av = req.get("args"); av && av->is_array()) {
                        for (const auto& a : av->arr) {
                            if (a.is_string()) er.args.push_back(a.s);
                        }
                    }
                    EvalResponse res = engine.eval(er, &g_stop_flag);
                    resp = res.to_json();
                }
            } else if (cmd == "def") {
                const auto* cv = req.get("code");
                if (!cv || !cv->is_string()) {
                    resp.set("ok", false);
                    resp.set("error", "missing string 'code'");
                } else {
                    std::string sess(req.str_or("session", "default"));
                    bool append = req.bool_or("append", true);
                    size_t total = engine.set_session_defs(sess, cv->s, append);
                    resp.set("ok", true);
                    resp.set("defs_bytes", static_cast<int64_t>(total));
                }
            } else if (cmd == "reset") {
                std::string sess(req.str_or("session", "default"));
                engine.reset_session(sess);
                resp.set("ok", true);
                resp.set("session", sess);
            } else if (cmd == "status") {
                resp.set("ok", true);
                resp.set("status", engine.status());
            } else if (cmd == "state") {
                std::string sess(req.str_or("session", "default"));
                std::string op(req.str_or("op", "keys"));
                std::string key(req.str_or("key"));
                std::string val(req.str_or("value"));
                resp = engine.state_op(sess, op, key, val);
            } else if (cmd == "stop") {
                resp.set("ok", true);
                resp.set("stopping", true);
                stop_requested = true;
            } else {
                resp.set("ok", false);
                resp.set("error", "unknown daemon cmd: " + std::string(cmd));
            }
        }
        std::string wire = json::dump(resp);
        wire.push_back('\n');
        (void)write_all(cfd, wire);
        close(cfd);
    }

    close(sfd);
    unlink(cfg.socket_path.c_str());
    close_sig_pipe();
    close(lock_fd);
    return 0;
}

}  // namespace cm::daemon
