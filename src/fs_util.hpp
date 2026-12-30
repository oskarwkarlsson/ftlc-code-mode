#pragma once

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <ftl/sha256.h>

namespace cm::fs {

inline bool mkdir_p(const std::string& path, mode_t mode = 0700) {
    if (path.empty()) return false;
    std::string cur;
    cur.reserve(path.size());
    size_t i = 0;
    if (path[0] == '/') {
        cur.push_back('/');
        i = 1;
    }
    while (i <= path.size()) {
        size_t slash = path.find('/', i);
        std::string_view part =
            (slash == std::string::npos) ? std::string_view(path).substr(i) : std::string_view(path).substr(i, slash - i);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur.append(part);
            if (mkdir(cur.c_str(), mode) != 0) {
                if (errno != EEXIST) return false;
                struct stat st {};
                if (stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
            }
        }
        if (slash == std::string::npos) break;
        i = slash + 1;
    }
    return true;
}

// Create a private (0700) directory and verify it is a non-symlink directory owned by the current uid.
inline bool mkdir_p_private(const std::string& path) {
    if (!mkdir_p(path, 0700)) return false;
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) return false;
    if ((st.st_mode & 0077) != 0) (void)chmod(path.c_str(), 0700);
    return true;
}

inline std::string parent_dir(std::string_view path) {
    while (path.size() > 1 && path.back() == '/') path.remove_suffix(1);
    size_t slash = path.rfind('/');
    if (slash == std::string_view::npos) return ".";
    if (slash == 0) return "/";
    return std::string(path.substr(0, slash));
}

inline std::string join_path(std::string_view a, std::string_view b) {
    if (b.empty()) return std::string(a);
    if (b[0] == '/') return std::string(b);
    std::string out(a);
    if (!out.empty() && out.back() != '/') out.push_back('/');
    out.append(b);
    return out;
}

inline bool read_file(const std::string& path, std::string& out, std::string& err,
                      size_t max_bytes = 64 * 1024 * 1024, bool prefix_only = false) {
    // O_NONBLOCK prevents blocking forever on FIFOs/devices before fstat().
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        err = "cannot open '" + path + "': " + std::strerror(errno);
        return false;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0) {
        err = "cannot stat '" + path + "': " + std::strerror(errno);
        close(fd);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        err = "'" + path + "' is not a regular file";
        close(fd);
        return false;
    }
    out.clear();
    if (st.st_size > 0 && static_cast<size_t>(st.st_size) <= max_bytes) {
        out.reserve(static_cast<size_t>(st.st_size));
    }
    char buf[16384];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            err = "read failed on '" + path + "': " + std::strerror(errno);
            close(fd);
            return false;
        }
        if (n == 0) break;
        if (prefix_only && out.size() + static_cast<size_t>(n) >= max_bytes) {
            out.append(buf, max_bytes - out.size());
            break;
        }
        if (out.size() + static_cast<size_t>(n) > max_bytes) {
            err = "file exceeds max readable size (" + std::to_string(max_bytes) + " bytes)";
            close(fd);
            return false;
        }
        out.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    return true;
}

inline bool write_atomic(const std::string& path,
                         std::string_view data,
                         std::string& err,
                         mode_t mode = 0644,
                         bool preserve_mode = false) {
    if (preserve_mode) {
        struct stat st {};
        if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            mode = st.st_mode & 07777;
        }
    }
    std::string dir = parent_dir(path);
    if (!mkdir_p(dir, 0755)) {
        err = "cannot create directory '" + dir + "': " + std::strerror(errno);
        return false;
    }
    size_t slash = path.rfind('/');
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    // Prefix with '.' so concurrent evict_artifacts() skips in-flight temp files.
    std::string tmpl = (dir == "/" ? "/" : dir + "/") + "." + base + ".tmp.XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    int fd = mkostemp(buf.data(), O_CLOEXEC);
    if (fd < 0) {
        err = "cannot create temp file for '" + path + "': " + std::strerror(errno);
        return false;
    }
    (void)fchmod(fd, mode);
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            err = "write failed for '" + path + "': " + std::strerror(errno);
            close(fd);
            unlink(buf.data());
            return false;
        }
        off += static_cast<size_t>(n);
    }
    if (close(fd) != 0) {
        err = "close failed for '" + path + "': " + std::strerror(errno);
        unlink(buf.data());
        return false;
    }
    if (rename(buf.data(), path.c_str()) != 0) {
        err = "rename failed for '" + path + "': " + std::strerror(errno);
        unlink(buf.data());
        return false;
    }
    return true;
}

