#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace cm::proc {

struct StreamObserver {
    void* ctx = nullptr;
    void (*on_chunk)(void* ctx, std::string_view chunk) = nullptr;
};

struct RunResult {
    int exit_code = -1;
    bool timed_out = false;
    bool cancelled = false;
    bool ok() const { return exit_code == 0 && !timed_out && !cancelled; }
    std::string out;
    std::string err;
    size_t dropped_out = 0;
    size_t dropped_err = 0;
    int64_t elapsed_ms = 0;
};

inline void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

inline int decode_wait_status(int ws) {
    if (WIFEXITED(ws)) return WEXITSTATUS(ws);
    if (WIFSIGNALED(ws)) return 128 + WTERMSIG(ws);
    return -1;
}

inline std::string resolve_executable(const std::string& cmd, const std::vector<std::string>& envp) {
    if (cmd.empty() || cmd.contains('/')) return cmd;
    for (const auto& e : envp) {
        if (!e.starts_with("PATH=")) continue;
        std::string_view pval(e.data() + 5, e.size() - 5);
        size_t start = 0;
        while (start <= pval.size()) {
            size_t sep = pval.find(':', start);
            std::string_view dir =
                (sep == std::string_view::npos) ? pval.substr(start) : pval.substr(start, sep - start);
            if (!dir.empty()) {
                std::string full(dir);
                if (full.back() != '/') full.push_back('/');
                full += cmd;
                struct stat st {};
                if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(full.c_str(), X_OK) == 0) {
                    return full;
                }
            }
            if (sep == std::string_view::npos) break;
            start = sep + 1;
        }
        break;
    }
    return "";
}

// Ensure fd is >= 3 so dup2 onto 0/1/2 cannot alias pipe fds.
inline int dup_above_stdio(int fd) {
    if (fd >= 3) return fd;
    int nfd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    close(fd);
    return nfd;
}

