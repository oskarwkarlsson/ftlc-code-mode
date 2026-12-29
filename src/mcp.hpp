#pragma once

#include <cstdio>
#include <iostream>
#include <string>

#include "json.hpp"
#include "runner.hpp"

namespace cm::mcp {

inline std::string build_eval_description(const Config& cfg) {
    std::string d =
        "Compile & execute C++23 code via FTLC (zero-dep static binary, content-addressed cache, -O3 default). "
        "Code without main() is wrapped in int main(). "
        "Preloaded <cm_prelude.hpp> provides: ";
    if (cfg.hashline != HashlineMode::Off) {
        d += "cm::read(path, start_line=0, end_line=0, hashed=-1), ";
    } else {
        d += "cm::read(path, start_line=0, end_line=0), ";
    }
    d += "cm::write(path, content), "
         "cm::edit(path, old, new, replace_all=false), ";
    if (cfg.hashline != HashlineMode::Off) {
        d += "cm::patch_lines(path, {{op, anchor, end, content}}), ";
    }
    d += "cm::glob(pattern, limit=200, info=nullptr), ";
    d += "cm::grep_json(pattern, path=\"\", glob=\"\", limit=100, hashed=-1, info=nullptr), ";
    d += "pass cm::SearchInfo* for info->truncated() or check stderr for incomplete searches, ";
    if (cfg.allow_shell) {
        d += "cm::sh(cmd, cwd=\"\", timeout_ms=0), ";
    }
    d += "cm::state_get(k)/state_put(k,v)/state_del(k)/state_keys(), "
         "cm::artifact_write(tag, content, ext=\"log\"), "
         "cm::parallel(fn1, fn2, ...), cm::show(val), ftl::sha256_hex(s). "
         "Env CM_ARTIFACT_DIR points to the managed artifact directory for binary outputs (e.g. PNG).";
    return d;
}

inline json::Value tool_definitions(const Config& cfg) {
    json::Value tools = json::Value::array();

    // ftlc_eval
    {
        json::Value props = json::Value::object();
        auto str_p = [](const char* desc) {
            json::Value p = json::Value::object();
            p.set("type", "string");
            p.set("description", desc);
            return p;
        };
        auto bool_p = [](const char* desc) {
            json::Value p = json::Value::object();
            p.set("type", "boolean");
            p.set("description", desc);
            return p;
        };
        auto int_p = [](const char* desc) {
            json::Value p = json::Value::object();
            p.set("type", "integer");
            p.set("description", desc);
            return p;
        };
        props.set("code", str_p("C++23 snippet or full program with main()."));
        props.set("session", str_p("Session name (default: 'default')."));
        props.set("opt", str_p("Optimization level: '0' (fastest build), '1', '2', '3' (default), 's', or 'z'."));
        props.set("timeout_ms", int_p("Execution timeout in milliseconds."));
        props.set("max_output_bytes", int_p("Per-call total output budget override (>= 256)."));
        props.set("reset", bool_p("Clear session state and defs before running."));
        props.set("diff_opt", bool_p("Run at -O0 and -O<opt> to detect UB differences."));
        props.set("cache", bool_p("Use content-addressed build cache (default: true)."));
        props.set("check", bool_p("Compile and link without execution. Must be a boolean (non-boolean/null rejected). Incompatible with reset and diff_opt."));
        props.set("wall", bool_p("Enable -Wall and -Wperf warnings."));
        props.set("ubsan", bool_p("Enable UBSan. Runtime reports fail evaluation. Run separately from diff_opt."));

        json::Value schema = json::Value::object();
        schema.set("type", "object");
        schema.set("properties", std::move(props));
        json::Value req = json::Value::array();
        req.push("code");
        schema.set("required", std::move(req));

        json::Value t = json::Value::object();
        t.set("name", "ftlc_eval");
        t.set("description", build_eval_description(cfg));
        t.set("inputSchema", std::move(schema));
        tools.push(std::move(t));
    }

    // ftlc_def
    {
        json::Value props = json::Value::object();
        json::Value code_p = json::Value::object();
        code_p.set("type", "string");
        code_p.set("description", "Shared C++23 structs/helpers/includes compiled into subsequent cells.");
        props.set("code", std::move(code_p));
        json::Value sess_p = json::Value::object();
        sess_p.set("type", "string");
        sess_p.set("description", "Session name (default: 'default').");
        props.set("session", std::move(sess_p));
        json::Value app_p = json::Value::object();
        app_p.set("type", "boolean");
        app_p.set("description", "Append to existing defs (default: true; false replaces).");
        props.set("append", std::move(app_p));

        json::Value schema = json::Value::object();
        schema.set("type", "object");
        schema.set("properties", std::move(props));
        json::Value req = json::Value::array();
        req.push("code");
        schema.set("required", std::move(req));

        json::Value t = json::Value::object();
        t.set("name", "ftlc_def");
        t.set("description", "Register persistent C++23 structs, functions, or includes for a session.");
        t.set("inputSchema", std::move(schema));
        tools.push(std::move(t));
    }

    // ftlc_reset
    {
        json::Value props = json::Value::object();
        json::Value sess_p = json::Value::object();
        sess_p.set("type", "string");
        sess_p.set("description", "Session name to reset (default: 'default').");
        props.set("session", std::move(sess_p));
        json::Value schema = json::Value::object();
        schema.set("type", "object");
        schema.set("properties", std::move(props));
        json::Value t = json::Value::object();
        t.set("name", "ftlc_reset");
        t.set("description", "Clear session KV state and registered defs.");
        t.set("inputSchema", std::move(schema));
        tools.push(std::move(t));
    }

    // ftlc_status
    {
        json::Value schema = json::Value::object();
        schema.set("type", "object");
        schema.set("properties", json::Value::object());
        json::Value t = json::Value::object();
        t.set("name", "ftlc_status");
        t.set("description", "Inspect FTLC version, workspace, cache dir, and session state summary.");
        t.set("inputSchema", std::move(schema));
        tools.push(std::move(t));
    }

    return tools;
}

inline bool write_response(const json::Value& resp) {
    std::string wire = json::dump(resp);
    wire.push_back('\n');
    if (std::fwrite(wire.data(), 1, wire.size(), stdout) != wire.size()) return false;
    return std::fflush(stdout) == 0;
}

inline json::Value rpc_result(const json::Value* id, json::Value result) {
    json::Value r = json::Value::object();
    r.set("jsonrpc", "2.0");
    r.set("id", id ? *id : json::Value(nullptr));
    r.set("result", std::move(result));
    return r;
}

inline json::Value rpc_error(const json::Value* id, int code, std::string msg) {
    json::Value e = json::Value::object();
    e.set("code", code);
    e.set("message", std::move(msg));
    json::Value r = json::Value::object();
    r.set("jsonrpc", "2.0");
    r.set("id", id ? *id : json::Value(nullptr));
    r.set("error", std::move(e));
    return r;
}

inline json::Value text_content(std::string text, bool is_error, const json::Value* structured = nullptr) {
    json::Value c = json::Value::object();
    c.set("type", "text");
    c.set("text", std::move(text));
    json::Value arr = json::Value::array();
    arr.push(std::move(c));
    json::Value res = json::Value::object();
    res.set("content", std::move(arr));
    if (is_error) res.set("isError", true);
    // Only attach structuredContent when explicitly requested (--mcp-structured)
    // to avoid doubling LLM context tokens.
    if (structured) res.set("structuredContent", *structured);
    return res;
}

inline bool read_mcp_line(std::string& out, size_t max_bytes = 32 * 1024 * 1024) {
    out.clear();
    int ch;
    while ((ch = std::fgetc(stdin)) != EOF) {
        if (ch == '\n') {
            if (!out.empty() && out.back() == '\r') out.pop_back();
            return true;
        }
        if (out.size() >= max_bytes) return false;
        out.push_back(static_cast<char>(ch));
    }
    if (!out.empty() && out.back() == '\r') out.pop_back();
    return !out.empty();
}

inline int serve_stdio(const Config& cfg) {
    EvalEngine engine(cfg);
    std::string line;
    while (read_mcp_line(line)) {
        if (line.empty()) continue;
        json::Value req;
        std::string err;
        if (!json::parse(line, req, err) || !req.is_object()) {
            if (!write_response(rpc_error(nullptr, -32700, "parse error: " + err))) break;
            continue;
        }
        const json::Value* id = req.get("id");
        std::string_view method = req.str_or("method");
        const json::Value* params = req.get("params");

        // JSON-RPC 2.0 notifications omit 'id' and must not receive a response.
        if (!id) continue;

        auto reply = [&](const json::Value& r) { return write_response(r); };

        if (method == "initialize") {
            json::Value caps = json::Value::object();
            caps.set("tools", json::Value::object());
            json::Value info = json::Value::object();
            info.set("name", "ftlc-code-mode");
            info.set("version", "0.1.0");
            json::Value res = json::Value::object();
            res.set("protocolVersion", "2024-11-05");
            res.set("capabilities", std::move(caps));
            res.set("serverInfo", std::move(info));
            if (!reply(rpc_result(id, std::move(res)))) break;
        } else if (method == "ping") {
            if (!reply(rpc_result(id, json::Value::object()))) break;
        } else if (method == "tools/list") {
            json::Value res = json::Value::object();
            res.set("tools", tool_definitions(cfg));
            if (!reply(rpc_result(id, std::move(res)))) break;
        } else if (method == "tools/call") {
            if (!params || !params->is_object()) {
                if (!reply(rpc_error(id, -32602, "missing params object"))) break;
                continue;
            }
            std::string_view name = params->str_or("name");
            const json::Value* args_ptr = params->get("arguments");
            if (args_ptr && !args_ptr->is_object()) {
                if (!reply(rpc_error(id, -32602, "'arguments' must be an object"))) break;
                continue;
            }
            json::Value empty = json::Value::object();
            const json::Value& args = args_ptr ? *args_ptr : empty;

            if (name == "ftlc_eval") {
                const json::Value* cv = args.get("code");
                if (!cv || !cv->is_string()) {
                    if (!reply(rpc_error(id, -32602, "missing string 'code'"))) break;
                    continue;
                }
                EvalRequest er;
                er.code = cv->s;
                er.session = std::string(args.str_or("session", "default"));
                er.opt = std::string(args.str_or("opt"));
                er.timeout_ms = args.int_or("timeout_ms", 0);
                if (const auto* mobv = args.get("max_output_bytes"); mobv && !mobv->is_null()) {
                    auto mob = args.opt_int("max_output_bytes");
                    if (!mob || *mob < 256) {
                        if (!reply(rpc_error(id, -32602, "invalid 'max_output_bytes' (expected integer >= 256)"))) break;
                        continue;
                    }
                    er.max_output_bytes = static_cast<size_t>(*mob);
                }
                if (const auto* check = args.get("check"); check && !check->is_bool()) {
                    if (!reply(rpc_error(id, -32602, "check must be a boolean"))) break;
                    continue;
                }
                er.check = args.bool_or("check");
                er.reset = args.bool_or("reset", false);
                er.diff_opt = args.bool_or("diff_opt", false);
                er.cache = args.bool_or("cache", true);
                er.extra_check = args.bool_or("wall", false);
                er.ubsan = args.bool_or("ubsan", false);
                EvalResponse out = engine.eval(er);
                bool sent = false;
                if (cfg.mcp_structured) {
                    json::Value s = out.to_json();
                    sent = reply(rpc_result(id, text_content(out.format_text(), !out.ok, &s)));
                } else {
                    sent = reply(rpc_result(id, text_content(out.format_text(), !out.ok)));
                }
                if (!sent) break;
            } else if (name == "ftlc_def") {
                const json::Value* cv = args.get("code");
                if (!cv || !cv->is_string()) {
                    if (!reply(rpc_error(id, -32602, "missing string 'code'"))) break;
                    continue;
                }
                std::string sess(args.str_or("session", "default"));
                bool append = args.bool_or("append", true);
                size_t total = engine.set_session_defs(sess, cv->s, append);
                if (!reply(rpc_result(id, text_content("defs updated (" + std::to_string(total) + " bytes)", false)))) break;
            } else if (name == "ftlc_reset") {
                std::string sess(args.str_or("session", "default"));
                engine.reset_session(sess);
                if (!reply(rpc_result(id, text_content("reset session '" + sess + "'", false)))) break;
            } else if (name == "ftlc_status") {
                json::Value st = engine.status();
                std::string summary = "ftlc=" + std::string(st.str_or("ftlc_version")) +
                                      " workspace=" + std::string(st.str_or("workspace")) +
                                      " cache=" + std::string(st.str_or("cache_dir")) +
                                      " hashline=" + std::string(st.str_or("hashline")) +
                                      " opt=-O" + std::string(st.str_or("default_opt")) +
                                      " budget=" + std::to_string(st.int_or("max_output_bytes")) + "B\n";
                if (const auto* s = st.get("sessions"); s && s->is_object()) {
                    for (const auto& [sname, sv] : s->obj) {
                        summary += "  session " + sname + ": state_keys=" + std::to_string(sv.int_or("state_keys")) +
                                   " defs=" + std::to_string(sv.int_or("defs_bytes")) + "B\n";
                    }
                }
                bool sent = false;
                if (cfg.mcp_structured) {
                    sent = reply(rpc_result(id, text_content(std::move(summary), false, &st)));
                } else {
                    sent = reply(rpc_result(id, text_content(std::move(summary), false)));
                }
                if (!sent) break;
            } else {
                if (!reply(rpc_error(id, -32601, "unknown tool: " + std::string(name)))) break;
            }
        } else {
            if (!reply(rpc_error(id, -32601, "method not found: " + std::string(method)))) break;
        }
    }
    return 0;
}

}  // namespace cm::mcp