inline bool is_within(std::string_view root, std::string_view path) {
    if (root == "/") return !path.empty() && path[0] == '/';
    if (path == root) return true;
    return path.size() > root.size() && path.starts_with(root) && path[root.size()] == '/';
}

inline bool resolve_existing_confined(const std::string& workspace,
                                      const std::string& artifact_dir,
                                      std::string_view raw,
                                      bool allow_artifact,
                                      std::string& out,
                                      std::string& err) {
    std::string cand = join_path(workspace, raw);
    char rp[PATH_MAX];
    if (!realpath(cand.c_str(), rp)) {
        err = "path does not exist: " + std::string(raw);
        return false;
    }
    std::string real(rp);
    if (is_within(workspace, real)) {
        out = std::move(real);
        return true;
    }
    if (allow_artifact && !artifact_dir.empty()) {
        char arp[PATH_MAX];
        if (realpath(artifact_dir.c_str(), arp) && is_within(arp, real)) {
            out = std::move(real);
            return true;
        }
    }
    err = "path escapes workspace: " + std::string(raw);
    return false;
}

inline bool resolve_writable_confined(const std::string& workspace,
                                      std::string_view raw,
                                      std::string& out,
                                      std::string& err) {
    if (raw.empty()) {
        err = "empty path";
        return false;
    }
    std::string cand = join_path(workspace, raw);
    // Reject explicit parent escapes by walking up to nearest existing ancestor.
    std::string cur = cand;
    std::vector<std::string> tail;
    char rp[PATH_MAX];
    while (!realpath(cur.c_str(), rp)) {
        if (errno != ENOENT && errno != ENOTDIR) {
            err = "cannot resolve path '" + std::string(raw) + "': " + std::strerror(errno);
            return false;
        }
        size_t slash = cur.rfind('/');
        if (slash == std::string::npos) {
            err = "cannot resolve path '" + std::string(raw) + "'";
            return false;
        }
        std::string name = cur.substr(slash + 1);
        if (name == "..") {
            err = "path traversal rejected: " + std::string(raw);
            return false;
        }
        if (!name.empty() && name != ".") tail.push_back(std::move(name));
        cur = (slash == 0) ? "/" : cur.substr(0, slash);
        if (cur == "/" && !realpath(cur.c_str(), rp)) {
            err = "cannot resolve root";
            return false;
        }
    }
    std::string base(rp);
    if (!is_within(workspace, base)) {
        err = "path escapes workspace: " + std::string(raw);
        return false;
    }
    std::string final_path = base;
    for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        if (final_path.back() != '/') final_path.push_back('/');
        final_path += *it;
    }
    if (final_path == workspace || !is_within(workspace, final_path)) {
        err = "path escapes workspace or targets workspace root: " + std::string(raw);
        return false;
    }
    struct stat st {};
    if (lstat(final_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        err = "target path is a directory: " + std::string(raw);
        return false;
    }
    out = std::move(final_path);
    return true;
}

inline std::string rel_path(std::string_view workspace, std::string_view abs) {
    if (is_within(workspace, abs)) {
        if (abs.size() == workspace.size()) return ".";
        size_t off = workspace == "/" ? 1 : workspace.size() + 1;
        return std::string(abs.substr(off));
    }
    return std::string(abs);
}