// Poll-based subprocess execution:
// - Pre-resolves executable, argv, and envp BEFORE fork() (async-signal-safe child).
// - Never executes bare command names from cwd.
// - Escalates SIGINT -> SIGKILL on -pgid even if direct child exited while grandchildren hold pipes open.
inline RunResult run(const std::vector<std::string>& argv,
                     const std::string& cwd,
                     const std::vector<std::string>& envp,
                     int64_t timeout_ms = 30000,
                     size_t max_capture_bytes = 4 * 1024 * 1024,
                     std::atomic<bool>* cancel = nullptr,
                     StreamObserver err_observer = {}) {
    RunResult res;
    if (argv.empty()) {
        res.err = "empty command";
        return res;
    }
    constexpr int64_t kMaxTimeoutMs = 86'400'000;  // 24h cap prevents steady_clock ns overflow
    int64_t eff_timeout_ms = (timeout_ms > 0) ? std::min<int64_t>(timeout_ms, kMaxTimeoutMs) : 30000;

    std::string exe = resolve_executable(argv[0], envp);
    if (exe.empty()) {
        res.exit_code = 127;
        res.err = "command not found: " + argv[0];
        return res;
    }

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe2(out_pipe, O_CLOEXEC) != 0) {
        res.err = std::string("pipe2 stdout failed: ") + std::strerror(errno);
        return res;
    }
    if (pipe2(err_pipe, O_CLOEXEC) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        res.err = std::string("pipe2 stderr failed: ") + std::strerror(errno);
        return res;
    }
    out_pipe[0] = dup_above_stdio(out_pipe[0]);
    out_pipe[1] = dup_above_stdio(out_pipe[1]);
    err_pipe[0] = dup_above_stdio(err_pipe[0]);
    err_pipe[1] = dup_above_stdio(err_pipe[1]);
    if (out_pipe[0] < 0 || out_pipe[1] < 0 || err_pipe[0] < 0 || err_pipe[1] < 0) {
        for (int fd : {out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1]}) {
            if (fd >= 0) close(fd);
        }
        res.err = std::string("fcntl F_DUPFD_CLOEXEC failed: ") + std::strerror(errno);
        return res;
    }

    // Pre-build C arrays BEFORE fork() so child performs zero heap allocations.
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);

    std::vector<char*> cenv;
    cenv.reserve(envp.size() + 1);
    for (const auto& e : envp) cenv.push_back(const_cast<char*>(e.c_str()));
    cenv.push_back(nullptr);

    const char* c_exe = exe.c_str();
    const char* c_cwd = cwd.empty() ? nullptr : cwd.c_str();

    auto t0 = std::chrono::steady_clock::now();
    pid_t pid = fork();
    if (pid < 0) {
        res.err = std::string("fork failed: ") + std::strerror(errno);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return res;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        // Restore default SIGPIPE so child pipelines (e.g. `yes | head -n 3`) behave normally.
        (void)signal(SIGPIPE, SIG_DFL);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull < 0) _exit(126);
        if (devnull != STDIN_FILENO) {
            if (dup2(devnull, STDIN_FILENO) < 0) _exit(126);
            close(devnull);
        }
        if (dup2(out_pipe[1], STDOUT_FILENO) < 0) _exit(126);
        if (dup2(err_pipe[1], STDERR_FILENO) < 0) _exit(126);
        if (c_cwd && chdir(c_cwd) != 0) _exit(126);
        execve(c_exe, cargv.data(), cenv.data());
        const char msg[] = "exec failed\n";
        (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
        _exit(127);
    }

    (void)setpgid(pid, pid);
    close(out_pipe[1]);
    close(err_pipe[1]);
    set_nonblock(out_pipe[0]);
    set_nonblock(err_pipe[0]);

    int fds[2] = {out_pipe[0], err_pipe[0]};
    bool open_fd[2] = {true, true};
    bool sent_int = false;
    bool sent_kill = false;
    auto deadline = t0 + std::chrono::milliseconds(eff_timeout_ms);
    auto kill_at = deadline;
    auto give_up_at = deadline;
    char buf[16384];
    int ws = 0;
    bool reaped = false;
    int reap_wait_ms = 1;

    auto drain_one = [&](int idx) {
        if (!open_fd[idx]) return;
        std::string& dst = (idx == 0) ? res.out : res.err;
        for (;;) {
            ssize_t n = read(fds[idx], buf, sizeof(buf));
            if (n > 0) {
                if (idx == 1 && err_observer.on_chunk) {
                    err_observer.on_chunk(err_observer.ctx, std::string_view(buf, static_cast<size_t>(n)));
                }
                size_t take = std::min(static_cast<size_t>(n), max_capture_bytes - dst.size());
                dst.append(buf, take);
                (idx == 0 ? res.dropped_out : res.dropped_err) += static_cast<size_t>(n) - take;
            } else if (n == 0) {
                close(fds[idx]);
                open_fd[idx] = false;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                close(fds[idx]);
                open_fd[idx] = false;
                break;
            }
        }
    };

    while (open_fd[0] || open_fd[1] || !reaped) {
        auto now = std::chrono::steady_clock::now();
        if (!reaped) {
            pid_t r = waitpid(pid, &ws, WNOHANG);
            if (r == pid) {
                reaped = true;
            } else if (r < 0 && errno == ECHILD) {
                reaped = true;
            }
        }
        bool want_cancel = (cancel && cancel->load(std::memory_order_relaxed));
        bool over_deadline = (now >= deadline);
        if ((want_cancel || over_deadline) && (open_fd[0] || open_fd[1] || !reaped)) {
            if (want_cancel) res.cancelled = true;
            else res.timed_out = true;
            if (!sent_int) {
                sent_int = true;
                (void)kill(-pid, SIGINT);
                kill_at = now + std::chrono::milliseconds(500);
            } else if (!sent_kill && now >= kill_at) {
                sent_kill = true;
                (void)kill(-pid, SIGKILL);
                give_up_at = now + std::chrono::milliseconds(500);
            } else if (sent_kill && now >= give_up_at) {
                // Stop waiting on unkillable/D-state processes or leaked pipe handles.
                break;
            }
        }

        if (!open_fd[0] && !open_fd[1]) {
            if (reaped) break;
            struct pollfd none{};
            int rem_ms = reap_wait_ms;
            if (!sent_int) {
                auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                rem_ms = static_cast<int>(std::clamp<int64_t>(diff, 1, reap_wait_ms));
            }
            (void)poll(&none, 0, rem_ms);
            reap_wait_ms = std::min(reap_wait_ms * 2, 25);
            continue;
        }

        struct pollfd pfds[2]{};
        nfds_t nfds = 0;
        int map[2] = {-1, -1};
        for (int idx = 0; idx < 2; ++idx) {
            if (open_fd[idx]) {
                pfds[nfds].fd = fds[idx];
                pfds[nfds].events = POLLIN | POLLHUP | POLLERR;
                map[nfds] = idx;
                ++nfds;
            }
        }
        int poll_ms = 50;
        if (!sent_int) {
            auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            poll_ms = static_cast<int>(std::clamp<int64_t>(diff, 1, cancel ? 25 : 250));
        } else if (!sent_kill) {
            auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(kill_at - now).count();
            poll_ms = static_cast<int>(std::clamp<int64_t>(diff, 1, 50));
        } else {
            auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(give_up_at - now).count();
            poll_ms = static_cast<int>(std::clamp<int64_t>(diff, 1, 50));
        }
        int pr = poll(pfds, nfds, poll_ms);
        if (pr > 0) {
            for (nfds_t k = 0; k < nfds; ++k) {
                if (pfds[k].revents & (POLLIN | POLLHUP | POLLERR)) drain_one(map[k]);
            }
        }
    }

    if (open_fd[0]) close(fds[0]);
    if (open_fd[1]) close(fds[1]);
    res.exit_code = reaped ? decode_wait_status(ws) : -1;
    res.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

}  // namespace cm::proc
