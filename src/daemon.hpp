#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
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

inline void handle_stop_signal(int sig) {
    g_stop_signal = sig;
}

inline void install_signal_handlers() {
    struct sigaction sa {};
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // do not set SA_RESTART so accept() unblocks on SIGINT/SIGTERM
    (void)sigaction(SIGINT, &sa, nullptr);
    (void)sigaction(SIGTERM, &sa, nullptr);
}

inline bool write_all(int fd, std::string_view data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

inline bool read_line(int fd, std::string& out, size_t max_bytes = 32 * 1024 * 1024) {
    out.clear();
    char buf[8192];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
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

// Single-encode NDJSON request/response helper for CLI clients.
inline bool send_request(const std::string& sock_path, const json::Value& req, json::Value& resp, std::string& err) {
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
        err = std::strerror(errno);
        close(fd);
        return false;
    }
    std::string wire = json::dump(req);
    wire.push_back('\n');
    if (!write_all(fd, wire)) {
        err = "send failed";
        close(fd);
        return false;
    }
    std::string line;
    bool ok = read_line(fd, line);
    close(fd);
    if (!ok) {
        err = "daemon closed connection";
        return false;
    }
    if (!json::parse(line, resp, err)) {
        err = "invalid daemon response: " + err;
        return false;
    }
    return true;
}

inline int serve(const Config& cfg) {
    fs::mkdir_p(fs::parent_dir(cfg.socket_path));
    unlink(cfg.socket_path.c_str());

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        std::fprintf(stderr, "ftlc-code-mode: socket failed: %s\n", std::strerror(errno));
        return 1;
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (cfg.socket_path.size() >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "ftlc-code-mode: socket path too long: %s\n", cfg.socket_path.c_str());
        close(sfd);
        return 1;
    }
    std::strcpy(addr.sun_path, cfg.socket_path.c_str());
    if (bind(sfd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::fprintf(stderr, "ftlc-code-mode: bind failed: %s\n", std::strerror(errno));
        close(sfd);
        return 1;
    }
    (void)chmod(cfg.socket_path.c_str(), 0600);
    if (listen(sfd, 16) != 0) {
        std::fprintf(stderr, "ftlc-code-mode: listen failed: %s\n", std::strerror(errno));
        close(sfd);
        unlink(cfg.socket_path.c_str());
        return 1;
    }

    EvalEngine engine(cfg);
    g_stop_signal = 0;
    install_signal_handlers();
    std::fprintf(stderr, "ftlc-code-mode daemon listening on %s (workspace=%s, %s)\n",
                 cfg.socket_path.c_str(), cfg.workspace.c_str(), engine.ftlc_version().c_str());
    std::fflush(stderr);

    bool stop_requested = false;
    while (!stop_requested && !g_stop_signal) {
        int cfd = accept(sfd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) {
                if (g_stop_signal) break;
                continue;
            }
            break;
        }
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
            if (cmd == "eval") {
                EvalRequest er;
                er.code = std::string(req.str_or("code"));
                er.session = std::string(req.str_or("session", "default"));
                er.opt = std::string(req.str_or("opt"));
                er.timeout_ms = req.int_or("timeout_ms", 0);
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
                EvalResponse res = engine.eval(er);
                resp = res.to_json();
            } else if (cmd == "def") {
                std::string sess(req.str_or("session", "default"));
                std::string code(req.str_or("code"));
                bool append = req.bool_or("append", true);
                size_t total = engine.set_session_defs(sess, code, append);
                resp.set("ok", true);
                resp.set("defs_bytes", static_cast<int64_t>(total));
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
    return 0;
}

}  // namespace cm::daemon