// 2-hex-char FNV-1a hash of line content (strips trailing \r only).
inline std::string line_hash(std::string_view line) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    uint32_t h = 2166136261u;
    for (unsigned char c : line) {
        h ^= c;
        h *= 16777619u;
    }
    uint8_t byte = static_cast<uint8_t>((h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24)) & 0xFFu);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.push_back(kHex[(byte >> 4) & 0x0F]);
    out.push_back(kHex[byte & 0x0F]);
    return out;
}

inline std::vector<std::string_view> split_lines_keep(std::string_view text) {
    std::vector<std::string_view> lines;
    if (text.empty()) return lines;
    size_t start = 0;
    while (start < text.size()) {
        size_t nl = text.find('\n', start);
        if (nl == std::string_view::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, nl - start + 1));
        start = nl + 1;
    }
    return lines;
}

inline std::string_view strip_eol(std::string_view line) {
    if (!line.empty() && line.back() == '\n') line.remove_suffix(1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return line;
}

// Strip ANSI CSI/OSC escape sequences and collapse carriage-return progress overwrites.
inline std::string clean_terminal_output(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    size_t line_start = 0;
    bool pending_cr = false;
    for (size_t i = 0; i < raw.size();) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == 0x1B && i + 1 < raw.size()) {
            char next = raw[i + 1];
            if (next == '[') {
                i += 2;
                while (i < raw.size()) {
                    unsigned char t = static_cast<unsigned char>(raw[i++]);
                    if (t >= 0x40 && t <= 0x7E) break;
                }
                continue;
            }
            if (next == ']') {
                i += 2;
                while (i < raw.size()) {
                    if (raw[i] == '\a') {
                        ++i;
                        break;
                    }
                    if (raw[i] == 0x1B && i + 1 < raw.size() && raw[i + 1] == '\\') {
                        i += 2;
                        break;
                    }
                    ++i;
                }
                continue;
            }
        }
        if (c == '\r') {
            if (i + 1 < raw.size() && raw[i + 1] == '\n') {
                pending_cr = false;
                out.push_back('\n');
                line_start = out.size();
                i += 2;
                continue;
            }
            pending_cr = true;
            ++i;
            continue;
        }
        if (c == '\n') {
            pending_cr = false;
            out.push_back('\n');
            line_start = out.size();
            ++i;
            continue;
        }
        if (pending_cr) {
            out.resize(line_start);
            pending_cr = false;
        }
        out.push_back(static_cast<char>(c));
        ++i;
    }
    return out;
}

// Truncate on a UTF-8 + line boundary for clean head+tail previews.
inline std::string truncate_head_tail(std::string_view text, size_t max_bytes, size_t& omitted_bytes) {
    if (text.size() <= max_bytes) {
        omitted_bytes = 0;
        return std::string(text);
    }
    if (max_bytes < 96) {
        size_t cut = max_bytes;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
        omitted_bytes = text.size() - cut;
        return std::string(text.substr(0, cut));
    }
    // Reserve space for the omission marker so returned string stays <= max_bytes.
    constexpr size_t kMarkerReserve = 48;
    size_t content_budget = max_bytes - kMarkerReserve;
    size_t tail_budget = std::min<size_t>(content_budget / 3, 4096);
    size_t head_budget = content_budget - tail_budget;

    size_t head_end = text.rfind('\n', head_budget);
    if (head_end == std::string_view::npos || head_end < head_budget / 2) {
        head_end = head_budget;
        while (head_end > 0 && (static_cast<unsigned char>(text[head_end]) & 0xC0) == 0x80) --head_end;
    } else if (head_end < head_budget) {
        ++head_end;
    }

    size_t tail_pos = text.size() - tail_budget;
    size_t tail_nl = text.find('\n', tail_pos);
    if (tail_nl != std::string_view::npos && tail_nl + 1 < text.size()) {
        tail_pos = tail_nl + 1;
    } else {
        while (tail_pos < text.size() && (static_cast<unsigned char>(text[tail_pos]) & 0xC0) == 0x80) ++tail_pos;
    }
    if (tail_pos <= head_end) {
        tail_pos = text.size() - tail_budget;
        while (tail_pos < text.size() && (static_cast<unsigned char>(text[tail_pos]) & 0xC0) == 0x80) ++tail_pos;
    }
    if (tail_pos <= head_end) {
        size_t cut = std::min(content_budget, text.size());
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
        omitted_bytes = text.size() - cut;
        return std::string(text.substr(0, cut));
    }
    omitted_bytes = tail_pos - head_end;
    std::string marker = "\n... [" + std::to_string(omitted_bytes) + " bytes omitted] ...\n";
    std::string out;
    out.reserve(head_end + marker.size() + (text.size() - tail_pos));
    out.append(text.substr(0, head_end));
    out += marker;
    out.append(text.substr(tail_pos));
    return out;
}

