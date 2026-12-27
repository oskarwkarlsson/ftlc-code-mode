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
        "Preloaded <cm_prelude.hpp> provides: "
        "cm::read(path, start_line=0, end_line=0, hashed=-1), "
        "cm::write(path, content), "
        "cm::edit(path, old, new, replace_all=false), ";
    if (cfg.hashline != HashlineMode::Off) {
        d += "cm::patch_lines(path, {{op, anchor, end, content}}), ";
    }
    d += "cm::glob(pattern, limit=200), "
         "cm::grep_json(pattern, path=\"\", glob=\"\", limit=100, hashed=-1), ";
    if (cfg.allow_shell) {
        d += "cm::sh(cmd, cwd=\"\", timeout_ms=0), ";
    }
    d += "cm::state_get(k)/state_put(k,v)/state_del(k)/state_keys(), "
         "cm::artifact_write(tag, content), "
         "cm::parallel(fn1, fn2, ...), cm::show(val), ftl::sha256_hex(s).";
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
        props.set("opt", str_p("Optimization level: '0' (fastest build), '2', '3' (default), or 's'."));
        props.set("timeout_ms", int_p("Execution timeout in milliseconds."));
        props.set("reset", bool_p("Clear session state and defs before running."));
        props.set("diff_opt", bool_p("Run at -O0 and -O<opt> to detect UB differences."));
        props.set("cache", bool_p("Use content-addressed build cache (default: true)."));
        props.set("wall", bool_p("Enable -Wall warnings."));
        props.set("ubsan", bool_p("Enable -fsanitize=undefined."));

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

inline void write_response(const json::Value& resp) {
    std::string wire = json::dump(resp);
    wire.push_back('\n');
    std::fwrite(wire.data(), 1, wire.size(), stdout);
    std::fflush(stdout);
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

inline int serve_stdio(const Config& cfg) {
    EvalEngine engine(cfg);
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        json::Value req;
        std::string err;
        if (!json::parse(line, req, err) || !req.is_object()) {
            write_response(rpc_error(nullptr, -32700, "parse error: " + err));
            continue;
        }
        const json::Value* id = req.get("id");
        std::string_view method = req.str_or("method");
        const json::Value* params = req.get("params");

        if (method == "notifications/initialized" || method == "notifications/cancelled") {
            continue;
        }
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
            write_response(rpc_result(id, std::move(res)));
        } else if (method == "ping") {
            write_response(rpc_result(id, json::Value::object()));
        } else if (method == "tools/list") {
            json::Value res = json::Value::object();
            res.set("tools", tool_definitions(cfg));
            write_response(rpc_result(id, std::move(res)));
        } else if (method == "tools/call") {
            if (!params || !params->is_object()) {
                write_response(rpc_error(id, -32602, "missing params object"));
                continue;
            }
            std::string_view name = params->str_or("name");
            const json::Value* args_ptr = params->get("arguments");
            json::Value empty = json::Value::object();
            const json::Value& args = (args_ptr && args_ptr->is_object()) ? *args_ptr : empty;

            if (name == "ftlc_eval") {
                EvalRequest er;
                er.code = std::string(args.str_or("code"));
                er.session = std::string(args.str_or("session", "default"));
                er.opt = std::string(args.str_or("opt"));
                er.timeout_ms = args.int_or("timeout_ms", 0);
                er.reset = args.bool_or("reset", false);
                er.diff_opt = args.bool_or("diff_opt", false);
                er.cache = args.bool_or("cache", true);
                er.extra_check = args.bool_or("wall", false);
                er.ubsan = args.bool_or("ubsan", false);
                EvalResponse out = engine.eval(er);
                if (cfg.mcp_structured) {
                    json::Value s = out.to_json();
                    write_response(rpc_result(id, text_content(out.format_text(), !out.ok, &s)));
                } else {
                    write_response(rpc_result(id, text_content(out.format_text(), !out.ok)));
                }
            } else if (name == "ftlc_def") {
                std::string sess(args.str_or("session", "default"));
                std::string code(args.str_or("code"));
                bool append = args.bool_or("append", true);
                size_t total = engine.set_session_defs(sess, code, append);
                write_response(rpc_result(id, text_content("defs updated (" + std::to_string(total) + " bytes)", false)));
            } else if (name == "ftlc_reset") {
                std::string sess(args.str_or("session", "default"));
                engine.reset_session(sess);
                write_response(rpc_result(id, text_content("reset session '" + sess + "'", false)));
            } else if (name == "ftlc_status") {
                json::Value st = engine.status();
                std::string summary = "ftlc=" + std::string(st.str_or("ftlc_version")) +
                                      " workspace=" + std::string(st.str_or("workspace")) +
                                      " hashline=" + std::string(st.str_or("hashline")) +
                                      " opt=-O" + std::string(st.str_or("default_opt")) +
                                      " budget=" + std::to_string(st.int_or("max_output_bytes")) + "B\n";
                if (const auto* s = st.get("sessions"); s && s->is_object()) {
                    for (const auto& [sname, sv] : s->obj) {
                        summary += "  session " + sname + ": state_keys=" + std::to_string(sv.int_or("state_keys")) +
                                   " defs=" + std::to_string(sv.int_or("defs_bytes")) + "B\n";
                    }
                }
                if (cfg.mcp_structured) {
                    write_response(rpc_result(id, text_content(std::move(summary), false, &st)));
                } else {
                    write_response(rpc_result(id, text_content(std::move(summary), false)));
                }
            } else {
                write_response(rpc_error(id, -32601, "unknown tool: " + std::string(name)));
            }
        } else {
            if (id) write_response(rpc_error(id, -32601, "method not found: " + std::string(method)));
        }
    }
    return 0;
}

}  // namespace cm::mcp
