#include <signal.h>

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "config.hpp"
#include "daemon.hpp"
#include "fs_util.hpp"
#include "json.hpp"
#include "mcp.hpp"
#include "runner.hpp"

namespace {

void print_usage() {
    std::fputs(
        "ftlc-code-mode - fast C++23 Code Mode runtime powered by FTLC\n\n"
        "Usage:\n"
        "  ftlc-code-mode mcp [options]              Start MCP stdio server\n"
        "  ftlc-code-mode serve [options]            Start Unix-socket daemon\n"
        "  ftlc-code-mode eval [options] [code|-]    Evaluate C++23 code (uses daemon if running)\n"
        "  ftlc-code-mode check [options] [code|-]   Compile and link without running the cell\n"
        "  ftlc-code-mode def [options] [code|-]     Set/append session defs on daemon\n"
        "  ftlc-code-mode reset [options]            Reset session state/defs\n"
        "  ftlc-code-mode status [options]           Show daemon/engine status\n"
        "  ftlc-code-mode stop [options]             Stop running daemon\n\n"
        "Options:\n"
        "  -w, --workspace <dir>       Workspace root (default: .)\n"
        "      --ftlc <path>           Path to ftlc binary\n"
        "      --socket <path>         Daemon Unix socket path\n"
        "      --cache-dir <dir>       Build cache directory\n"
        "      --session <name>        Session name (default: default)\n"
        "      --opt <0|1|2|3|s|z>     Optimization level (default: 3)\n"
        "      --timeout-ms <ms>       Per-eval timeout (default: 30000)\n"
        "      --max-output-bytes <n>  Total output budget (default: 16384)\n"
        "      --hashline <mode>       off | opt-in | default (default: opt-in)\n"
        "      --allow-env <VAR>       Allow extra env var (repeatable)\n"
        "      --no-shell              Disable cm::sh()\n"
        "      --no-cache              Disable build cache\n"
        "      --diff-opt              Compare -O0 and -O<opt> runs\n"
        "      --wall                  Enable -Wall and -Wperf\n"
        "      --ubsan                 Enable -fsanitize=undefined\n"
        "      --reset                 Reset session before eval\n"
        "      --replace               Replace (not append) defs in 'def'\n"
        "  -f, --file <path>           Read code from file (for eval/check/def)\n"
        "      --json                  Print raw JSON output\n"
        "      --mcp-structured        Also emit structuredContent in MCP responses\n",
        stdout);
}

std::string read_stdin_all() {
    std::string out;
    char buf[8192];
    while (size_t n = std::fread(buf, 1, sizeof(buf), stdin)) {
        out.append(buf, n);
    }
    return out;
}

bool parse_pos_int64(const char* raw, int64_t& out) {
    if (!raw || !*raw) return false;
    char* end = nullptr;
    errno = 0;
    long long v = std::strtoll(raw, &end, 10);
    if (errno == ERANGE || end == raw || *end != '\0' || v <= 0) return false;
    out = static_cast<int64_t>(v);
    return true;
}

bool is_valid_opt(std::string_view o) {
    return o == "0" || o == "1" || o == "2" || o == "3" || o == "s" || o == "z";
}

}  // namespace