// A cell can write explicit artifacts before the host spills its output.
// Keep those paths and earlier spills alive until this evaluation finishes.
struct ArtifactBatch {
    std::vector<std::string> paths;
    size_t bytes = 0;

    bool contains(const std::string& path) const {
        return std::find(paths.begin(), paths.end(), path) != paths.end();
    }
};

inline void evict_artifacts(const std::string& dir, size_t max_files, size_t max_total_bytes,
                            const ArtifactBatch* keep = nullptr) {
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    struct Entry {
        std::string path;
        int64_t mtime_ns;
        size_t size;
    };
    std::vector<Entry> items;
    size_t total = 0;
    while (struct dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st {};
        if (lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            int64_t ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
            size_t sz = static_cast<size_t>(st.st_size);
            items.push_back({std::move(p), ns, sz});
            total += sz;
        }
    }
    closedir(d);
    if (items.size() <= max_files && total <= max_total_bytes) return;
    std::sort(items.begin(), items.end(), [](const Entry& a, const Entry& b) {
        if (a.mtime_ns != b.mtime_ns) return a.mtime_ns < b.mtime_ns;
        return a.path.ends_with(".deps") && !b.path.ends_with(".deps");
    });
    size_t count = items.size();
    for (const auto& it : items) {
        if (count <= max_files && total <= max_total_bytes) break;
        if (keep && keep->contains(it.path)) continue;
        if (unlink(it.path.c_str()) == 0) {
            --count;
            total -= std::min(total, it.size);
        }
    }
}

inline std::string spill_artifact(const std::string& artifact_dir,
                                  ArtifactBatch& batch,
                                  std::string_view tag,
                                  std::string_view text,
                                  size_t max_files,
                                  size_t max_total_bytes,
                                  std::string_view ext = "log",
                                  bool* quota_exceeded = nullptr) {
    if (quota_exceeded) *quota_exceeded = false;
    mkdir_p(artifact_dir);
    std::string safe_ext;
    for (char c : ext) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            safe_ext.push_back(c);
            if (safe_ext.size() >= 8) break;
        }
    }
    if (safe_ext.empty()) safe_ext = "log";
    std::string h = ftl::sha256_hex(text).substr(0, 12);
    std::string path = artifact_dir + "/" + std::string(tag) + "-" + h + "." + safe_ext;
    bool existing = batch.contains(path);
    if (!existing && (batch.paths.size() >= max_files || text.size() > max_total_bytes - batch.bytes)) {
        if (quota_exceeded) *quota_exceeded = true;
        return "";
    }
    std::string err;
    if (!write_atomic(path, text, err, 0600)) return "";
    if (!existing) {
        batch.paths.push_back(path);
        batch.bytes += text.size();
    }
    evict_artifacts(artifact_dir, max_files, max_total_bytes, &batch);
    return access(path.c_str(), R_OK) == 0 ? path : "";
}

inline std::vector<std::string_view> split_segments(std::string_view s) {
    std::vector<std::string_view> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t slash = s.find('/', start);
        if (slash == std::string_view::npos) {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, slash - start));
        start = slash + 1;
    }
    return out;
}

