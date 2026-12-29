#pragma once

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <ftl/sha256.h>

extern char** environ;

namespace cm {

enum class HashlineMode : uint8_t { Off, OptIn, Default };

inline const char* hashline_name(HashlineMode m) {
    switch (m) {
        case HashlineMode::Off: return "off";
        case HashlineMode::OptIn: return "opt-in";
        case HashlineMode::Default: return "default";
    }
    return "opt-in";
}

inline bool parse_hashline_mode(std::string_view s, HashlineMode& out) {
    if (s == "off") {
        out = HashlineMode::Off;
        return true;
    }
    if (s == "opt-in" || s == "optin") {
        out = HashlineMode::OptIn;
        return true;
    }
    if (s == "default") {
        out = HashlineMode::Default;
        return true;
    }
    return false;
}

inline std::string absolutize_path(const std::string& path) {
    if (path.empty() || path.front() == '/') return path;
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd))) return path;
    std::string out(cwd);
    if (!out.empty() && out.back() != '/') out.push_back('/');
    out += path;
    return out;
}

inline std::string canonicalize_dir(const std::string& path) {
    char buf[PATH_MAX];
    if (realpath(path.c_str(), buf)) return std::string(buf);
    std::string out = absolutize_path(path);
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

inline std::string env_or(const char* name, std::string_view fallback = "") {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : std::string(fallback);
}

inline std::string default_runtime_dir(const std::string& workspace) {
    std::string base = env_or("XDG_RUNTIME_DIR");
    if (base.empty()) base = env_or("XDG_CACHE_HOME");
    std::string id = ftl::sha256_hex(workspace).substr(0, 16);
    std::string tmp_fallback = "/tmp/ftlc-code-mode-" + std::to_string(getuid()) + "/" + id;
    if (base.empty()) {
        std::string home = env_or("HOME");
        if (home.empty()) return tmp_fallback;
        base = home + "/.cache";
    }
    base = absolutize_path(base);
    std::string cand = base + "/ftlc-code-mode/" + id;
    // Keep room for "/lb-<pid>-<seq>.sock" (~24 chars) inside Linux's 107-byte AF_UNIX sun_path limit.
    if (cand.size() > 80) return tmp_fallback;
    return cand;
}

inline std::string default_cache_dir() {
    std::string base = env_or("XDG_CACHE_HOME");
    if (base.empty()) {
        std::string home = env_or("HOME");
        if (!home.empty()) base = home + "/.cache";
        else return "/tmp/ftlc-code-mode-" + std::to_string(getuid()) + "/builds";
    }
    return absolutize_path(base) + "/ftlc-code-mode/builds";
}

inline bool is_exec_file(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(path.c_str(), X_OK) == 0;
}

inline std::string find_ftlc(const std::string& explicit_path) {
    if (!explicit_path.empty()) return explicit_path.contains('/') ? absolutize_path(explicit_path) : explicit_path;
    if (const char* ev = std::getenv("FTLC_BIN"); ev && *ev) {
        std::string s(ev);
        return s.contains('/') ? absolutize_path(s) : s;
    }
    std::string home = env_or("HOME");
    if (!home.empty()) {
        std::string local = absolutize_path(home) + "/.local/bin/ftlc";
        if (is_exec_file(local)) return local;
    }
    std::string path_env = env_or("PATH");
    size_t start = 0;
    while (start <= path_env.size()) {
        size_t sep = path_env.find(':', start);
        std::string_view dir =
            (sep == std::string::npos) ? std::string_view(path_env).substr(start) : std::string_view(path_env).substr(start, sep - start);
        if (!dir.empty()) {
            std::string cand = absolutize_path(std::string(dir)) + "/ftlc";
            if (is_exec_file(cand)) return cand;
        }
        if (sep == std::string::npos) break;
        start = sep + 1;
    }
    return "ftlc";
}

inline std::vector<std::string> filter_env(const std::vector<std::string>& allow_extra,
                                           const std::vector<std::pair<std::string, std::string>>& inject = {}) {
    static constexpr const char* kAllowExact[] = {
        "PATH", "HOME", "USER", "LOGNAME", "SHELL", "LANG", "TERM", "TZ", "TMPDIR", "TMP", "TEMP",
        "XDG_CACHE_HOME", "XDG_RUNTIME_DIR", "NO_COLOR", "COLORTERM", "FTLC_CACHE", "FTLC_CACHE_DIR",
    };
    auto is_allowed = [&](std::string_view key) {
        for (const char* a : kAllowExact) {
            if (key == a) return true;
        }
        if (key.starts_with("LC_")) return true;
        for (const auto& extra : allow_extra) {
            if (key == extra) return true;
        }
        return false;
    };

    std::vector<std::string> out;
    if (environ) {
        for (char** p = environ; *p; ++p) {
            std::string_view entry(*p);
            size_t eq = entry.find('=');
            if (eq == std::string_view::npos) continue;
            std::string_view key = entry.substr(0, eq);
            if (!is_allowed(key)) continue;
            bool overridden = false;
            for (const auto& kv : inject) {
                if (kv.first == key) {
                    overridden = true;
                    break;
                }
            }
            if (!overridden) out.emplace_back(entry);
        }
    }
    for (const auto& kv : inject) {
        out.push_back(kv.first + "=" + kv.second);
    }
    return out;
}

struct Config {
    std::string workspace = ".";
    std::string ftlc_bin;
    std::string socket_path;
    std::string runtime_dir;
    std::string cache_dir;
    std::string default_opt = "3";
    int64_t timeout_ms = 30000;
    size_t max_output_bytes = 16384;
    size_t grep_max_line_chars = 300;
    size_t max_artifacts = 64;
    size_t max_artifact_total_bytes = 16 * 1024 * 1024;
    size_t max_cache_files = 256;
    size_t max_cache_bytes = 512 * 1024 * 1024;
    HashlineMode hashline = HashlineMode::OptIn;
    bool hashline_from_cli = false;
    bool allow_shell = true;
    bool cache_enabled = true;
    bool mcp_structured = false;
    std::vector<std::string> allow_env;

    void finalize() {
        workspace = canonicalize_dir(workspace);
        ftlc_bin = find_ftlc(ftlc_bin);
        runtime_dir = runtime_dir.empty() ? default_runtime_dir(workspace) : absolutize_path(runtime_dir);
        cache_dir = cache_dir.empty() ? default_cache_dir() : absolutize_path(cache_dir);
        if (socket_path.empty()) {
            if (const char* ev = std::getenv("FTLC_CM_SOCKET"); ev && *ev) socket_path = absolutize_path(ev);
            else socket_path = runtime_dir + "/daemon.sock";
        } else {
            socket_path = absolutize_path(socket_path);
        }
        if (!hashline_from_cli) {
            if (const char* ev = std::getenv("FTLC_CM_HASHLINE"); ev && *ev) {
                HashlineMode m = hashline;
                if (parse_hashline_mode(ev, m)) hashline = m;
            }
        }
    }
};

}  // namespace cm