int main(int argc, char** argv) {
    // Ignore SIGPIPE so closed MCP stdout returns EPIPE instead of killing the process asynchronously.
    (void)signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        print_usage();
        return 2;
    }
    std::string_view sub(argv[1]);
    if (sub == "-h" || sub == "--help" || sub == "help") {
        print_usage();
        return 0;
    }

    cm::Config cfg;
    std::string session = "default";
    std::string opt_override;
    std::string code_file;
    bool timeout_from_cli = false;
    bool max_output_from_cli = false;
    bool json_out = false;
    bool diff_opt = false;
    bool wall = false;
    bool ubsan = false;
    bool reset_before = false;
    bool replace_defs = false;
    std::vector<std::string> pos_args;

    for (int i = 2; i < argc; ++i) {
        std::string_view a(argv[i]);
        auto need = [&](std::string_view flag) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %.*s\n", static_cast<int>(flag.size()), flag.data());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "-w" || a == "--workspace") cfg.workspace = need(a);
        else if (a == "--ftlc") cfg.ftlc_bin = need(a);
        else if (a == "--socket") cfg.socket_path = need(a);
        else if (a == "--cache-dir") cfg.cache_dir = need(a);
        else if (a == "--session") session = need(a);
        else if (a == "--opt") {
            opt_override = need(a);
            if (!is_valid_opt(opt_override)) {
                std::fprintf(stderr, "invalid --opt value '%s' (expected 0, 1, 2, 3, s, or z)\n", opt_override.c_str());
                return 2;
            }
        } else if (a == "--timeout-ms") {
            int64_t v = 0;
            if (!parse_pos_int64(need(a), v)) {
                std::fprintf(stderr, "invalid --timeout-ms (expected positive integer)\n");
                return 2;
            }
            cfg.timeout_ms = v;
            timeout_from_cli = true;
        } else if (a == "--max-output-bytes") {
            int64_t v = 0;
            if (!parse_pos_int64(need(a), v) || v < 256) {
                std::fprintf(stderr, "invalid --max-output-bytes (expected integer >= 256)\n");
                return 2;
            }
            cfg.max_output_bytes = static_cast<size_t>(v);
            max_output_from_cli = true;
        } else if (a == "--hashline") {
            if (!cm::parse_hashline_mode(need(a), cfg.hashline)) {
                std::fprintf(stderr, "invalid --hashline mode (expected off, opt-in, or default)\n");
                return 2;
            }
            cfg.hashline_from_cli = true;
        } else if (a == "--allow-env") cfg.allow_env.emplace_back(need(a));
        else if (a == "--no-shell") cfg.allow_shell = false;
        else if (a == "--no-cache") cfg.cache_enabled = false;
        else if (a == "--diff-opt") diff_opt = true;
        else if (a == "--wall") wall = true;
        else if (a == "--ubsan") ubsan = true;
        else if (a == "--reset") reset_before = true;
        else if (a == "--replace") replace_defs = true;
        else if (a == "-f" || a == "--file") code_file = need(a);
        else if (a == "--json") json_out = true;
        else if (a == "--mcp-structured") cfg.mcp_structured = true;
        else if (a == "-h" || a == "--help") {
            print_usage();
            return 0;
        } else if (a == "--") {
            for (int j = i + 1; j < argc; ++j) pos_args.emplace_back(argv[j]);
            break;
        } else if (a.size() > 1 && a.starts_with("-")) {
            std::fprintf(stderr, "unknown option: %.*s\n", static_cast<int>(a.size()), a.data());
            return 2;
        } else {
            pos_args.emplace_back(a);
        }
    }

    if (!opt_override.empty()) cfg.default_opt = opt_override;
    cfg.finalize();

    if (sub == "mcp") {
        return cm::mcp::serve_stdio(cfg);
    }
    if (sub == "serve") {
        return cm::daemon::serve(cfg);
    }
    if (sub == "stop") {
        cm::json::Value req = cm::json::Value::object();
        req.set("cmd", "stop");
        cm::json::Value resp;
        std::string err;
        if (!cm::daemon::send_request(cfg.socket_path, req, resp, err)) {
            std::fprintf(stderr, "ftlc-code-mode: daemon not running (%s)\n", err.c_str());
            return 1;
        }
        if (json_out) std::puts(cm::json::dump(resp).c_str());
        else if (resp.bool_or("ok")) std::puts("stopped");
        else std::fprintf(stderr, "ftlc-code-mode: %s\n", std::string(resp.str_or("error", "stop failed")).c_str());
        return resp.bool_or("ok") ? 0 : 1;
    }
    if (sub == "status") {
        cm::json::Value req = cm::json::Value::object();
        req.set("cmd", "status");
        cm::json::Value resp;
        std::string err;
        if (cm::daemon::send_request(cfg.socket_path, req, resp, err)) {
            if (json_out) std::puts(cm::json::dump(resp).c_str());
            else if (const auto* st = resp.get("status")) std::puts(cm::json::dump(*st).c_str());
            else std::puts(cm::json::dump(resp).c_str());
            return resp.bool_or("ok", true) ? 0 : 1;
        }
        cm::EvalEngine engine(cfg);
        std::puts(cm::json::dump(engine.status()).c_str());
        return 0;
    }
    if (sub == "reset") {
        cm::json::Value req = cm::json::Value::object();
        req.set("cmd", "reset");
        req.set("session", session);
        cm::json::Value resp;
        std::string err;
        if (!cm::daemon::send_request(cfg.socket_path, req, resp, err)) {
            std::fprintf(stderr, "ftlc-code-mode: daemon not running (%s)\n", err.c_str());
            return 1;
        }
        if (json_out) std::puts(cm::json::dump(resp).c_str());
        else if (resp.bool_or("ok")) std::puts("reset ok");
        else std::fprintf(stderr, "ftlc-code-mode: %s\n", std::string(resp.str_or("error", "reset failed")).c_str());
        return resp.bool_or("ok") ? 0 : 1;
    }
    if (sub == "def") {
        std::string code;
        std::string err;
        if (!code_file.empty()) {
            if (!cm::fs::read_file(code_file, code, err)) {
                std::fprintf(stderr, "ftlc-code-mode: %s\n", err.c_str());
                return 1;
            }
        } else if (!pos_args.empty() && pos_args[0] == "-") {
            code = read_stdin_all();
        } else if (!pos_args.empty()) {
            code = pos_args[0];
        } else {
            code = read_stdin_all();
        }
        cm::json::Value req = cm::json::Value::object();
        req.set("cmd", "def");
        req.set("session", session);
        req.set("code", code);
        req.set("append", !replace_defs);
        cm::json::Value resp;
        if (!cm::daemon::send_request(cfg.socket_path, req, resp, err)) {
            std::fprintf(stderr, "ftlc-code-mode: daemon not running (%s)\n", err.c_str());
            return 1;
        }
        std::puts(json_out ? cm::json::dump(resp).c_str() : "defs updated");
        return resp.bool_or("ok") ? 0 : 1;
    }
    if (sub == "eval" || sub == "check") {
        std::string code;
        std::string err;
        std::vector<std::string> cell_args;
        if (!code_file.empty()) {
            if (!cm::fs::read_file(code_file, code, err)) {
                std::fprintf(stderr, "ftlc-code-mode: %s\n", err.c_str());
                return 1;
            }
            cell_args = pos_args;
        } else if (!pos_args.empty() && pos_args[0] == "-") {
            code = read_stdin_all();
            for (size_t k = 1; k < pos_args.size(); ++k) cell_args.push_back(pos_args[k]);
        } else if (!pos_args.empty()) {
            code = pos_args[0];
            for (size_t k = 1; k < pos_args.size(); ++k) cell_args.push_back(pos_args[k]);
        } else {
            code = read_stdin_all();
        }

        cm::json::Value req = cm::json::Value::object();
        req.set("cmd", sub == "check" ? "check" : "eval");
        req.set("code", code);
        req.set("session", session);
        if (!opt_override.empty()) req.set("opt", opt_override);
        if (timeout_from_cli) req.set("timeout_ms", cfg.timeout_ms);
        if (max_output_from_cli) req.set("max_output_bytes", static_cast<int64_t>(cfg.max_output_bytes));
        req.set("reset", reset_before);
        req.set("diff_opt", diff_opt);
        req.set("cache", cfg.cache_enabled);
        req.set("wall", wall);
        req.set("ubsan", ubsan);
        if (!cell_args.empty()) {
            cm::json::Value av = cm::json::Value::array();
            for (const auto& a : cell_args) av.push(a);
            req.set("args", std::move(av));
        }

        cm::json::Value resp_j;
        cm::EvalResponse res;
        int connect_errno = 0;
        int64_t t_sec = std::clamp<int64_t>(cfg.timeout_ms / 1000, 1, 86400);
        int64_t wait_sec = diff_opt ? (2 * t_sec + 120) : (t_sec + std::max<int64_t>(t_sec, 60) + 60);
        if (!timeout_from_cli) wait_sec = std::max<int64_t>(wait_sec, 600);
        int recv_timeout_sec = static_cast<int>(std::min<int64_t>(wait_sec, 86400));
        if (cm::daemon::send_request(cfg.socket_path, req, resp_j, err, &connect_errno, recv_timeout_sec)) {
            res = cm::EvalResponse::from_json(resp_j);
        } else if (connect_errno == ENOENT || connect_errno == ECONNREFUSED) {
            cm::EvalEngine engine(cfg);
            cm::EvalRequest er;
            er.code = code;
            er.check = sub == "check";
            er.session = session;
            er.opt = cfg.default_opt;
            er.timeout_ms = cfg.timeout_ms;
            er.max_output_bytes = cfg.max_output_bytes;
            er.reset = reset_before;
            er.diff_opt = diff_opt;
            er.cache = cfg.cache_enabled;
            er.extra_check = wall;
            er.ubsan = ubsan;
            er.args = std::move(cell_args);
            res = engine.eval(er);
        } else {
            std::fprintf(stderr, "ftlc-code-mode: daemon request failed (%s); refusing unsafe standalone re-run\n",
                         err.c_str());
            return 1;
        }

        if (json_out) {
            std::string wire = cm::json::dump(res.to_json());
            std::puts(wire.c_str());
        } else {
            std::string text = res.format_text();
            std::fwrite(text.data(), 1, text.size(), stdout);
        }
        return res.ok ? 0 : 1;
    }

    std::fprintf(stderr, "unknown command: %.*s\n", static_cast<int>(sub.size()), sub.data());
    print_usage();
    return 2;
}