inline bool match_glob(std::string_view pattern, std::string_view path) {
    if (pattern.empty()) return true;
    // Bare patterns without '/' (e.g. "*.hpp", "*.py") match the basename at any depth.
    if (!pattern.contains('/')) {
        std::string p(pattern);
        size_t slash = path.rfind('/');
        std::string_view base = (slash == std::string_view::npos) ? path : path.substr(slash + 1);
        std::string b(base);
        return fnmatch(p.c_str(), b.c_str(), FNM_PATHNAME) == 0;
    }
    auto pat_segs = split_segments(pattern);
    auto path_segs = split_segments(path);
    size_t m = pat_segs.size();
    size_t n = path_segs.size();
    // DP avoids exponential backtracking on repeated '**' segments and enforces '/' boundaries.
    std::vector<uint8_t> dp((m + 1) * (n + 1), 0);
    auto at = [&](size_t i, size_t j) -> uint8_t& { return dp[i * (n + 1) + j]; };
    at(0, 0) = 1;
    for (size_t i = 1; i <= m; ++i) {
        if (pat_segs[i - 1] == "**") at(i, 0) = at(i - 1, 0);
    }
    for (size_t i = 1; i <= m; ++i) {
        std::string pseg(pat_segs[i - 1]);
        bool is_starstar = (pseg == "**");
        for (size_t j = 1; j <= n; ++j) {
            if (is_starstar) {
                at(i, j) = (at(i - 1, j) || at(i, j - 1)) ? 1 : 0;
            } else if (at(i - 1, j - 1)) {
                std::string tseg(path_segs[j - 1]);
                if (fnmatch(pseg.c_str(), tseg.c_str(), FNM_PATHNAME) == 0) at(i, j) = 1;
            }
        }
    }
    return at(m, n) != 0;
}

inline bool is_ignored_dir(std::string_view name) {
    return name == ".git" || name == "target" || name == "node_modules" || name == "__pycache__" ||
           name == ".venv" || name == "venv" || name == ".cache" || name == ".pytest_cache" ||
           name == ".mypy_cache";
}

struct WalkStatus {
    bool limited = false;
    int64_t skipped = 0;
    std::string first_skipped;

    void skip(const std::string& path) {
        if (++skipped == 1) first_skipped = path;
    }
};

inline void walk_files(const std::string& cur, std::vector<std::string>& out, WalkStatus& status,
                       std::atomic<bool>* cancel = nullptr) {
    if (cancel && cancel->load(std::memory_order_relaxed)) return;
    DIR* d = opendir(cur.c_str());
    if (!d) {
        status.skip(cur);
        return;
    }
    std::vector<std::string> dirs;
    std::vector<std::string> files;
    size_t seen = 0;
    for (;;) {
        if ((++seen & 63) == 0 && cancel && cancel->load(std::memory_order_relaxed)) {
            closedir(d);
            return;
        }
        errno = 0;
        struct dirent* e = readdir(d);
        if (!e) {
            if (errno) status.skip(cur);
            break;
        }
        std::string_view name(e->d_name);
        if (name == "." || name == "..") continue;
        std::string full = cur + "/" + std::string(name);
        struct stat st {};
        if (lstat(full.c_str(), &st) != 0) {
            status.skip(full);
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (!is_ignored_dir(name)) dirs.push_back(std::move(full));
        } else if (S_ISREG(st.st_mode)) {
            files.push_back(std::move(full));
        }
    }
    closedir(d);
    if (cancel && cancel->load(std::memory_order_relaxed)) return;
    std::sort(files.begin(), files.end());
    for (auto& f : files) {
        if (out.size() >= 20000) {
            status.limited = true;
            return;
        }
        out.push_back(std::move(f));
    }
    std::sort(dirs.begin(), dirs.end());
    for (const auto& sub : dirs) {
        walk_files(sub, out, status, cancel);
        if (status.limited || (cancel && cancel->load(std::memory_order_relaxed))) return;
    }
}

}  // namespace cm::fs
