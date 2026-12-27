#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace cm::proc {

struct RunResult {
    int exit_code = -1;
    bool timed_out = false;
    bool ok() const { return exit_code == 0 && !timed_out; }
    std::string out;
    std::string err;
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

// Poll-based subprocess execution with ZERO sleep-poll loops and process-group
// SIGINT -> SIGKILL escalation on timeout.
inline RunResult run(const std::vector<std::string>& argv,
                     const std::string& cwd,
                     const std::vector<std::string>& envp,
                     int64_t timeout_ms = 30000,
                     size_t max_capture_bytes = 4 * 1024 * 1024) {
    RunResult res;
    if (argv.empty()) {
        res.err = "empty command";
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
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(126);

        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);

        std::vector<char*> cenv;
        cenv.reserve(envp.size() + 1);
        for (const auto& e : envp) cenv.push_back(const_cast<char*>(e.c_str()));
        cenv.push_back(nullptr);

        execve(cargv[0], cargv.data(), cenv.data());
        // If not an absolute path, fall back to PATH lookup with scrubbed env.
        if (!argv[0].empty() && !argv[0].contains('/')) {
            for (const auto& e : envp) {
                if (e.starts_with("PATH=")) {
                    std::string pval = e.substr(5);
                    size_t start = 0;
                    while (start <= pval.size()) {
                        size_t sep = pval.find(':', start);
                        std::string dir = (sep == std::string::npos) ? pval.substr(start) : pval.substr(start, sep - start);
                        if (!dir.empty()) {
                            std::string full = dir + "/" + argv[0];
                            execve(full.c_str(), cargv.data(), cenv.data());
                        }
                        if (sep == std::string::npos) break;
                        start = sep + 1;
                    }
                    break;
                }
            }
        }
        const char* msg = "exec failed\n";
        (void)!write(STDERR_FILENO, msg, std::strlen(msg));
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
    auto deadline = t0 + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 30000);
    auto kill_at = deadline + std::chrono::milliseconds(500);
    char buf[16384];
    int ws = 0;
    bool reaped = false;

    auto drain_one = [&](int idx) {
        if (!open_fd[idx]) return;
        std::string& dst = (idx == 0) ? res.out : res.err;
        for (;;) {
            ssize_t n = read(fds[idx], buf, sizeof(buf));
            if (n > 0) {
                if (dst.size() < max_capture_bytes) {
                    size_t take = std::min(static_cast<size_t>(n), max_capture_bytes - dst.size());
                    dst.append(buf, take);
                }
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
        if (timeout_ms > 0 && !reaped && now >= deadline) {
            res.timed_out = true;
            if (!sent_int) {
                sent_int = true;
                (void)kill(-pid, SIGINT);
                kill_at = now + std::chrono::milliseconds(500);
            } else if (!sent_kill && now >= kill_at) {
                sent_kill = true;
                (void)kill(-pid, SIGKILL);
            }
        }

        if (!open_fd[0] && !open_fd[1]) {
            if (reaped) break;
            // Pipes closed but child not reaped yet: wait boundedly via waitpid or short poll.
            int rem_ms = 50;
            if (!sent_int && timeout_ms > 0) {
                auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                rem_ms = static_cast<int>(std::clamp<int64_t>(diff, 1, 50));
            } else if (!sent_kill && timeout_ms > 0) {
                auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(kill_at - now).count();
                rem_ms = static_cast<int>(std::clamp<int64_t>(diff, 1, 50));
            }
            struct pollfd none{};
            (void)poll(&none, 0, rem_ms);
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
        int poll_ms = 250;
        if (timeout_ms > 0 && !reaped) {
            auto target = sent_int ? kill_at : deadline;
            auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(target - now).count();
            poll_ms = static_cast<int>(std::clamp<int64_t>(diff, 1, 250));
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
