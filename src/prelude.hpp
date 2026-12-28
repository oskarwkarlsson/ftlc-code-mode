#pragma once

#include <string_view>

namespace cm {

// Lean, self-contained C++23 prelude included by compiled cells.
// Talks NDJSON over CM_SOCK to the host loopback server with zero external deps.
inline constexpr std::string_view kPreludeHeader = R"CPP(#pragma once

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <ftl/debug.h>
#include <ftl/sha256.h>

namespace cm {

struct ShellResult {
    int code = -1;
    bool ok = false;
    bool timed_out = false;
    long long elapsed_ms = 0;
    std::string stdout_str;
    std::string stderr_str;
    const std::string& text() const { return stdout_str; }
    const ShellResult& check() const {
        if (!ok) throw std::runtime_error("sh failed (" + std::to_string(code) + "): " + stderr_str);
        return *this;
    }
};

struct PatchOp {
    std::string op;
    std::string anchor;
    std::string end;
    std::string content;
};

namespace detail {

inline void json_esc(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

inline std::string rpc_raw(std::string_view tool, std::string_view args_json) {
    // One lazily-connected socket per thread so cm::parallel() runs host tool calls concurrently.
    struct ThreadSock {
        int fd = -1;
        ~ThreadSock() { reset(); }
        void reset() {
            if (fd >= 0) {
                close(fd);
                fd = -1;
            }
        }
    };
    thread_local ThreadSock sock;
    if (sock.fd < 0) {
        const char* p = std::getenv("CM_SOCK");
        if (!p || !*p) throw std::runtime_error("CM_SOCK not set (loopback host unavailable)");
        sock.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sock.fd < 0) throw std::runtime_error("socket() failed");
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (std::strlen(p) >= sizeof(addr.sun_path)) {
            sock.reset();
            throw std::runtime_error("CM_SOCK path too long");
        }
        std::strcpy(addr.sun_path, p);
        if (connect(sock.fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            sock.reset();
            throw std::runtime_error("connect(CM_SOCK) failed");
        }
    }
    std::string req;
    req.reserve(tool.size() + args_json.size() + 32);
    req += "{\"tool\":";
    json_esc(req, tool);
    req += ",\"args\":";
    req += args_json;
    req += "}\n";

    size_t off = 0;
    while (off < req.size()) {
        ssize_t n = send(sock.fd, req.data() + off, req.size() - off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            sock.reset();
            throw std::runtime_error("loopback send failed");
        }
        off += static_cast<size_t>(n);
    }

    std::string line;
    size_t scan_from = 0;
    char buf[8192];
    for (;;) {
        size_t nl = line.find('\n', scan_from);
        if (nl != std::string::npos) {
            line.resize(nl);
            return line;
        }
        scan_from = line.size();
        ssize_t n = recv(sock.fd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            sock.reset();
            throw std::runtime_error("loopback connection closed");
        }
        line.append(buf, static_cast<size_t>(n));
    }
}

inline size_t skip_ws(std::string_view s, size_t i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    return i;
}

inline void append_utf8(std::string& out, unsigned cp) {
    if (cp <= 0x7F) out.push_back(static_cast<char>(cp));
    else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

inline bool hex4(std::string_view s, size_t i, unsigned& out) {
    if (i + 4 > s.size()) return false;
    unsigned v = 0;
    for (int k = 0; k < 4; ++k) {
        char c = s[i + static_cast<size_t>(k)];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(10 + c - 'A');
        else return false;
    }
    out = v;
    return true;
}

inline bool parse_str(std::string_view s, size_t& i, std::string& out) {
    i = skip_ws(s, i);
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c == '\\' && i < s.size()) {
            char e = s[i++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    unsigned cp = 0;
                    if (!hex4(s, i, cp)) return false;
                    i += 4;
                    if (cp >= 0xDC00 && cp <= 0xDFFF) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (i + 6 > s.size() || s[i] != '\\' || s[i + 1] != 'u') return false;
                        unsigned lo = 0;
                        if (!hex4(s, i + 2, lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                        i += 6;
                        cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: out.push_back(e); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

inline size_t find_key(std::string_view obj, std::string_view key) {
    size_t i = skip_ws(obj, 0);
    if (i >= obj.size() || obj[i] != '{') return std::string_view::npos;
    ++i;
    while (i < obj.size()) {
        i = skip_ws(obj, i);
        if (i >= obj.size() || obj[i] == '}') break;
        if (obj[i] == ',') {
            ++i;
            continue;
        }
        std::string k;
        if (!parse_str(obj, i, k)) break;
        i = skip_ws(obj, i);
        if (i >= obj.size() || obj[i] != ':') break;
        i = skip_ws(obj, i + 1);
        if (k == key) return i;
        // Skip value
        if (i < obj.size() && (obj[i] == '{' || obj[i] == '[')) {
            char open_c = obj[i], close_c = open_c == '{' ? '}' : ']';
            int d = 0;
            bool in_s = false;
            while (i < obj.size()) {
                char c = obj[i++];
                if (in_s) {
                    if (c == '\\') ++i;
                    else if (c == '"') in_s = false;
                } else {
                    if (c == '"') in_s = true;
                    else if (c == open_c) ++d;
                    else if (c == close_c && --d == 0) break;
                }
            }
        } else if (i < obj.size() && obj[i] == '"') {
            std::string dummy;
            parse_str(obj, i, dummy);
        } else {
            while (i < obj.size() && obj[i] != ',' && obj[i] != '}' && obj[i] != ']') ++i;
        }
    }
    return std::string_view::npos;
}

inline std::string_view slice_value(std::string_view s, size_t i) {
    i = skip_ws(s, i);
    if (i >= s.size()) return {};
    size_t start = i;
    if (s[i] == '{' || s[i] == '[') {
        char open_c = s[i], close_c = open_c == '{' ? '}' : ']';
        int d = 0;
        bool in_s = false;
        while (i < s.size()) {
            char c = s[i++];
            if (in_s) {
                if (c == '\\') ++i;
                else if (c == '"') in_s = false;
            } else {
                if (c == '"') in_s = true;
                else if (c == open_c) ++d;
                else if (c == close_c && --d == 0) break;
            }
        }
        return s.substr(start, i - start);
    }
    if (s[i] == '"') {
        std::string dummy;
        parse_str(s, i, dummy);
        return s.substr(start, i - start);
    }
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']') ++i;
    return s.substr(start, i - start);
}

inline std::string require_ok_data(std::string_view resp) {
    size_t okp = find_key(resp, "ok");
    if (okp == std::string_view::npos || !resp.substr(okp).starts_with("true")) {
        size_t ep = find_key(resp, "error");
        std::string msg = "host tool error";
        if (ep != std::string_view::npos) parse_str(resp, ep, msg);
        throw std::runtime_error(msg);
    }
    size_t dp = find_key(resp, "data");
    if (dp == std::string_view::npos) return "null";
    return std::string(slice_value(resp, dp));
}

inline std::string data_str(std::string_view data) {
    size_t i = 0;
    std::string out;
    if (!parse_str(data, i, out)) throw std::runtime_error("expected string tool response");
    return out;
}

inline std::vector<std::string> data_str_array(std::string_view data) {
    std::vector<std::string> out;
    size_t i = skip_ws(data, 0);
    if (i >= data.size() || data[i] != '[') return out;
    ++i;
    while (i < data.size()) {
        i = skip_ws(data, i);
        if (i >= data.size() || data[i] == ']') break;
        if (data[i] == ',') {
            ++i;
            continue;
        }
        std::string s;
        if (parse_str(data, i, s)) out.push_back(std::move(s));
        else break;
    }
    return out;
}

inline long long parse_ll(std::string_view s, size_t i) {
    i = skip_ws(s, i);
    bool neg = false;
    if (i < s.size() && s[i] == '-') {
        neg = true;
        ++i;
    }
    unsigned long long v = 0;
    constexpr unsigned long long kMaxPos = 9223372036854775807ULL;
    constexpr unsigned long long kMaxNeg = 9223372036854775808ULL;
    unsigned long long limit = neg ? kMaxNeg : kMaxPos;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        unsigned digit = static_cast<unsigned>(s[i++] - '0');
        if (v > (limit - digit) / 10) return neg ? (-9223372036854775807LL - 1LL) : 9223372036854775807LL;
        v = v * 10 + digit;
    }
    if (neg) {
        if (v == kMaxNeg) return -9223372036854775807LL - 1LL;
        return -static_cast<long long>(v);
    }
    return static_cast<long long>(v);
}

}  // namespace detail

inline std::string read(std::string_view path, int start_line = 0, int end_line = 0, int hashed = -1) {
    std::string args = "{\"path\":";
    detail::json_esc(args, path);
    if (start_line > 0) args += ",\"start_line\":" + std::to_string(start_line);
    if (end_line > 0) args += ",\"end_line\":" + std::to_string(end_line);
    if (hashed == 0) args += ",\"hashed\":false";
    else if (hashed > 0) args += ",\"hashed\":true";
    args.push_back('}');
    return detail::data_str(detail::require_ok_data(detail::rpc_raw("read", args)));
}

inline std::string write(std::string_view path, std::string_view content) {
    std::string args = "{\"path\":";
    detail::json_esc(args, path);
    args += ",\"content\":";
    detail::json_esc(args, content);
    args.push_back('}');
    return detail::require_ok_data(detail::rpc_raw("write", args));
}

inline std::string edit(std::string_view path, std::string_view old_str, std::string_view new_str, bool replace_all = false) {
    std::string args = "{\"path\":";
    detail::json_esc(args, path);
    args += ",\"old\":";
    detail::json_esc(args, old_str);
    args += ",\"new\":";
    detail::json_esc(args, new_str);
    if (replace_all) args += ",\"replace_all\":true";
    args.push_back('}');
    return detail::require_ok_data(detail::rpc_raw("edit", args));
}

inline std::string patch_lines(std::string_view path, const std::vector<PatchOp>& ops) {
    std::string args = "{\"path\":";
    detail::json_esc(args, path);
    args += ",\"ops\":[";
    for (size_t i = 0; i < ops.size(); ++i) {
        if (i) args.push_back(',');
        args += "{\"op\":";
        detail::json_esc(args, ops[i].op);
        if (!ops[i].anchor.empty()) {
            args += ",\"start\":";
            detail::json_esc(args, ops[i].anchor);
            args += ",\"anchor\":";
            detail::json_esc(args, ops[i].anchor);
        }
        if (!ops[i].end.empty()) {
            args += ",\"end\":";
            detail::json_esc(args, ops[i].end);
        }
        if (!ops[i].content.empty() || ops[i].op == "replace") {
            args += ",\"content\":";
            detail::json_esc(args, ops[i].content);
        }
        args.push_back('}');
    }
    args += "]}";
    return detail::require_ok_data(detail::rpc_raw("patch_lines", args));
}

struct SearchInfo {
    bool more_matches = false;
    bool walk_limited = false;
    long long skipped = 0;
    std::string first_skipped;
    bool truncated() const { return more_matches || walk_limited || skipped != 0; }
};

namespace detail {
inline std::string search_data(std::string_view tool, const std::string& args, SearchInfo* info) {
    std::string response = rpc_raw(tool, args);
    std::string data = require_ok_data(response);
    std::string_view wire(response);
    SearchInfo status;
    auto flag = [&](std::string_view key) {
        size_t pos = find_key(wire, key);
        return pos != std::string_view::npos && wire.substr(pos).starts_with("true");
    };
    status.more_matches = flag("more_matches");
    status.walk_limited = flag("walk_limited");
    if (size_t pos = find_key(wire, "skipped"); pos != std::string_view::npos)
        status.skipped = parse_ll(wire, pos);
    if (size_t pos = find_key(wire, "first_skipped"); pos != std::string_view::npos)
        parse_str(wire, pos, status.first_skipped);
    if (info) *info = status;
    else if (status.truncated()) {
        std::string first;
        if (status.skipped) {
            first = " first=";
            json_esc(first, status.first_skipped);
        }
        std::fprintf(stderr, "[cm::%s incomplete:%s%s skipped=%lld%s]\n", std::string(tool).c_str(),
                     status.more_matches ? " match limit" : "",
                     status.walk_limited ? " 20000-file limit" : "", status.skipped, first.c_str());
    }
    return data;
}
}  // namespace detail

inline std::vector<std::string> glob(std::string_view pattern, int limit = 200, SearchInfo* info = nullptr) {
    std::string args = "{\"pattern\":";
    detail::json_esc(args, pattern);
    args += ",\"limit\":" + std::to_string(limit) + "}";
    return detail::data_str_array(detail::search_data("glob", args, info));
}

inline std::string grep_json(std::string_view pattern,
                             std::string_view path = "",
                             std::string_view glob_pat = "",
                             int limit = 100,
                             int hashed = -1,
                             SearchInfo* info = nullptr) {
    std::string args = "{\"pattern\":";
    detail::json_esc(args, pattern);
    if (!path.empty()) {
        args += ",\"path\":";
        detail::json_esc(args, path);
    }
    if (!glob_pat.empty()) {
        args += ",\"glob\":";
        detail::json_esc(args, glob_pat);
    }
    args += ",\"limit\":" + std::to_string(limit);
    if (hashed == 0) args += ",\"hashed\":false";
    else if (hashed > 0) args += ",\"hashed\":true";
    args.push_back('}');
    return detail::search_data("grep", args, info);
}

inline ShellResult sh(std::string_view cmd, std::string_view cwd = "", long long timeout_ms = 0) {
    std::string args = "{\"cmd\":";
    detail::json_esc(args, cmd);
    if (!cwd.empty()) {
        args += ",\"cwd\":";
        detail::json_esc(args, cwd);
    }
    if (timeout_ms > 0) args += ",\"timeout_ms\":" + std::to_string(timeout_ms);
    args.push_back('}');
    std::string data = detail::require_ok_data(detail::rpc_raw("sh", args));
    ShellResult r;
    if (size_t p = detail::find_key(data, "code"); p != std::string_view::npos) {
        r.code = static_cast<int>(detail::parse_ll(data, p));
    }
    if (size_t p = detail::find_key(data, "ok"); p != std::string_view::npos) {
        r.ok = data.substr(p).starts_with("true");
    }
    if (size_t p = detail::find_key(data, "timed_out"); p != std::string_view::npos) {
        r.timed_out = data.substr(p).starts_with("true");
    }
    if (size_t p = detail::find_key(data, "elapsed_ms"); p != std::string_view::npos) {
        r.elapsed_ms = detail::parse_ll(data, p);
    }
    if (size_t p = detail::find_key(data, "stdout"); p != std::string_view::npos) {
        detail::parse_str(data, p, r.stdout_str);
    }
    if (size_t p = detail::find_key(data, "stderr"); p != std::string_view::npos) {
        detail::parse_str(data, p, r.stderr_str);
    }
    return r;
}

inline std::optional<std::string> state_get(std::string_view key) {
    std::string args = "{\"key\":";
    detail::json_esc(args, key);
    args.push_back('}');
    std::string data = detail::require_ok_data(detail::rpc_raw("state_get", args));
    size_t i = detail::skip_ws(data, 0);
    if (i < data.size() && data.substr(i).starts_with("null")) return std::nullopt;
    std::string out;
    if (!detail::parse_str(data, i, out)) return std::nullopt;
    return out;
}

inline void state_put(std::string_view key, std::string_view value) {
    std::string args = "{\"key\":";
    detail::json_esc(args, key);
    args += ",\"value\":";
    detail::json_esc(args, value);
    args.push_back('}');
    (void)detail::require_ok_data(detail::rpc_raw("state_put", args));
}

inline bool state_del(std::string_view key) {
    std::string args = "{\"key\":";
    detail::json_esc(args, key);
    args.push_back('}');
    std::string data = detail::require_ok_data(detail::rpc_raw("state_del", args));
    return data.starts_with("true");
}

inline std::vector<std::string> state_keys() {
    return detail::data_str_array(detail::require_ok_data(detail::rpc_raw("state_keys", "{}")));
}

inline std::string artifact_write(std::string_view tag, std::string_view content, std::string_view ext = "log") {
    std::string args = "{\"tag\":";
    detail::json_esc(args, tag);
    args += ",\"content\":";
    detail::json_esc(args, content);
    args += ",\"ext\":";
    detail::json_esc(args, ext);
    args.push_back('}');
    std::string data = detail::require_ok_data(detail::rpc_raw("artifact_write", args));
    size_t p = detail::find_key(data, "path");
    std::string out;
    if (p != std::string_view::npos) detail::parse_str(data, p, out);
    return out;
}

inline std::string list_tools_json() {
    return detail::require_ok_data(detail::rpc_raw("list_tools", "{}"));
}

template <typename T>
inline void show(const T& value) {
    std::string s = ftl::debug_string(value);
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fputc('\n', stdout);
}

// Execute multiple zero-arg callables concurrently on native std::threads.
// Supports both value-returning and void callables, captures and rethrows exceptions safely.
template <typename... Fns>
inline auto parallel(Fns&&... fns) {
    constexpr size_t N = sizeof...(Fns);
    auto wrap_slot = []<typename T>() {
        if constexpr (std::is_void_v<T>) return std::optional<char>{};
        else return std::optional<T>{};
    };
    using Slots = std::tuple<decltype(wrap_slot.template operator()<std::invoke_result_t<std::decay_t<Fns>>>())...>;
    Slots slots;
    std::vector<std::exception_ptr> errors(N);
    std::vector<std::thread> threads;
    threads.reserve(N);
    try {
        auto launch = [&]<size_t... Is>(std::index_sequence<Is...>) {
            (threads.emplace_back([&slots, &errors, f = std::forward<Fns>(fns)]() mutable {
                 try {
                     using R = std::invoke_result_t<decltype(f)>;
                     if constexpr (std::is_void_v<R>) {
                         f();
                         std::get<Is>(slots).emplace(0);
                     } else {
                         std::get<Is>(slots).emplace(f());
                     }
                 } catch (...) {
                     errors[Is] = std::current_exception();
                 }
             }),
             ...);
        };
        launch(std::make_index_sequence<N>{});
    } catch (...) {
        for (auto& t : threads) {
            if (t.joinable()) t.join();
        }
        throw;
    }
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
    for (const auto& ep : errors) {
        if (ep) std::rethrow_exception(ep);
    }
    if constexpr ((std::is_void_v<std::invoke_result_t<std::decay_t<Fns>>> && ...)) {
        return;
    } else {
        auto unwrap = []<typename Opt>(Opt& o) { return std::move(*o); };
        return std::apply([&](auto&... s) { return std::make_tuple(unwrap(s)...); }, slots);
    }
}

}  // namespace cm
)CPP";

}  // namespace cm
