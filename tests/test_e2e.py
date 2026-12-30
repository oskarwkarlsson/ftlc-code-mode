#!/usr/bin/env python3
"""End-to-end test suite for ftlc-code-mode."""

import json
import os
import shutil
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = str(ROOT / "build" / "ftlc-code-mode")


def run_cli(args, workspace, cache_dir, sock=None, env_extra=None, input_text=None):
    cmd = [BIN, args[0], "--workspace", str(workspace), "--cache-dir", str(cache_dir)]
    if sock:
        cmd += ["--socket", str(sock)]
    cmd += args[1:]
    env = os.environ.copy()
    env["SECRET_API_KEY"] = "super-secret-xyz"
    if env_extra:
        env.update(env_extra)
    return subprocess.run(cmd, input=input_text, capture_output=True, text=True, env=env, timeout=30, check=False)


def eval_json(code, workspace, cache_dir, sock=None, extra=None, env_extra=None):
    args = ["eval", "--json"] + (extra or []) + [code]
    r = run_cli(args, workspace, cache_dir, sock=sock, env_extra=env_extra)
    assert r.stdout.strip(), f"empty stdout (rc={r.returncode}, stderr={r.stderr})"
    return r.returncode, json.loads(r.stdout)


def test_cold_and_cached(ws, cache):
    code = 'std::printf("sum=%d\\n", 19 + 23);'
    rc1, d1 = eval_json(code, ws, cache)
    assert rc1 == 0 and d1["ok"], d1
    assert d1["cache_hit"] is False
    assert d1["stdout"].strip() == "sum=42"

    rc2, d2 = eval_json(code, ws, cache)
    assert rc2 == 0 and d2["ok"], d2
    assert d2["cache_hit"] is True
    assert d2["stdout"].strip() == "sum=42"
    print(f"  [ok] cold ({d1['total_ms']}ms) -> cached ({d2['total_ms']}ms)")


def test_full_main_and_includes(ws, cache):
    code = """
#include <numeric>
#include <vector>
int main() {
    std::vector<int> v{1, 2, 3, 4, 5};
    std::printf("%d\\n", std::accumulate(v.begin(), v.end(), 0));
    return 0;
}
"""
    rc, d = eval_json(code, ws, cache)
    assert rc == 0 and d["stdout"].strip() == "15", d

    snippet = """#include <atomic>
#include <algorithm>
#include <vector>
std::vector<int> v{5, 1, 3};
std::sort(v.begin(), v.end());
cm::show(v);"""
    rc, d = eval_json(snippet, ws, cache)
    assert rc == 0 and d["stdout"].strip() == "[1, 3, 5]", d
    print("  [ok] full main() + snippet include hoisting + cm::show")


def test_diagnostics_and_fixits(ws, cache):
    code = 'int alpha_value = 7;\nstd::printf("%d\\n", alpha_vlaue);'
    rc, d = eval_json(code, ws, cache)
    assert rc != 0 and d["compile_failed"] is True, d
    assert d["diagnostics"], d
    first = d["diagnostics"][0]
    assert first["file"] == "cell", first
    assert first["line"] == 2, first
    assert first.get("fixit") == "alpha_value", first
    print(f"  [ok] diagnostics + fixit: line={first['line']} fix={first['fixit']}")


def test_loopback_tools_and_grep_cap(ws, cache):
    big_line = "needle " + ("x" * 2000) + " end\n"
    code = r'''
cm::write("src/a.txt", "line1\nline2 target\nline3\n");
cm::write("src/big.txt", R"(''' + big_line + r''')");
auto txt = cm::read("src/a.txt");
if (txt.find("target") == std::string::npos) return 1;
cm::edit("src/a.txt", "target", "updated");
auto files = cm::glob("src/*.txt");
auto hits = cm::grep_json("needle", "", "src/*.txt");
auto sh_res = cm::sh("printf '\\033[32mok\\033[0m\\nloading\\rdone\\n'");
std::printf("files=%zu|hits_len=%zu|sh=%s", files.size(), hits.size(), sh_res.text().c_str());
'''
    rc, d = eval_json(code, ws, cache)
    assert rc == 0 and d["ok"], d
    out = d["stdout"]
    assert "files=2" in out, out
    assert "ok\ndone" in out, out
    assert "\x1b[" not in out, out
    # grep cap prevents 2000-byte line from blowing up response
    assert "hits_len=" in out
    hits_len = int(out.split("hits_len=")[1].split("|")[0])
    assert hits_len < 600, f"grep line was not capped: {hits_len}"
    assert "updated" in (ws / "src" / "a.txt").read_text()
    print(f"  [ok] loopback write/read/edit/glob/grep(cap={hits_len}B)/sh(ANSI+CR clean)")


def test_hashline_and_stale_recovery(ws, cache):
    (ws / "h.txt").write_text("alpha\nbeta\ngamma\ndelta\n")
    code = r'''
auto hread = cm::read("h.txt", 1, 4, 1);
std::printf("READ:\n%s", hread.c_str());
// Parse anchor for line 2 ("beta")
size_t p = hread.find("2:");
size_t bar = hread.find('|', p);
std::string a2 = hread.substr(p, bar - p);
size_t p4 = hread.find("4:");
size_t bar4 = hread.find('|', p4);
std::string a4 = hread.substr(p4, bar4 - p4);
cm::patch_lines("h.txt", {
    {"replace", a2, "", "BETA"},
    {"insert_after", a4, "", "epsilon"},
});
// Now stale anchor should fail and return recovery context
try {
    cm::patch_lines("h.txt", {{"replace", a2, "", "oops"}});
    return 9;
} catch (const std::exception& e) {
    std::printf("STALE_OK:%s\n", std::string(e.what()).find("stale anchor") != std::string::npos ? "yes" : "no");
}
'''
    rc, d = eval_json(code, ws, cache)
    assert rc == 0 and d["ok"], d
    assert "STALE_OK:yes" in d["stdout"], d
    assert (ws / "h.txt").read_text() == "alpha\nBETA\ngamma\ndelta\nepsilon\n"
    print("  [ok] hashline atomic multi-op patch + stale-anchor recovery")


def test_security_confinement_and_env(ws, cache, outside_file):
    code = f'''
auto r1 = cm::sh("echo KEY=${{SECRET_API_KEY:-MISSING}}");
std::printf("SH=%s", r1.text().c_str());
const char* envv = std::getenv("SECRET_API_KEY");
std::printf("ENV=%s\\n", envv ? envv : "MISSING");
try {{
    cm::read("{outside_file}");
    std::printf("ESC=FAIL\\n");
}} catch (const std::exception&) {{
    std::printf("ESC=BLOCKED\\n");
}}
'''
    rc, d = eval_json(code, ws, cache)
    assert rc == 0 and d["ok"], d
    assert "SH=KEY=MISSING" in d["stdout"], d
    assert "ENV=MISSING" in d["stdout"], d
    assert "ESC=BLOCKED" in d["stdout"], d

    # Explicit --allow-env passes it through.
    rc2, d2 = eval_json('auto e = std::getenv("SECRET_API_KEY"); std::printf("%s\\n", e ? e : "MISSING");',
                        ws, cache, extra=["--allow-env", "SECRET_API_KEY"])
    assert rc2 == 0 and d2["stdout"].strip() == "super-secret-xyz", d2
    print("  [ok] workspace confinement + secret env scrubbing + --allow-env")


def test_timeout_and_artifact_spill(ws, cache):
    t0 = time.perf_counter()
    rc, d = eval_json("volatile int x = 0; for (;;) { x = x + 1; }", ws, cache, extra=["--timeout-ms", "200"])
    dt = time.perf_counter() - t0
    assert rc != 0 and d["timed_out"] is True, d
    assert dt < 5.0, f"timeout took too long: {dt:.2f}s"

    # Single total budget + artifact spill + readable back via cm::read
    rc, d = eval_json('for (int i = 0; i < 600; ++i) std::printf("row-%04d payload data line\\n", i);',
                      ws, cache, extra=["--max-output-bytes", "1024"])
    assert rc == 0 and d["ok"], d
    assert d.get("artifacts"), d
    art_path = d["artifacts"][0]
    assert Path(art_path).exists()
    assert len(d["stdout"]) < 1400, len(d["stdout"])
    rc2, d2 = eval_json(f'auto s = cm::read("{art_path}", 595, 600); std::printf("%s", s.c_str());', ws, cache)
    assert rc2 == 0 and "row-0599" in d2["stdout"], d2
    print(f"  [ok] timeout escalation ({dt*1000:.0f}ms) + artifact spill/read")


def test_parallel(ws, cache):
    code = r'''
auto [a, b, c] = cm::parallel(
    [] { return cm::sh("sleep 0.05 && echo A").text(); },
    [] { return cm::sh("sleep 0.05 && echo B").text(); },
    [] { long long s = 0; for (int i = 1; i <= 1000; ++i) s += i; return std::to_string(s); }
);
std::printf("%s|%s|%s\n", a.substr(0,1).c_str(), b.substr(0,1).c_str(), c.c_str());
'''
    rc, d = eval_json(code, ws, cache)
    assert rc == 0 and d["stdout"].strip() == "A|B|500500", d
    print("  [ok] cm::parallel native multi-threading")


def test_diff_opt(ws, cache):
    code = """
int main() {
    int x = 0x7fffffff;
    int y = (x + 1 > x) ? 1 : 0;
    std::printf("%d\\n", y);
    return 0;
}
"""
    rc, d = eval_json(code, ws, cache, extra=["--diff-opt"])
    assert rc == (0 if d["ok"] else 1) and d["exit_code"] in (0, 1), d
    print(f"  [ok] --diff-opt ran (ok={d['ok']}, mismatch={d['diff_opt_mismatch']})")


def test_daemon_state_and_defs(ws, cache, sock):
    proc = subprocess.Popen(
        [BIN, "serve", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(sock)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        for _ in range(50):
            if sock.exists():
                break
            time.sleep(0.02)
        assert sock.exists(), "daemon socket did not appear"

        # Register shared defs
        rdef = run_cli(["def", "inline int square(int x) { return x * x; }"], ws, cache, sock=sock)
        assert rdef.returncode == 0, rdef.stderr

        check = run_cli(["check", "--json", 'cm::state_put("sq", std::to_string(square(9)));'],
                        ws, cache, sock=sock)
        assert check.returncode == 0 and json.loads(check.stdout)["check"], check
        assert eval_json('return cm::state_get("sq") ? 1 : 0;', ws, cache, sock=sock)[0] == 0
        run_cli(["def", "inline int bad(int i){int a[2]={}; return a[i];}"], ws, cache, sock=sock)
        rc, san = eval_json('volatile int i=3; std::printf("%d",bad(i));', ws, cache,
                            sock=sock, extra=["--ubsan"])
        assert rc and san["ubsan_errors"] and "defs:" in san["stderr"], san

        # Cell 1 uses defs + stores state
        rc1, d1 = eval_json('cm::state_put("sq", std::to_string(square(9))); std::printf("saved\\n");',
                            ws, cache, sock=sock)
        assert rc1 == 0 and d1["state_set"] == ["sq"], d1

        # check --reset against a live daemon must fail without clearing state or defs.
        r_chk_rst = run_cli(["check", "--reset", "--json", "return square(2);"], ws, cache, sock=sock)
        assert r_chk_rst.returncode != 0 and not json.loads(r_chk_rst.stdout)["ok"], r_chk_rst.stdout
        rc_keep, d_keep = eval_json('std::printf("%d:%s\\n", square(3), cm::state_get("sq").value_or("NONE").c_str());',
                                    ws, cache, sock=sock)
        assert rc_keep == 0 and d_keep["stdout"].strip() == "9:81", d_keep

        # Direct socket eval carrying a "check" field is rejected as defense in depth.
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as raw_s:
            raw_s.connect(str(sock))
            raw_s.sendall(b'{"cmd":"eval","check":true,"code":"cm::write(\\"bad_raw\\",\\"x\\");"}\n')
            raw_resp = json.loads(raw_s.recv(4096).decode().strip())
        assert raw_resp["ok"] is False and "check" in raw_resp["error"], raw_resp
        assert not (ws / "bad_raw").exists()

        # Cell 2 reads state (no delta!)
        rc2, d2 = eval_json('std::printf("val=%s\\n", cm::state_get("sq").value_or("NONE").c_str());',
                            ws, cache, sock=sock)
        assert rc2 == 0 and d2["stdout"].strip() == "val=81", d2
        assert not d2.get("state_set") and not d2.get("state_del"), d2

        # A previous key removed after an update is a deletion, a transient key is not.
        rc, delta = eval_json(
            'cm::state_put("sq","2"); cm::state_del("sq");'
            'cm::state_put("tmp","0"); cm::state_del("tmp");',
            ws, cache, sock=sock,
        )
        assert rc == 0 and delta.get("state_del") == ["sq"] and not delta.get("state_set"), delta
        assert delta["state_total"] == 0
        rc, restored = eval_json('cm::state_put("sq","81");', ws, cache, sock=sock)
        assert rc == 0 and restored["state_set"] == ["sq"]

        # Headers in shared definitions must invalidate the same cell too.
        header = ws / "shared.hpp"
        header.write_text("constexpr int value=7;\n")
        assert run_cli(["def", f'#include "{header}"'], ws, cache, sock=sock).returncode == 0
        for value in (7, 9):
            header.write_text(f"constexpr int value={value};\n")
            rc, d = eval_json('std::printf("%d", value);', ws, cache, sock=sock)
            assert rc == 0 and d["stdout"] == str(value), d

        # Reset clears state and defs
        rr = run_cli(["reset"], ws, cache, sock=sock)
        assert rr.returncode == 0
        rc3, d3 = eval_json('std::printf("val=%s\\n", cm::state_get("sq").value_or("NONE").c_str());',
                            ws, cache, sock=sock)
        assert rc3 == 0 and d3["stdout"].strip() == "val=NONE", d3

        # Stop cleanly
        rs = run_cli(["stop"], ws, cache, sock=sock)
        assert rs.returncode == 0
        proc.wait(timeout=5)
        print("  [ok] daemon serve/def/state(delta-only)/reset/stop")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)


def test_mcp_stdio(ws, cache):
    def run_mcp(extra_args, requests):
        p = subprocess.Popen(
            [BIN, "mcp", "--workspace", str(ws), "--cache-dir", str(cache)] + extra_args,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        payload = "\n".join(json.dumps(r) for r in requests) + "\n"
        out, err = p.communicate(payload, timeout=30)
        assert p.returncode == 0, f"mcp failed: {err}"
        return [json.loads(line) for line in out.strip().splitlines()]

    reqs = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}},
        {"jsonrpc": "2.0", "method": "notifications/initialized"},
        {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
        {"jsonrpc": "2.0", "id": 3, "method": "tools/call",
         "params": {"name": "ftlc_def", "arguments": {"code": "inline int triple(int n){return n*3;}"}}},
        {"jsonrpc": "2.0", "id": 4, "method": "tools/call",
         "params": {"name": "ftlc_eval", "arguments": {"code": 'cm::state_put("t", std::to_string(triple(7))); std::printf("t=%d\\n", triple(7));'}}},
        {"jsonrpc": "2.0", "id": 5, "method": "tools/call", "params": {"name": "ftlc_status", "arguments": {}}},
    ]
    resps = run_mcp([], reqs)
    assert len(resps) == 5, resps
    names = [t["name"] for t in resps[1]["result"]["tools"]]
    assert names == ["ftlc_eval", "ftlc_def", "ftlc_reset", "ftlc_status"], names
    eval_res = resps[3]["result"]
    assert "structuredContent" not in eval_res, "should omit structuredContent by default!"
    assert "t=21" in eval_res["content"][0]["text"], eval_res
    assert "state +t" in eval_res["content"][0]["text"], eval_res

    # With --mcp-structured, structuredContent IS included.
    resps2 = run_mcp(["--mcp-structured"], [reqs[4]])
    assert "structuredContent" in resps2[0]["result"], resps2
    assert "check" in resps[1]["result"]["tools"][0]["inputSchema"]["properties"]
    probe = {"code": 'cm::write("unexpected", "ran");', "check": True}
    calls = [
        {"jsonrpc": "2.0", "id": i, "method": "tools/call",
         "params": {"name": "ftlc_eval", "arguments": args}}
        for i, args in enumerate([
            probe,
            dict(probe, check="yes"),
            dict(probe, check=None),
            dict(probe, diff_opt=True),
            {"code": "return 0;", "ubsan": True, "diff_opt": True},
        ], 1)
    ]
    checked, invalid, null_check, conflict, ubsan_conflict = run_mcp(["--mcp-structured"], calls)
    assert checked["result"]["structuredContent"]["check"]
    assert invalid["error"]["code"] == -32602 and null_check["error"]["code"] == -32602
    assert conflict["result"]["isError"] and ubsan_conflict["result"]["isError"]
    assert not (ws / "unexpected").exists()
    print("  [ok] MCP stdio (no duplicate structuredContent by default, opt-in works)")


def test_cleanup_and_sigterm(ws, cache, sock):
    # Check an isolated XDG_RUNTIME_DIR so prior runs cannot affect the assertion.
    rt = ws.parent / "rt"
    rt.mkdir(exist_ok=True)
    env_rt = {"XDG_RUNTIME_DIR": str(rt)}
    rc1, d1 = eval_json('std::printf("ok\\n");', ws, cache, env_extra=env_rt)
    assert rc1 == 0 and d1["ok"], d1
    rc2, d2 = eval_json('int x = ;', ws, cache, env_extra=env_rt)
    assert rc2 != 0 and d2["compile_failed"], d2
    rc3, d3 = eval_json('int main(){ return 0; }', ws, cache, extra=["--diff-opt"], env_extra=env_rt)
    assert rc3 == 0 and d3["ok"], d3
    leftover = list(rt.rglob("cell-*.cpp"))
    assert not leftover, f"leaked cell source files: {leftover}"
    # A legacy daemon uses the unversioned header in the runtime root.
    headers = list(rt.rglob("cm_prelude.hpp"))
    assert len(headers) == 1 and headers[0].parent.name.startswith("src-"), headers
    legacy = headers[0].parent.parent / "cm_prelude.hpp"
    legacy.write_text("#error legacy header\n")
    rc, d = eval_json('cm::glob("*.txt");', ws, cache, extra=["--no-cache"], env_extra=env_rt)
    assert rc == 0 and legacy.read_text() == "#error legacy header\n", d

    # SIGTERM must stop daemon cleanly and unlink daemon.sock
    proc = subprocess.Popen(
        [BIN, "serve", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(sock)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        for _ in range(50):
            if sock.exists():
                break
            time.sleep(0.02)
        assert sock.exists(), "daemon socket did not appear"
        proc.terminate()
        rc = proc.wait(timeout=5)
        assert rc == 0, f"expected clean exit on SIGTERM, got {rc}"
        assert not sock.exists(), "stale daemon.sock left behind after SIGTERM"
        print("  [ok] zero leaked cell-*.cpp files + clean SIGTERM socket unlink")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)


def test_hardening_regressions(ws, cache, sock):
    # 1. patch_lines overlap rejection (insert_after inside delete range & non-adjacent overlapping deletes)
    (ws / "ov.txt").write_text("l1\nl2\nl3\nl4\nl5\nl6\n")
    code_ov = r'''
auto h = cm::read("ov.txt", 1, 6, 1);
auto anc = [&](int ln) {
    std::string pfx = std::to_string(ln) + ":";
    size_t p = h.find(pfx);
    size_t bar = h.find('|', p);
    return h.substr(p, bar - p);
};
try {
    cm::patch_lines("ov.txt", {{"delete", anc(2), anc(5), ""}, {"insert_after", anc(2), "", "x"}});
    return 1;
} catch (const std::exception&) {}
try {
    cm::patch_lines("ov.txt", {{"delete", anc(5), anc(5), ""}, {"insert_after", anc(4), "", ""}, {"delete", anc(3), anc(6), ""}});
    return 2;
} catch (const std::exception&) {}
std::printf("OV=BLOCKED\n");
'''
    rc, d = eval_json(code_ov, ws, cache)
    assert rc == 0 and "OV=BLOCKED" in d["stdout"], d
    assert (ws / "ov.txt").read_text() == "l1\nl2\nl3\nl4\nl5\nl6\n"

    # 2. write_atomic preserves +x permission on edit
    script = ws / "run.sh"
    script.write_text("#!/bin/sh\necho one\n")
    os.chmod(script, 0o755)
    rc, d = eval_json('cm::edit("run.sh", "one", "two");', ws, cache)
    assert rc == 0 and (os.stat(script).st_mode & 0o777) == 0o755, d

    # 3. write(".") rejected (cannot target workspace root / parent temp file)
    rc, d = eval_json('try { cm::write(".", "x"); return 1; } catch (const std::exception&) { std::printf("DOT=BLOCKED\\n"); }', ws, cache)
    assert rc == 0 and "DOT=BLOCKED" in d["stdout"], d

    # 4. FIFO read rejected without hanging
    fifo = ws / "myfifo"
    if not fifo.exists():
        os.mkfifo(fifo)
    rc, d = eval_json('try { cm::read("myfifo"); return 1; } catch (const std::exception&) { std::printf("FIFO=BLOCKED\\n"); }',
                      ws, cache, extra=["--timeout-ms", "1000"])
    assert rc == 0 and "FIFO=BLOCKED" in d["stdout"], d

    # 5. Trailing lone \r does not erase the line
    rc, d = eval_json('auto s = cm::sh("printf \'status: OK\\\\r\'").text(); std::printf("%s\\n", s.c_str());', ws, cache)
    assert rc == 0 and d["stdout"].strip() == "status: OK", d

    # 6. Background grandchild holding pipes open still respects timeout_ms
    t0 = time.perf_counter()
    rc, d = eval_json('auto r = cm::sh("sh -c \'sleep 30 &\'", "", 250); std::printf("to=%d\\n", r.timed_out ? 1 : 0);',
                      ws, cache, extra=["--timeout-ms", "2000"])
    dt = time.perf_counter() - t0
    assert rc == 0 and "to=1" in d["stdout"] and dt < 3.0, (dt, d)

    # 7. Cell timeout cancels in-flight cm::sh immediately (does not hang 30s)
    t0 = time.perf_counter()
    rc, d = eval_json('cm::sh("sleep 30", "", 30000);', ws, cache, extra=["--timeout-ms", "250"])
    dt = time.perf_counter() - t0
    assert rc != 0 and d["timed_out"] is True and dt < 3.0, (dt, d)

    # 8. cm::parallel actually runs host tool calls concurrently AND handles throwing/void lambdas
    t0 = time.perf_counter()
    rc, d = eval_json(r'''
#include <atomic>
auto [a, b] = cm::parallel(
    [] { return cm::sh("sleep 0.25 && echo A").text(); },
    [] { return cm::sh("sleep 0.25 && echo B").text(); }
);
bool caught = false;
try {
    cm::parallel(
        [] { return cm::read("no_such_file_xyz"); },
        [] { return std::string("ok"); }
    );
} catch (const std::exception&) {
    caught = true;
}
std::atomic<int> void_done{0};
cm::parallel([&] { void_done.fetch_add(1); }, [&] { void_done.fetch_add(2); });
std::printf("par=%d|%d|%d\n", a[0]=='A', caught, void_done.load());
''', ws, cache)
    dt = time.perf_counter() - t0
    assert rc == 0 and "par=1|1|3" in d["stdout"] and dt < 0.45, (dt, d)

    # 9. has_main_function handles digit separators, raw strings, comments, qualified calls
    rc, d = eval_json('constexpr int N = 1\'000;\nint main /*c*/ () { std::printf("%d\\n", N); return 0; }', ws, cache)
    assert rc == 0 and d["stdout"].strip() == "1000", d
    rc, d = eval_json('const char* s = R"(main())";\nstd::printf("%s\\n", s);', ws, cache)
    assert rc == 0 and d["stdout"].strip() == "main()", d

    # 10. --wall still emits warnings on repeat run (cache bypassed)
    wall_code = 'int unused_var_xyz = 1; return 0;'
    rc1, d1 = eval_json(wall_code, ws, cache, extra=["--wall"])
    rc2, d2 = eval_json(wall_code, ws, cache, extra=["--wall"])
    assert rc1 == 0 and rc2 == 0 and d2["cache_hit"] is False and d2.get("diagnostics"), (d1, d2)

    # 11. CLI validation & CLI > env precedence for --hashline
    r_bad = run_cli(["eval", "--timout-ms", "100", "return 0;"], ws, cache)
    assert r_bad.returncode == 2
    r_neg = run_cli(["eval", "--timeout-ms", "-5", "return 0;"], ws, cache)
    assert r_neg.returncode == 2
    r_opt = run_cli(["eval", "--opt", "bogus", "return 0;"], ws, cache)
    assert r_opt.returncode == 2
    rc, d = eval_json('std::printf("%s\\n", cm::read("h.txt", 1, 1).c_str());',
                      ws, cache, extra=["--hashline", "default"], env_extra={"FTLC_CM_HASHLINE": "off"})
    assert rc == 0 and d["stdout"].startswith("1:"), d

    # 12. Strict total output budget (including trailer)
    rc, d = eval_json('for (int i = 0; i < 400; ++i) std::printf("row-%04d payload line\\n", i);',
                      ws, cache, extra=["--max-output-bytes", "1024"])
    assert rc == 0 and len(d["stdout"]) <= 1024, (len(d["stdout"]), d["stdout"])

    # 13. Duplicate daemon serve refuses to steal live socket
    proc = subprocess.Popen(
        [BIN, "serve", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(sock)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        for _ in range(50):
            if sock.exists():
                break
            time.sleep(0.02)
        dup = run_cli(["serve"], ws, cache, sock=sock)
        assert dup.returncode != 0, "second serve should refuse to steal live socket"
        # First daemon must still be alive and responding
        rs = run_cli(["status"], ws, cache, sock=sock)
        assert rs.returncode == 0
        run_cli(["stop"], ws, cache, sock=sock)
        proc.wait(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)

    # 14. Defs error maps to file="defs", not cell:1
    proc2 = subprocess.Popen(
        [BIN, "serve", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(sock)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        for _ in range(50):
            if sock.exists():
                break
            time.sleep(0.02)
        run_cli(["def", "--replace", "int broken_def( { return 1; }"], ws, cache, sock=sock)
        rc, d = eval_json("return 0;", ws, cache, sock=sock)
        assert rc != 0 and d["compile_failed"] and d["diagnostics"][0]["file"] == "defs", d
        run_cli(["reset"], ws, cache, sock=sock)
        rc, d = eval_json("return 0;", ws, cache, sock=sock)
        assert rc == 0 and d["ok"], d
        run_cli(["stop"], ws, cache, sock=sock)
        proc2.wait(timeout=5)
    finally:
        if proc2.poll() is None:
            proc2.kill()
            proc2.wait(timeout=5)

    # 15. MCP rejects missing code, ignores empty CRLF, and suppresses notification responses
    p = subprocess.Popen(
        [BIN, "mcp", "--workspace", str(ws), "--cache-dir", str(cache)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    reqs = [
        {"jsonrpc": "2.0", "method": "ping"},  # notification: NO response
        {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "ftlc_eval", "arguments": {}}},
        {"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": "ftlc_eval", "arguments": "bad"}},
    ]
    out, _ = p.communicate("\r\n" + "\r\n".join(json.dumps(r) for r in reqs) + "\r\n", timeout=15)
    lines = [json.loads(x) for x in out.strip().splitlines()]
    assert len(lines) == 2 and all("error" in x for x in lines), lines

    # 16. Bare glob (*.txt) matches nested files in glob & grep_json
    rc, d = eval_json(r'''
auto g = cm::glob("*.txt");
auto h = cm::grep_json("updated", "", "*.txt");
std::printf("bare=%zu|%d\n", g.size(), h.find("src/a.txt") != std::string::npos ? 1 : 0);
''', ws, cache)
    assert rc == 0 and "bare=" in d["stdout"] and "|1" in d["stdout"], d

    # 17. Complex regex error does NOT crash host daemon/MCP server
    rc, d = eval_json(r'''
cm::write("rx.txt", std::string(40, 'a') + "X\n");
try {
    auto r = cm::grep_json(R"((a+)\1+b)", "rx.txt");
    std::printf("rx=done:%zu\n", r.size());
} catch (const std::exception& e) {
    std::printf("rx=caught\n");
}
''', ws, cache)
    assert rc == 0 and "rx=" in d["stdout"], d

    # 18. patch_lines same-line insert_before + insert_after preserves order (BEFORE, L2, AFTER)
    (ws / "ord.txt").write_text("L1\nL2\nL3\n")
    rc, d = eval_json(r'''
auto h = cm::read("ord.txt", 1, 3, 1);
size_t p = h.find("2:");
std::string a2 = h.substr(p, h.find('|', p) - p);
cm::patch_lines("ord.txt", {
    {"insert_before", a2, "", "BEFORE"},
    {"insert_after", a2, "", "AFTER"},
});
''', ws, cache)
    assert rc == 0 and (ws / "ord.txt").read_text() == "L1\nBEFORE\nL2\nAFTER\nL3\n", (d, (ws / "ord.txt").read_text())

    # 19. artifact_write ext param (.svg) + CM_ARTIFACT_DIR env var + #if 0 ... #else main()
    rc, d = eval_json(r'''
auto p = cm::artifact_write("chart", "<svg/>", "svg");
const char* ad = std::getenv("CM_ARTIFACT_DIR");
std::printf("ext=%d|env=%d\n", p.ends_with(".svg") ? 1 : 0, (ad && *ad) ? 1 : 0);
''', ws, cache)
    assert rc == 0 and d["stdout"].strip() == "ext=1|env=1", d

    rc, d = eval_json('#if 0\nint nope;\n#else\nint main() { std::printf("else_ok\\n"); return 0; }\n#endif\n', ws, cache)
    assert rc == 0 and d["stdout"].strip() == "else_ok", d

    # 20. Subnormal/underflowing float in raw JSON is accepted & SIGPIPE restored for child pipelines
    p_sub = subprocess.Popen(
        [BIN, "mcp", "--workspace", str(ws), "--cache-dir", str(cache)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    sub_req = '{"jsonrpc":"2.0","id":1,"method":"ping","params":{"eps":5e-324,"tiny":1e-400}}'
    out_sub, _ = p_sub.communicate(sub_req + "\n", timeout=10)
    assert "error" not in json.loads(out_sub), out_sub

    rc, d = eval_json('auto r = cm::sh("yes | head -n 3", "", 2000); std::printf("%d|%d|%zu\\n", r.ok ? 1 : 0, r.timed_out ? 1 : 0, r.stderr_str.size());',
                      ws, cache)
    assert rc == 0 and d["stdout"].strip() == "1|0|0", d

    # 21. Per-eval --max-output-bytes override, daemon default preservation, and MCP validation
    proc_mob = subprocess.Popen(
        [BIN, "serve", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(sock)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        for _ in range(50):
            if sock.exists():
                break
            time.sleep(0.02)
        rc, d = eval_json('for (int i = 0; i < 400; ++i) std::printf("row-%04d payload line\\n", i);',
                          ws, cache, sock=sock, extra=["--max-output-bytes", "1024"])
        assert rc == 0 and len(d["stdout"]) <= 1024, (len(d["stdout"]), d["stdout"])
        run_cli(["stop"], ws, cache, sock=sock)
        proc_mob.wait(timeout=5)
    finally:
        if proc_mob.poll() is None:
            proc_mob.kill()
            proc_mob.wait(timeout=5)

    # Reverse direction: daemon started with custom defaults is NOT clobbered by plain CLI eval
    proc_def = subprocess.Popen(
        [BIN, "serve", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(sock),
         "--max-output-bytes", "1024", "--opt", "0"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        for _ in range(50):
            if sock.exists():
                break
            time.sleep(0.02)
        rc, d = eval_json('for (int i = 0; i < 400; ++i) std::printf("row-%04d payload line\\n", i);',
                          ws, cache, sock=sock)
        assert rc == 0 and len(d["stdout"]) <= 1024 and d["opt"] == "0", (len(d["stdout"]), d["opt"])
        run_cli(["stop"], ws, cache, sock=sock)
        proc_def.wait(timeout=5)
    finally:
        if proc_def.poll() is None:
            proc_def.kill()
            proc_def.wait(timeout=5)

    # MCP respects max_output_bytes and rejects invalid (< 256) with -32602
    p_mob = subprocess.Popen(
        [BIN, "mcp", "--workspace", str(ws), "--cache-dir", str(cache)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    mob_reqs = [
        {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
         "params": {"name": "ftlc_eval", "arguments": {"code": 'for (int i=0;i<400;++i) std::printf("row-%04d payload\\n", i);', "max_output_bytes": 1024}}},
        {"jsonrpc": "2.0", "id": 2, "method": "tools/call",
         "params": {"name": "ftlc_eval", "arguments": {"code": "return 0;", "max_output_bytes": 100}}},
    ]
    out_mob, _ = p_mob.communicate("\n".join(json.dumps(r) for r in mob_reqs) + "\n", timeout=15)
    mob_resps = [json.loads(x) for x in out_mob.strip().splitlines()]
    assert len(mob_resps) == 2
    assert len(mob_resps[0]["result"]["content"][0]["text"].encode()) <= 1024, mob_resps[0]
    assert mob_resps[1].get("error", {}).get("code") == -32602, mob_resps[1]

    print("  [ok] all 21 regression checks verified")


def test_header_changes(ws, cache):
    inner = ws / "value.hpp"
    outer = ws / "outer.hpp"
    outer.write_text(f'#include "{inner}"\n')
    code = f'#include "{outer}"\nstd::printf("%d", rate);'
    for value in (7, 9):
        inner.write_text(f"constexpr int rate={value};\n")
        rc, d = eval_json(code, ws, cache)
        assert rc == 0 and d["stdout"] == str(value), d
    asset = ws / "payload.txt"
    code = (
        'extern "C" const char blob[]; '
        f'asm(".data\\nblob: .incbin \\"{asset}\\"\\n.byte 0\\n.text"); '
        'int main(){std::printf("%s",blob);}'
    )
    for data in ("AAAA", "BBBB"):
        asset.write_text(data)
        rc, d = eval_json(code, ws, cache)
        assert rc == 0 and d["stdout"] == data, d
    print("  [ok] transitive header and inline assembly asset changes")


def test_diagnostic_retention(ws, cache):
    code = "int alpha_value=1; int b=alpha_valu;\n" + "\n".join(
        f"int gamma_{i}=1; int z{i}=gamm_{i};" for i in range(3)
    )
    rc, d = eval_json(code, ws, cache, extra=["--max-output-bytes", "1024"])
    assert rc != 0
    fixes = [item["fixit"] for item in d["diagnostics"] if item.get("fixit")]
    assert fixes == ["alpha_value", "gamma_0", "gamma_1", "gamma_2"], d

    warnings = "\n".join(f"int unused_{i};" for i in range(27))
    rc, d = eval_json(warnings + '\nstd::puts("ran");', ws, cache, extra=["--wall"])
    assert rc == 0 and "ran" in d["stdout"], d
    report = Path(d["artifacts"][0]).read_text().splitlines()
    assert len(d["diagnostics"]) == 26 and len(report) > 25
    assert f"{len(report)-25} more diagnostics omitted" in d["diagnostics"][-1]["message"]

    header = ws / "bad.hpp"
    header.write_text("\n" * 11 + 'static_assert(false,"' + "q" * 900 + '");\n')
    rc, d = eval_json(f'#include "{header}"\nint x=1;', ws, cache, extra=["--max-output-bytes", "1024"])
    first = d["diagnostics"][0]
    assert rc != 0 and first["file"] == str(header) and first["line"] == 12, d

    # bd-lll.4: At 1024 bytes, a long overload note followed by a typo must retain
    # both primary messages and the typo's fixit (spilling full notes to the artifact).
    long_sym = "long_sym_" + "a" * 300
    note_and_typo = (
        f"void {long_sym}(int a, int b);\n"
        f"void {long_sym}(double a, double b);\n"
        f"void {long_sym}(const char* a, const char* b);\n"
        "int alpha_value = 7;\n"
        f"int main() {{ {long_sym}(); return alpha_vlaue; }}\n"
    )
    r_nt = run_cli(["check", "--json", "--max-output-bytes", "1024", note_and_typo], ws, cache)
    d_nt = json.loads(r_nt.stdout)
    assert r_nt.returncode != 0 and d_nt["compile_failed"], d_nt
    diags_nt = [item for item in d_nt["diagnostics"] if item["severity"] == "error"]
    assert len(diags_nt) == 2, d_nt
    assert any(item.get("fixit") == "alpha_value" for item in diags_nt), d_nt
    assert d_nt.get("artifacts") and Path(d_nt["artifacts"][0]).exists(), d_nt
    r_nt_txt = run_cli(["check", "--max-output-bytes", "1024", note_and_typo], ws, cache)
    assert r_nt_txt.returncode != 0 and len(r_nt_txt.stdout.encode()) <= 1024, len(r_nt_txt.stdout.encode())
    assert "alpha_value" in r_nt_txt.stdout, r_nt_txt.stdout

    # Verify strict budget compliance at 256 bytes even with bulky notes/typo and invalid UTF-8 bytes.
    r_256 = run_cli(["check", "--max-output-bytes", "256", note_and_typo], ws, cache)
    assert r_256.returncode != 0 and len(r_256.stdout.encode()) <= 256 and r_256.stdout.endswith("]\n"), r_256.stdout
    bad_utf8_hdr = ws / "bad_utf8.hpp"
    bad_utf8_hdr.write_bytes(b'static_assert(false, "' + b'\xff' * 300 + b'");\n')
    r_u8 = run_cli(["check", "--max-output-bytes", "256", f'#include "{bad_utf8_hdr}"\nint x=1;'], ws, cache)
    assert r_u8.returncode != 0 and len(r_u8.stdout.encode()) <= 256 and r_u8.stdout.endswith("]\n"), r_u8.stdout
    print("  [ok] complete fixits, diagnostic count and header locations")


def test_output_integrity(ws, cache):
    for mib in (5, 17):
        code = f'std::printf("%sEND",std::string({mib}*1024*1024,65).c_str());'
        rc, d = eval_json(code, ws, cache)
        assert rc == 0, d
        artifact = Path(d["artifacts"][0]).read_bytes()
        if mib == 5:
            assert artifact == b"A" * (5 * 1024**2) + b"END"
            assert "full stdout" in d["stdout"]
        else:
            assert len(artifact) == 16 * 1024**2
            assert d["stdout_dropped_bytes"] == 1024**2 + 3
            assert "partial stdout" in d["stdout"] and "full stdout" not in d["stdout"]

    both = 'std::printf("%s",std::string(2000,65).c_str()); std::fprintf(stderr,"%s",std::string(2000,66).c_str());'
    rc, d = eval_json(both, ws, cache, extra=["--max-output-bytes", "256"])
    assert rc == 0 and len((d["stdout"] + d["stderr"]).encode()) <= 256, d
    assert [Path(a).read_text() for a in d["artifacts"]] == ["A" * 2000, "B" * 2000]
    diagnostic = 'static_assert(false,"' + "a" * 1200 + '");'
    rc, d = eval_json(diagnostic, ws, cache, extra=["--max-output-bytes", "256"])
    assert rc != 0 and "a" * 1200 in Path(d["artifacts"][0]).read_text()

    failure = r"""
std::printf("%s", std::string(17*1024*1024,65).c_str());
for(int i=0;i<3000;i++) std::fprintf(stderr,"err line %d\n",i);
return 1;
"""
    rc, d = eval_json(failure, ws, cache)
    assert rc != 0 and "full stderr" in d["stderr"] and not d.get("stderr_dropped_bytes")
    log = next(Path(a) for a in d["artifacts"] if Path(a).name.startswith("stderr-"))
    assert log.read_text() == "".join(f"err line {i}\n" for i in range(3000))

    quota = r"""
auto first = cm::artifact_write("first","a");
for(int i=1;i<64;i++) cm::artifact_write(std::to_string(i),"x");
if(cm::artifact_write("first","a") != first) return 2;
try { cm::artifact_write("extra","x"); return 1; }
catch(const std::exception& e) { std::printf("%s",e.what()); }
"""
    rc, d = eval_json(quota, ws, cache)
    assert rc == 0 and "64 files" in d["stdout"] and "16777216 bytes" in d["stdout"], d

    code = 'auto p=cm::artifact_write("mine","precious"); std::printf("%s",std::string(16*1024*1024,65).c_str());'
    rc, d = eval_json(code, ws, cache)
    assert rc == 0 and "partial stdout" in d["stdout"]
    directory = Path(d["artifacts"][0]).parent
    assert next(directory.glob("mine-*.log")).read_text() == "precious"
    assert sum(f.stat().st_size for f in directory.iterdir() if f.is_file()) <= 16 * 1024**2

    invalid = 'std::printf("%s", std::string(200,255).c_str());'
    rc, d = eval_json(invalid, ws, cache, extra=["--max-output-bytes", "256"])
    assert rc == 0 and Path(d["artifacts"][0]).read_bytes() == b"\xff" * 200
    cells = [diagnostic, both, 'cm::state_put(std::string(1024,65),"x");',
             'for(int i=0;i<500;++i) std::printf("€");',
             invalid, ('std::printf("%s",std::string(5000,65).c_str());'
                       'cm::state_put(std::string(100,(char)0xff),"x");')]
    requests = [
        {"jsonrpc": "2.0", "id": i, "method": "tools/call",
         "params": {"name": "ftlc_eval", "arguments": {"code": code, "max_output_bytes": 256}}}
        for i, code in enumerate(cells)
    ]
    r = run_cli(["mcp"], ws, cache, input_text="".join(json.dumps(q) + "\n" for q in requests))
    replies = [json.loads(line)["result"] for line in r.stdout.splitlines()]
    assert len(replies) == len(cells) and replies[0]["isError"], replies
    assert all(not reply.get("isError") for reply in replies[1:]), replies
    for reply in replies:
        text = reply["content"][0]["text"]
        assert 0 < len(text.encode()) <= 256 and text.endswith("]\n"), text
    print("  [ok] large artifacts, explicit loss, strict MCP byte limits")


def test_search_completeness(ws, cache):
    for i in range(3):
        (ws / f"search-{i}.txt").write_text("needle\n")
    with (ws / "oversize.txt").open("xb") as f:
        f.write(b"x" * 8192)
        f.truncate(8 * 1024**2 + 1)
    with (ws / "oversize.bin").open("xb") as f:
        f.truncate(8 * 1024**2 + 1)
    code = """
cm::SearchInfo info;
auto files = cm::glob("search-*.txt", 2, &info);
if (files.size()!=2 || !info.more_matches || info.walk_limited) return 1;
cm::glob("search-*.txt", 3, &info);
if (info.truncated()) return 2;
cm::grep_json("needle", "", "search-*.txt", 2, -1, &info);
if (!info.more_matches) return 3;
cm::grep_json("needle", "", "search-*.txt", 3, -1, &info);
if (info.truncated()) return 4;
cm::grep_json("needle", "oversize.txt", "", 100, -1, &info);
if (info.skipped != 1 || !info.truncated() || info.first_skipped != "oversize.txt") return 5;
cm::grep_json("needle", "oversize.bin", "", 100, -1, &info);
if (info.truncated() || !info.first_skipped.empty()) return 6;
cm::grep_json("needle", "oversize.txt");
cm::glob("search-*.txt", 2);
cm::grep_json("needle", "", "search-*.txt", 2);
"""
    rc, d = eval_json(code, ws, cache)
    assert rc == 0 and d["stderr"].count("match limit") == 2, d
    assert 'first="oversize.txt"' in d["stderr"]
    # One extra path distinguishes a full walk from a clipped one.
    many = ws / "many"
    many.mkdir()
    for i in range(20000):
        (many / str(i)).touch()
    rc, d = eval_json('cm::grep_json("x","many","*.absent");', ws, cache)
    assert rc == 0 and not d["stderr"], d
    (many / "extra").touch()
    rc, d = eval_json('cm::glob("*.absent"); cm::grep_json("x","","*.absent");', ws, cache)
    assert rc == 0 and d["stderr"].count("20000-file limit") == 2, d
    print("  [ok] search limits, exact fits and walk limits")


def test_vetting_round1_regressions(ws, cache, sock):
    # 1. patch_lines preserves caller order for multiple insert_after / insert_before on same anchor.
    (ws / "multi_ins.txt").write_text("L1\nL2\nL3\n")
    rc, d = eval_json(r'''
auto h = cm::read("multi_ins.txt", 1, 3, 1);
size_t p = h.find("2:");
std::string a2 = h.substr(p, h.find('|', p) - p);
cm::patch_lines("multi_ins.txt", {
    {"insert_before", a2, "", "B1"},
    {"insert_before", a2, "", "B2"},
    {"insert_after", a2, "", "A1"},
    {"insert_after", a2, "", "A2"},
});
''', ws, cache)
    assert rc == 0 and (ws / "multi_ins.txt").read_text() == "L1\nB1\nB2\nL2\nA1\nA2\nL3\n", (d, (ws / "multi_ins.txt").read_text())

    # 2. Relative --cache-dir and relative --ftlc work when --workspace differs from CWD.
    rel_base = ws.parent / "relcwd"
    rel_base.mkdir(exist_ok=True)
    ftlc_real = Path(shutil.which(os.environ.get("FTLC_BIN") or "ftlc") or Path.home() / ".local/bin/ftlc").resolve()
    rel_ftlc = rel_base / "local_ftlc"
    if not rel_ftlc.exists():
        rel_ftlc.symlink_to(ftlc_real)
    r_rel = subprocess.run(
        [BIN, "eval", "--json", "--workspace", str(ws), "--cache-dir", "./relcache",
         "--ftlc", "./local_ftlc", 'std::puts("rel-ok");'],
        cwd=str(rel_base), capture_output=True, text=True, timeout=30, check=False,
    )
    assert r_rel.returncode == 0 and json.loads(r_rel.stdout)["stdout"].strip() == "rel-ok", (r_rel.stdout, r_rel.stderr)
    assert (rel_base / "relcache").is_dir()

    # 3. has_main_function handles L'"', u'{', u8'{', and u8R"(...)" raw strings.
    rc, d = eval_json('wchar_t q = L\'"\'; char16_t b = u\'{\';\nint main() { std::printf("%d%d\\n", q==\'"\', b==\'{\'); return 0; }', ws, cache)
    assert rc == 0 and d["stdout"].strip() == "11", d
    rc, d = eval_json('const auto* s = u8R"( " int main() {} " )"; std::puts(reinterpret_cast<const char*>(s));', ws, cache)
    assert rc == 0 and "int main()" in d["stdout"], d

    # 4. 16 MiB artifact_write succeeds over loopback RPC (not dropped by 16 MiB raw wire cap).
    rc, d = eval_json('auto p = cm::artifact_write("full16m", std::string(16 * 1024 * 1024, \'A\')); std::puts(p.c_str());', ws, cache)
    assert rc == 0 and d["ok"] and Path(d["stdout"].strip()).stat().st_size == 16 * 1024 * 1024, d

    # 5. Unsaved invalid UTF-8 output under full artifact quota reports nonzero stdout_dropped_bytes and single marker.
    code_utf8_drop = (
        'for (int i = 0; i < 64; ++i) cm::artifact_write("q" + std::to_string(i), "x");\n'
        'std::string bad(150, static_cast<char>(0xff));\n'
        'std::fwrite(bad.data(), 1, bad.size(), stdout);'
    )
    rc, d = eval_json(code_utf8_drop, ws, cache, extra=["--max-output-bytes", "256"])
    assert rc == 0 and d["ok"] and d.get("stdout_dropped_bytes", 0) > 0, d
    assert d["stdout"].count("bytes omitted") <= 1, d

    # 6. Huge timeout_ms clamps safely instead of overflowing steady_clock nanoseconds.
    rc, d = eval_json('std::puts("big-tmo-ok");', ws, cache, extra=["--timeout-ms", "9223372036854775807"])
    assert rc == 0 and d["ok"] and d["stdout"].strip() == "big-tmo-ok", d

    # 7. clean_terminal_output preserves text before \r\x1b[0m\n, \r\x1b[0m, and \r\r\n.
    rc, d = eval_json(r'''
auto s1 = cm::sh("printf 'status: OK\\r\\033[0m\\n'").text();
auto s2 = cm::sh("printf 'status: OK\\r\\033[0m'").text();
auto s3 = cm::sh("printf 'hello\\r\\r\\n'").text();
std::printf("%s|%s|%s", s1.c_str(), s2.c_str(), s3.c_str());
''', ws, cache)
    assert rc == 0 and d["stdout"] == "status: OK\n|status: OK|hello\n", repr(d["stdout"])

    # 8. CLI forwards positional cell arguments after '--' and MCP rejects fractional max_output_bytes.
    r_args = run_cli(["eval", "--json", 'int main(int argc, char** argv){ std::printf("%d:%s\\n", argc, argv[1]); return 0; }', "--", "hello"], ws, cache)
    assert r_args.returncode == 0 and json.loads(r_args.stdout)["stdout"].strip() == "2:hello", (r_args.stdout, r_args.stderr)
    p_frac = subprocess.Popen(
        [BIN, "mcp", "--workspace", str(ws), "--cache-dir", str(cache)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    out_frac, _ = p_frac.communicate(json.dumps({
        "jsonrpc": "2.0", "id": 1, "method": "tools/call",
        "params": {"name": "ftlc_eval", "arguments": {"code": "return 0;", "max_output_bytes": 256.9}}
    }) + "\n", timeout=10)
    assert json.loads(out_frac).get("error", {}).get("code") == -32602, out_frac

    # 9. SIGTERM to daemon cancels an in-flight long-running cell promptly.
    sig_sock = ws.parent / "sig-cancel.sock"
    proc = subprocess.Popen(
        [BIN, "serve", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(sig_sock)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        for _ in range(100):
            if sig_sock.exists():
                break
            time.sleep(0.01)
        assert sig_sock.exists()
        cli_p = subprocess.Popen(
            [BIN, "eval", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(sig_sock),
             "--timeout-ms", "30000", 'cm::sh("sleep 30", "", 30000);'],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        time.sleep(0.25)
        t0 = time.perf_counter()
        proc.terminate()
        rc_d = proc.wait(timeout=5)
        dt = time.perf_counter() - t0
        cli_p.wait(timeout=5)
        assert rc_d == 0 and dt < 3.0, (rc_d, dt)
        assert not sig_sock.exists()
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
    print("  [ok] Round 1 vetting regressions (patch_lines order, relative dirs, has_main, 16MiB RPC, UTF-8 loss, timeout clamp, CR+ANSI, CLI args, SIGTERM cancel)")


def test_compiler_swap(ws, cache, sock):
    # Use two real compiler files, even when only one release is installed.
    original = Path(shutil.which(os.environ.get("FTLC_BIN") or "ftlc") or
                    Path.home() / ".local/bin/ftlc").resolve()
    alternate = ws.parent / "alternate"
    if "FTLC_TEST_OTHER" in os.environ:
        alternate = Path(os.environ["FTLC_TEST_OTHER"]).resolve()
    else:
        shutil.copy2(original, alternate)
    link = ws.parent / "compiler"
    link.symlink_to(original)
    for mode in ("serve", "mcp"):
        cmd = [BIN, mode, "--workspace", str(ws), "--cache-dir", str(cache),
               "--socket", str(sock), "--ftlc", str(link), "--mcp-structured"]
        with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True) as proc:
            try:
                if mode == "serve":
                    for _ in range(100):
                        if sock.exists():
                            break
                        time.sleep(0.01)
                    assert sock.exists()
                code = f'std::puts("swap-{mode}");'
                for i, compiler in enumerate([original, alternate, alternate, original]):
                    pending = ws.parent / "pending"
                    pending.symlink_to(compiler)
                    pending.replace(link)
                    version = subprocess.check_output([compiler, "--version"], text=True).strip()
                    if mode == "serve":
                        rc, d = eval_json(code, ws, cache, sock=sock)
                        assert rc == 0
                        status = json.loads(run_cli(["status"], ws, cache, sock=sock).stdout)
                    else:
                        def request(name, args, request_id):
                            call = {"jsonrpc": "2.0", "id": request_id, "method": "tools/call",
                                    "params": {"name": name, "arguments": args}}
                            print(json.dumps(call), file=proc.stdin, flush=True)
                            return json.loads(proc.stdout.readline())["result"]["structuredContent"]

                        d = request("ftlc_eval", {"code": code}, 2*i)
                        status = request("ftlc_status", {}, 2*i+1)
                    assert status["ftlc_version"] == version, status
                    assert d["ok"] and d["cache_hit"] == (i >= 2), (mode, i, d)
            finally:
                if mode == "serve":
                    run_cli(["stop"], ws, cache, sock=sock)
                proc.stdin.close()
                proc.wait(timeout=5)
    print("  [ok] live compiler replacement and rollback in MCP and daemon")


def test_check_and_runtime_reports(ws, cache):
    code = 'cm::write("after-check", "ran");'
    for hit in (False, True):
        r = run_cli(["check", "--json", code], ws, cache)
        d = json.loads(r.stdout)
        assert d["ok"] and d["check"] and d["cache_hit"] == hit and d["run_ms"] == 0
        assert not (ws / "after-check").exists()
    assert eval_json(code, ws, cache)[1]["cache_hit"]
    assert (ws / "after-check").read_text() == "ran"
    for flag in ["--diff-opt", "--reset"]:
        assert run_cli(["check", flag, code], ws, cache).returncode != 0
    r = run_cli(["check", "--json", 'extern int missing();\nint main(){return missing();}'], ws, cache)
    err = json.loads(r.stdout)["diagnostics"][0]
    assert r.returncode and err["notes"][0]["line"] == 2 and err["notes"][0]["file"] == "cell", err
    for size in ("256", "1024"):
        r = run_cli(["check", "--max-output-bytes", size, 'std::map<int,int> x;'], ws, cache)
        assert r.returncode and "<map>" in r.stdout and len(r.stdout.encode()) <= int(size)
    perf = 'std::string s; for(int i=0;i<100;i++) s=s+"a"; std::puts(s.c_str());'
    r = run_cli(["check", "--wall", "--json", perf], ws, cache)
    warning = next(d for d in json.loads(r.stdout)["diagnostics"] if d.get("flag") == "-Wstring-concat-loop")
    assert warning["help"] and warning["fixits"][0]["file"] == "cell"
    unsafe = 'int a[2]={};\nvolatile int i=3;\nstd::printf("%d",a[i]);'
    for hit in (False, True):
        rc, d = eval_json(unsafe, ws, cache, extra=["--ubsan"])
        assert rc and not d["ok"] and d["exit_code"] == 0 and d["ubsan_errors"] == 1, d
        assert "cell:3:" in d["stderr"] and d["cache_hit"] == hit, d
    header = ws / "ub.hpp"
    header.write_text("inline int bad(int i){int a[2]={};return a[i];}")
    rc, d = eval_json(f'#include "{header}"\nvolatile int i=3; std::printf("%d",bad(i));',
                      ws, cache, extra=["--ubsan"])
    assert rc and d["ubsan_errors"] and f"{header}:1:" in d["stderr"], d

    # bd-lll.4: Cold and warm checks/evals with default warnings must both report warnings,
    # while clean programs with program stderr still cache cleanly and preserve program stderr.
    default_warn = 'int unused_default_warn = 42; std::fprintf(stderr, "prog-warn\\n");'
    for attempt in (1, 2):
        rc_c = run_cli(["check", "--json", default_warn], ws, cache)
        dc = json.loads(rc_c.stdout)
        assert rc_c.returncode == 0 and dc["ok"] and dc["cache_hit"] is False, (attempt, dc)
        assert dc.get("diagnostics") and any(item["severity"] == "warning" for item in dc["diagnostics"]), dc
    for attempt in (1, 2):
        rc_e, de = eval_json(default_warn, ws, cache)
        assert rc_e == 0 and de["ok"] and de["cache_hit"] is False, (attempt, de)
        assert de.get("diagnostics") and "prog-warn" in de["stderr"], de

    clean_prog_err = 'std::fprintf(stderr, "clean-prog-stderr\\n"); std::puts("ok");'
    for hit in (False, True):
        rc_p, dp = eval_json(clean_prog_err, ws, cache)
        assert rc_p == 0 and dp["ok"] and dp["cache_hit"] == hit, dp
        assert dp["stderr"].strip() == "clean-prog-stderr" and not dp.get("diagnostics"), dp

    # bd-lll.4: An older daemon that does not recognize the distinct "check" wire command
    # must reject check cleanly without executing code or falling back to standalone eval.
    old_sock = ws.parent / "old-daemon.sock"
    if old_sock.exists():
        old_sock.unlink()
    received = []
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(old_sock))
    srv.listen(4)
    srv.settimeout(5.0)

    def serve_one():
        conn, _ = srv.accept()
        with conn:
            data = b""
            while b"\n" not in data:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                data += chunk
            req = json.loads(data.decode())
            received.append(req)
            cmd = req.get("cmd", "")
            resp = {"ok": False, "error": f"unknown daemon cmd: {cmd}"}
            conn.sendall((json.dumps(resp) + "\n").encode())

    th = threading.Thread(target=serve_one, daemon=True)
    th.start()
    try:
        r_old = run_cli(["check", "--json", 'cm::write("old-daemon-ran", "nope");'],
                        ws, cache, sock=old_sock)
        th.join(timeout=5.0)
    finally:
        srv.close()
        if old_sock.exists():
            old_sock.unlink()
    assert r_old.returncode != 0, r_old
    assert received and received[0].get("cmd") == "check", received
    assert "unknown daemon cmd: check" in r_old.stdout, r_old.stdout
    assert not (ws / "old-daemon-ran").exists()
    print("  [ok] compile-only checks, linked notes, performance warnings and UBSan locations")


def test_ubsan_stderr_handling(ws, cache):
    # 1. Single write vs 2050 x 8192B writes before UB (with newlines, without newlines, and at 16 MiB boundary).
    one_write = (
        'std::string chunk(8192, \'x\'); chunk.back() = \'\\n\';\n'
        'std::fwrite(chunk.data(), 1, chunk.size(), stderr); std::fflush(stderr);\n'
        'int a[2] = {}; volatile int i = 3; std::printf("%d\\n", a[i]);'
    )
    rc, d = eval_json(one_write, ws, cache, extra=["--ubsan"])
    assert rc != 0 and not d["ok"] and d["exit_code"] == 0 and d["ubsan_errors"] == 1, d
    assert not d.get("stderr_dropped_bytes") and "cell:3:" in d["stderr"], d

    overflow_nl = (
        'std::string chunk(8192, \'x\'); chunk.back() = \'\\n\';\n'
        'for (int n = 0; n < 2050; ++n) std::fwrite(chunk.data(), 1, chunk.size(), stderr);\n'
        'std::fflush(stderr);\n'
        'int a[2] = {}; volatile int i = 3; std::printf("%d\\n", a[i]);'
    )
    rc, d = eval_json(overflow_nl, ws, cache, extra=["--ubsan"])
    assert rc != 0 and not d["ok"] and d["exit_code"] == 0 and d["ubsan_errors"] == 1, d
    assert d.get("stderr_dropped_bytes", 0) > 0, d
    assert "cell:4:" in d.get("error", ""), d

    overflow_single_line = (
        'std::string chunk(8192, \'y\');\n'
        'for (int n = 0; n < 2050; ++n) std::fwrite(chunk.data(), 1, chunk.size(), stderr);\n'
        'std::fflush(stderr);\n'
        'int a[2] = {}; volatile int i = 3; std::printf("%d\\n", a[i]);'
    )
    rc, d = eval_json(overflow_single_line, ws, cache, extra=["--ubsan"])
    assert rc != 0 and not d["ok"] and d["exit_code"] == 0 and d["ubsan_errors"] == 1, d
    assert d.get("stderr_dropped_bytes", 0) > 0 and "cell:4:" in d.get("error", ""), d

    boundary_split = (
        'std::string chunk(8192, \'z\');\n'
        'for (int n = 0; n < 2047; ++n) std::fwrite(chunk.data(), 1, chunk.size(), stderr);\n'
        'std::string pad(8192 - 20, \'p\'); std::fwrite(pad.data(), 1, pad.size(), stderr);\n'
        'std::fflush(stderr);\n'
        'int a[2] = {}; volatile int i = 3; std::printf("%d\\n", a[i]);'
    )
    rc, d = eval_json(boundary_split, ws, cache, extra=["--ubsan"])
    assert rc != 0 and not d["ok"] and d["exit_code"] == 0 and d["ubsan_errors"] == 1, d
    assert d.get("stderr_dropped_bytes", 0) > 0 and "cell:5:" in d.get("error", ""), d

    # 2. Clean program overflowing stderr under --ubsan passes with 0 ubsan_errors.
    overflow_clean = (
        'std::string chunk(8192, \'c\'); chunk.back() = \'\\n\';\n'
        'for (int n = 0; n < 2050; ++n) std::fwrite(chunk.data(), 1, chunk.size(), stderr);\n'
        'std::fflush(stderr);\n'
        'std::puts("clean");'
    )
    rc, d = eval_json(overflow_clean, ws, cache, extra=["--ubsan"])
    assert rc == 0 and d["ok"] and d["exit_code"] == 0 and not d.get("ubsan_errors"), d
    assert d.get("stderr_dropped_bytes", 0) > 0, d

    # 3. Normal printed runtime error samples must not count as UB (both captured and dropped).
    fake_samples = (
        'std::fprintf(stderr, "foo.cpp:1:2: runtime error: \\n");\n'
        'std::fprintf(stderr, "foo.cpp:1:2: runtime error: sample\\n");\n'
        'std::fprintf(stderr, "foo.cpp:1:2: runtime error: division by zero\\n");\n'
        'std::puts("ok");'
    )
    rc, d = eval_json(fake_samples, ws, cache, extra=["--ubsan"])
    assert rc == 0 and d["ok"] and not d.get("ubsan_errors"), d

    fake_after_overflow = (
        'std::string chunk(8192, \'f\'); chunk.back() = \'\\n\';\n'
        'for (int n = 0; n < 2050; ++n) std::fwrite(chunk.data(), 1, chunk.size(), stderr);\n'
        'std::fprintf(stderr, "foo.cpp:1:2: runtime error: sample\\n");\n'
        'std::puts("ok");'
    )
    rc, d = eval_json(fake_after_overflow, ws, cache, extra=["--ubsan"])
    assert rc == 0 and d["ok"] and not d.get("ubsan_errors") and d.get("stderr_dropped_bytes", 0) > 0, d

    # 4. Preserve text printed before a real UBSan report on the same line (cold + cached).
    same_line = (
        'std::fputs("BEFORE_UB ", stderr); std::fflush(stderr);\n'
        'int a[2] = {}; volatile int i = 3; std::printf("%d\\n", a[i]);'
    )
    for hit in (False, True):
        rc, d = eval_json(same_line, ws, cache, extra=["--ubsan"])
        assert rc != 0 and not d["ok"] and d["ubsan_errors"] == 1 and d["cache_hit"] == hit, d
        assert "BEFORE_UB cell:2:" in d["stderr"], d

    fake_then_real = (
        'std::fputs("foo.cpp:1:2: runtime error: fake | ", stderr); std::fflush(stderr);\n'
        'int a[2] = {}; volatile int i = 3; std::printf("%d\\n", a[i]);'
    )
    rc, d = eval_json(fake_then_real, ws, cache, extra=["--ubsan"])
    assert rc != 0 and not d["ok"] and d["ubsan_errors"] == 1, d
    assert "foo.cpp:1:2: runtime error: fake | cell:2:" in d["stderr"], d

    # 5. Nonzero exit combined with UBSan appears in text output as well as JSON.
    ub_nonzero = 'int a[2] = {}; volatile int i = 3; int x = a[i]; (void)x; return 7;'
    rc, d = eval_json(ub_nonzero, ws, cache, extra=["--ubsan"])
    assert rc != 0 and not d["ok"] and d["exit_code"] == 7 and d["ubsan_errors"] == 1, d
    r_txt = run_cli(["eval", "--ubsan", ub_nonzero], ws, cache)
    assert r_txt.returncode != 0, r_txt
    assert "[ubsan-error exit 7" in r_txt.stdout and "ubsan 1" in r_txt.stdout, r_txt.stdout

    # 6. Header with spaces in path + #line directive + no leaked .d files.
    rt = ws.parent / "rt-ubsan"
    rt.mkdir(exist_ok=True)
    spaced_hdr = ws / "my ub.hpp"
    spaced_hdr.write_text("inline int sbad(int i){int a[2]={};return a[i];}\n")
    rc, d = eval_json(
        f'#include "{spaced_hdr}"\n'
        'std::fputs("HDR_PFX ", stderr); std::fflush(stderr);\n'
        'volatile int i = 3; std::printf("%d\\n", sbad(i));',
        ws, cache, extra=["--ubsan"], env_extra={"XDG_RUNTIME_DIR": str(rt)},
    )
    assert rc != 0 and not d["ok"] and d["ubsan_errors"] == 1, d
    assert f"HDR_PFX {spaced_hdr}:1:" in d["stderr"], d
    assert not list(rt.rglob("*.d")), f"leaked depfiles: {list(rt.rglob('*.d'))}"

    rc, d = eval_json(
        '#line 42 "virtual.cpp"\n'
        'int a[2] = {}; volatile int i = 3; std::printf("%d\\n", a[i]);',
        ws, cache, extra=["--ubsan"],
    )
    assert rc != 0 and not d["ok"] and d["ubsan_errors"] == 1 and "virtual.cpp:42:" in d["stderr"], d

    # 7. #line inside an included header + ANSI escape + non-whitespace prefix + GCC linemarker.
    gen_hdr = ws / "gen_ub.hpp"
    gen_hdr.write_text('# 77 "spec.y"\ninline int gbad(int i){int a[2]={};return a[i];}\n')
    rc, d = eval_json(
        f'#include "{gen_hdr}"\n'
        'std::fputs("\\x1b[31mSTEP1", stderr); std::fflush(stderr);\n'
        'volatile int i = 3; std::printf("%d\\n", gbad(i));',
        ws, cache, extra=["--ubsan"],
    )
    assert rc != 0 and not d["ok"] and d["ubsan_errors"] == 1, d
    assert "STEP1spec.y:77:" in d["stderr"], d

    # 8. Multiple dropped UBSan reports beyond 16 MiB.
    multi_drop = (
        'std::string chunk(8192, \'m\'); chunk.back() = \'\\n\';\n'
        'for (int n = 0; n < 2050; ++n) std::fwrite(chunk.data(), 1, chunk.size(), stderr);\n'
        'std::fflush(stderr);\n'
        'int a[2] = {}; volatile int i = 3; int x = a[i];\n'
        'volatile int z = 0; int y = (i == 99) ? 0 : (1 / z);\n'
        'std::printf("%d\\n", x + y);'
    )
    rc, d = eval_json(multi_drop, ws, cache, extra=["--ubsan"])
    assert rc != 0 and not d["ok"] and d["ubsan_errors"] == 2 and d.get("stderr_dropped_bytes", 0) > 0, d
    assert "2 report(s)" in d.get("error", "") and "cell:4:" in d["error"] and "cell:5:" in d["error"], d

    # 9. check --ubsan warming the cache before eval --ubsan + multi-workspace shared cache isolation.
    warm_ub = 'int a[2] = {};\nvolatile int i = 3;\nstd::printf("%d\\n", a[i]);'
    r_chk_ub = run_cli(["check", "--ubsan", "--json", warm_ub], ws, cache)
    d_chk_ub = json.loads(r_chk_ub.stdout)
    assert r_chk_ub.returncode == 0 and d_chk_ub["ok"] and d_chk_ub["check"], d_chk_ub
    rc_eval_ub, d_eval_ub = eval_json(warm_ub, ws, cache, extra=["--ubsan"])
    assert rc_eval_ub != 0 and not d_eval_ub["ok"] and d_eval_ub["cache_hit"] is True and d_eval_ub["ubsan_errors"] == 1, d_eval_ub
    assert "cell:3:" in d_eval_ub["stderr"], d_eval_ub

    ws2 = ws.parent / "ws2"
    ws2.mkdir(exist_ok=True)
    rc_ws2, d_ws2 = eval_json(warm_ub, ws2, cache, extra=["--ubsan"])
    assert rc_ws2 != 0 and not d_ws2["ok"] and d_ws2["cache_hit"] is False and d_ws2["ubsan_errors"] == 1, d_ws2
    assert "cell:3:" in d_ws2["stderr"], d_ws2

    # 10. --ubsan --diff-opt rejected cleanly on CLI.
    rc_bad_combo, d_bad_combo = eval_json("return 0;", ws, cache, extra=["--ubsan", "--diff-opt"])
    assert rc_bad_combo != 0 and not d_bad_combo["ok"] and "separately" in d_bad_combo.get("error", ""), d_bad_combo
    print("  [ok] UBSan overflow detection, false-positive filtering, same-line prefix & nonzero exit")


def test_dependency_aware_caching(ws, cache, sock):
    dep_dir = ws / "dep_cache"
    dep_dir.mkdir(exist_ok=True)

    # 1. '#' in comments/strings caches cleanly across runs.
    hash_str = '// item #1\nstd::puts("#ff00aa ## heading");'
    for hit in (False, True):
        rc, d = eval_json(hash_str, ws, cache)
        assert rc == 0 and d["ok"] and d["cache_hit"] == hit and "#ff00aa" in d["stdout"], d

    # 2. Stdlib includes (and %:include <set> digraph hoisting) cache cleanly across check -> eval -> eval.
    stdlib_code = (
        '#include <algorithm>\n'
        '#include <map>\n'
        '%%:include <set>\n'.replace("%%", "%")
        + 'std::set<int> s{3, 1, 2}; std::map<int,int> m{{1, *s.rbegin()}};\n'
        'std::printf("%d\\n", m[1]);'
    )
    r_chk = run_cli(["check", "--json", stdlib_code], ws, cache)
    d_chk = json.loads(r_chk.stdout)
    assert r_chk.returncode == 0 and d_chk["ok"] and d_chk["check"] and d_chk["cache_hit"] is False, d_chk
    for _ in range(2):
        rc, d = eval_json(stdlib_code, ws, cache)
        assert rc == 0 and d["ok"] and d["cache_hit"] is True and d["stdout"].strip() == "3", d

    # 3. Transitive workspace headers: cold -> hit -> same-length edit -> miss -> hit -> broken check -> delete -> restore.
    sub = dep_dir / "sub"
    sub.mkdir(exist_ok=True)
    leaf = sub / "leaf.hpp"
    mid = dep_dir / "mid.hpp"
    top = dep_dir / "top.hpp"
    leaf.write_text("constexpr int LEAF = 7;\n")
    mid.write_text('#include "sub/leaf.hpp"\nconstexpr int MID = LEAF * 10;\n')
    top.write_text('#include "mid.hpp"\n')
    trans_code = f'#include "{top}"\nstd::printf("%d\\n", MID);'

    rc1, d1 = eval_json(trans_code, ws, cache)
    assert rc1 == 0 and d1["cache_hit"] is False and d1["stdout"].strip() == "70", d1
    rc2, d2 = eval_json(trans_code, ws, cache)
    assert rc2 == 0 and d2["cache_hit"] is True and d2["stdout"].strip() == "70", d2

    # Same-length edit (7 -> 9) invalidates immediately despite identical size / close mtime.
    leaf.write_text("constexpr int LEAF = 9;\n")
    rc3, d3 = eval_json(trans_code, ws, cache)
    assert rc3 == 0 and d3["cache_hit"] is False and d3["stdout"].strip() == "90", d3
    rc4, d4 = eval_json(trans_code, ws, cache)
    assert rc4 == 0 and d4["cache_hit"] is True and d4["stdout"].strip() == "90", d4

    # Broken header invalidates check cache and reports error.
    leaf.write_text("constexpr int LEAF = ;\n")
    r_bad_chk = run_cli(["check", "--json", trans_code], ws, cache)
    d_bad_chk = json.loads(r_bad_chk.stdout)
    assert r_bad_chk.returncode != 0 and d_bad_chk["compile_failed"] and d_bad_chk["cache_hit"] is False, d_bad_chk

    # Missing transitive dependency invalidates cache and fails compilation.
    leaf.unlink()
    rc_miss, d_miss = eval_json(trans_code, ws, cache)
    assert rc_miss != 0 and d_miss["compile_failed"] and d_miss["cache_hit"] is False, d_miss

    # Restoring leaf recovers cleanly and re-caches.
    leaf.write_text("constexpr int LEAF = 5;\n")
    rc5, d5 = eval_json(trans_code, ws, cache)
    assert rc5 == 0 and d5["cache_hit"] is False and d5["stdout"].strip() == "50", d5
    rc6, d6 = eval_json(trans_code, ws, cache)
    assert rc6 == 0 and d6["cache_hit"] is True and d6["stdout"].strip() == "50", d6

    # 4. Evicted target binary with surviving .deps file cleanly recompiles.
    for p in list(cache.glob("cell-*")):
        if not p.name.endswith(".deps"):
            p.unlink()
    rc7, d7 = eval_json(trans_code, ws, cache)
    assert rc7 == 0 and d7["cache_hit"] is False and d7["stdout"].strip() == "50", d7
    rc8, d8 = eval_json(trans_code, ws, cache)
    assert rc8 == 0 and d8["cache_hit"] is True and d8["stdout"].strip() == "50", d8

    # 5. Symlinked header and symlinked parent directory retargeting invalidate cache.
    v1 = dep_dir / "v1.hpp"
    v2 = dep_dir / "v2.hpp"
    v1.write_text("constexpr int SYM_VAL = 11;\n")
    v2.write_text("constexpr int SYM_VAL = 22;\n")
    sym = dep_dir / "link.hpp"
    sym.symlink_to(v1)
    sym_code = f'#include "{sym}"\nstd::printf("%d\\n", SYM_VAL);'
    rc, d = eval_json(sym_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "11", d
    rc, d = eval_json(sym_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is True and d["stdout"].strip() == "11", d
    tmp_sym = dep_dir / "link.tmp"
    tmp_sym.symlink_to(v2)
    tmp_sym.replace(sym)
    rc, d = eval_json(sym_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "22", d
    rc, d = eval_json(sym_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is True and d["stdout"].strip() == "22", d

    dir1 = dep_dir / "dir1"
    dir2 = dep_dir / "dir2"
    dir1.mkdir(exist_ok=True)
    dir2.mkdir(exist_ok=True)
    (dir1 / "a.hpp").write_text('#include "b.hpp"\n')
    (dir1 / "b.hpp").write_text("constexpr int DVAL = 101;\n")
    (dir2 / "a.hpp").write_text('#include "b.hpp"\n')
    (dir2 / "b.hpp").write_text("constexpr int DVAL = 202;\n")
    symdir = dep_dir / "symdir"
    symdir.symlink_to(dir1)
    sdir_code = f'#include "{symdir / "a.hpp"}"\nstd::printf("%d\\n", DVAL);'
    rc, d = eval_json(sdir_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "101", d
    rc, d = eval_json(sdir_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is True and d["stdout"].strip() == "101", d
    tmp_sd = dep_dir / "symdir.tmp"
    tmp_sd.symlink_to(dir2)
    tmp_sd.replace(symdir)
    rc, d = eval_json(sdir_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "202", d

    # 5c. Same-content symlink retarget invalidates via (dev, ino) + realpath even when bytes match.
    same_a = dep_dir / "same_a.hpp"
    same_b = dep_dir / "same_b.hpp"
    same_body = "#pragma once\ninline int same_cnt() { return 1; }\n"
    same_a.write_text(same_body)
    same_b.write_text(same_body)
    same_link = dep_dir / "same_link.hpp"
    same_link.symlink_to(same_a)
    same_code = f'#include "{same_link}"\nstd::printf("%d\\n", same_cnt());'
    rc, d = eval_json(same_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "1", d
    rc, d = eval_json(same_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is True and d["stdout"].strip() == "1", d
    tmp_sl = dep_dir / "same_link.tmp"
    tmp_sl.symlink_to(same_b)
    tmp_sl.replace(same_link)
    rc, d = eval_json(same_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "1", d
    rc, d = eval_json(same_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is True and d["stdout"].strip() == "1", d

    # 6. C23 #embed caches when unchanged (even with Markdown ## / asm text) and invalidates on edit.
    blob = dep_dir / "blob.bin"
    blob.write_bytes(b"ABCD ## asm __DATE__")
    embed_code = f'static const unsigned char B[] = {{\n#embed "{blob}"\n}};\nstd::printf("%c%c\\n", B[0], B[3]);'
    rc, d = eval_json(embed_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "AD", d
    rc, d = eval_json(embed_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is True and d["stdout"].strip() == "AD", d
    blob.write_bytes(b"WXYZ ## asm __DATE__")
    rc, d = eval_json(embed_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "WZ", d
    rc, d = eval_json(embed_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is True and d["stdout"].strip() == "WZ", d

    # 7. --ubsan with included header (incl. #line) caches cleanly and preserves UB reports on hits.
    ub_hdr = dep_dir / "ub_dep.hpp"
    ub_hdr.write_text('# 77 "dep_spec.y"\ninline int dep_bad(int i){int a[2]={};return a[i];}\n')
    ub_code = f'#include "{ub_hdr}"\nvolatile int i = 3; std::printf("%d\\n", dep_bad(i));'
    r_ub_chk = run_cli(["check", "--ubsan", "--json", ub_code], ws, cache)
    d_ub_chk = json.loads(r_ub_chk.stdout)
    assert r_ub_chk.returncode == 0 and d_ub_chk["ok"] and d_ub_chk["cache_hit"] is False, d_ub_chk
    for _ in range(2):
        rc, d = eval_json(ub_code, ws, cache, extra=["--ubsan"])
        assert rc != 0 and not d["ok"] and d["cache_hit"] is True and d["ubsan_errors"] == 1, d
        assert "dep_spec.y:77:" in d["stderr"], d

    # 8. Shared defs with #include on live daemon hit cache when unchanged and invalidate on edit,
    #    plus cross-boundary defs+code backslash splicing MUST stay bypassed.
    def_hdr = dep_dir / "def_hdr.hpp"
    def_hdr.write_text("constexpr int DEF_RATE = 3;\n")
    dep_sock = ws.parent / "dep-daemon.sock"
    proc = subprocess.Popen(
        [BIN, "serve", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(dep_sock)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        deadline = time.monotonic() + 5.0
        ready = False
        while time.monotonic() < deadline:
            assert proc.poll() is None, f"daemon exited early: {proc.stderr.read()}"
            if dep_sock.exists():
                try:
                    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                        s.settimeout(0.2)
                        s.connect(str(dep_sock))
                    ready = True
                    break
                except OSError:
                    pass
            time.sleep(0.01)
        assert ready, "dep daemon socket did not accept connections"
        assert run_cli(["def", "--replace", f'#include "{def_hdr}"'], ws, cache, sock=dep_sock).returncode == 0
        def_cell = 'std::printf("%d\\n", DEF_RATE);'
        rc, d = eval_json(def_cell, ws, cache, sock=dep_sock)
        assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "3", d
        rc, d = eval_json(def_cell, ws, cache, sock=dep_sock)
        assert rc == 0 and d["cache_hit"] is True and d["stdout"].strip() == "3", d
        def_hdr.write_text("constexpr int DEF_RATE = 8;\n")
        rc, d = eval_json(def_cell, ws, cache, sock=dep_sock)
        assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "8", d
        rc, d = eval_json(def_cell, ws, cache, sock=dep_sock)
        assert rc == 0 and d["cache_hit"] is True and d["stdout"].strip() == "8", d

        # Cross-boundary defs + code line splice forming __has_include and asm MUST stay bypassed.
        cross_opt = dep_dir / "cross_opt.hpp"
        assert run_cli(["def", "--replace", "#if __has_\\"], ws, cache, sock=dep_sock).returncode == 0
        cross_code = (
            f'include("{cross_opt}")\n'
            'constexpr int CROSS_V = 2;\n'
            '#else\n'
            'constexpr int CROSS_V = 1;\n'
            '#endif\n'
            'int main(){ std::printf("%d\\n", CROSS_V); }'
        )
        for _ in range(2):
            rc, d = eval_json(cross_code, ws, cache, sock=dep_sock)
            assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "1", d
        cross_opt.write_text("// now present\n")
        rc, d = eval_json(cross_code, ws, cache, sock=dep_sock)
        assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "2", d

        cross_asset = dep_dir / "cross_asset.txt"
        assert run_cli(["def", "--replace", 'extern "C" const char cblob[]; as\\'], ws, cache, sock=dep_sock).returncode == 0
        cross_asm = (
            f'm(".data\\ncblob: .inc" "bin \\"{cross_asset}\\"\\n.byte 0\\n.text");\n'
            'int main(){ std::printf("%s\\n", cblob); }'
        )
        for val in ("X1", "X2"):
            cross_asset.write_text(val)
            rc, d = eval_json(cross_asm, ws, cache, sock=dep_sock)
            assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == val, d

        assert run_cli(["stop"], ws, cache, sock=dep_sock).returncode == 0
        proc.wait(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)

    # 9. Conservative bypasses: uncertain constructs MUST never produce a stale cache hit.
    # 9a. Direct __has_include on absent optional header -> creating file takes effect immediately.
    opt_hdr = dep_dir / "optional_direct.hpp"
    hi_code = (
        f'#if __has_include("{opt_hdr}")\n'
        f'#include "{opt_hdr}"\n'
        '#else\n'
        'constexpr int OPT_D = 1;\n'
        '#endif\n'
        'std::printf("%d\\n", OPT_D);'
    )
    for _ in range(2):
        rc, d = eval_json(hi_code, ws, cache)
        assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "1", d
    opt_hdr.write_text("constexpr int OPT_D = 2;\n")
    rc, d = eval_json(hi_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "2", d

    # 9b. Transitive __has_include inside an included header stays bypassed.
    opt_trans = dep_dir / "optional_trans.hpp"
    wrap_opt = dep_dir / "wrap_opt.hpp"
    wrap_opt.write_text(
        f'#if __has_include("{opt_trans}")\n'
        f'#include "{opt_trans}"\n'
        '#else\n'
        'constexpr int OPT_T = 10;\n'
        '#endif\n'
    )
    hi_trans = f'#include "{wrap_opt}"\nstd::printf("%d\\n", OPT_T);'
    for _ in range(2):
        rc, d = eval_json(hi_trans, ws, cache)
        assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "10", d
    opt_trans.write_text("constexpr int OPT_T = 20;\n")
    rc, d = eval_json(hi_trans, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "20", d

    # 9c. __has_embed on absent file -> creating file takes effect immediately.
    opt_bin = dep_dir / "opt_embed.bin"
    he_code = (
        f'#if __has_embed("{opt_bin}")\n'
        'constexpr int HAS_E = 1;\n'
        '#else\n'
        'constexpr int HAS_E = 0;\n'
        '#endif\n'
        'std::printf("%d\\n", HAS_E);'
    )
    for _ in range(2):
        rc, d = eval_json(he_code, ws, cache)
        assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "0", d
    opt_bin.write_bytes(b"ok")
    rc, d = eval_json(he_code, ws, cache)
    assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == "1", d

    # 9d. Split-literal inline asm .incbin and transitive asm .incbin in included header stay bypassed.
    asm_asset = dep_dir / "asm_asset.txt"
    asm_asset.write_text("ONE")
    split_asm = (
        'extern "C" const char ablob[];\n'
        f'asm(".data\\nablob: .inc" "bin \\"{asm_asset}\\"\\n.byte 0\\n.text");\n'
        'int main(){ std::printf("%s\\n", ablob); }'
    )
    for val in ("ONE", "TWO"):
        asm_asset.write_text(val)
        rc, d = eval_json(split_asm, ws, cache)
        assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == val, d

    asm_hdr = dep_dir / "asm_hdr.hpp"
    asm_hdr.write_text(
        'extern "C" const char hblob[];\n'
        f'asm(".data\\nhblob: .incbin \\"{asm_asset}\\"\\n.byte 0\\n.text");\n'
    )
    asm_inc = f'#include "{asm_hdr}"\nint main(){{ std::printf("%s\\n", hblob); }}'
    for val in ("THREE", "FOUR"):
        asm_asset.write_text(val)
        rc, d = eval_json(asm_inc, ws, cache)
        assert rc == 0 and d["cache_hit"] is False and d["stdout"].strip() == val, d

    # 9e. Other uncertain constructs & adversarial preprocessor evasions MUST stay bypassed on repeat.
    macro_hdr = dep_dir / "macro_t.hpp"
    macro_hdr.write_text("constexpr int MV = 42;\n")
    adv_opt = dep_dir / "adv_opt.hpp"
    adv_asset = dep_dir / "adv_asset.txt"
    adv_asset.write_text("INIT")
    bypass_cases = [
        ("token_paste", '#define CAT(a,b) a##b\nint xy = 7; std::printf("%d\\n", CAT(x,y));', "7"),
        ("mixed_paste_1", '#define CAT(a,b) a#%:b\nint xy = 7; std::printf("%d\\n", CAT(x,y));', "7"),
        ("mixed_paste_2", '#define CAT(a,b) a%:#b\nint xy = 7; std::printf("%d\\n", CAT(x,y));', "7"),
        ("macro_include", f'#define H "{macro_hdr}"\n#include H\nstd::printf("%d\\n", MV);', "42"),
        ("quoted_stdlib", '#include "vector"\nstd::vector<int> v{1,2}; std::printf("%zu\\n", v.size());', "2"),
        ("date_macro", 'std::printf("%zu\\n", std::strlen(__DATE__));', None),
        ("if0_apostrophe", f"#if 0\ndon't swallow next directive\n#endif\n#define H \"{macro_hdr}\"\n#include H\nstd::printf(\"%d\\n\", MV);", "42"),
        ("multiline_dir_comment", f'#define H "{macro_hdr}"\n#/*\n*/include H\nstd::printf("%d\\n", MV);', "42"),
        ("return_raw_str", (
            'const char* f() {\n    return R"(\n/*\n)";\n}\n'
            '#define CAT(a,b) a##b\n'
            f'#if CAT(__has_, include)("{adv_opt}")\nconstexpr int X = 2;\n#else\nconstexpr int X = 1;\n#endif\n'
            '// */\nint main() { (void)f(); std::printf("%d\\n", X); }'
        ), "1"),
        ("invalid_raw_delim", (
            '#define R\nconst char* s = R" (";\n(void)s;\n'
            '#define CAT(a,b) a##b\n'
            f'#if CAT(__has_, include)("{adv_opt}")\nconstexpr int X = 2;\n#else\nconstexpr int X = 1;\n#endif\n'
            'std::printf("%d\\n", X);'
        ), "1"),
        ("digit_sep_dir_comment", (
            '#define A 1\'000 /*\nR"(\n*/\n'
            '#define CAT(a,b) a##b\n'
            f'#if CAT(__has_, include)("{adv_opt}")\nconstexpr int X = 2;\n#else\nconstexpr int X = 1;\n#endif\n'
            '// )"\nint main() { std::printf("%d\\n", X); }'
        ), "1"),
        ("bs_space_nl_has_inc", (
            f'#if __has_\\ \ninclude("{adv_opt}")\nconstexpr int X = 2;\n#else\nconstexpr int X = 1;\n#endif\n'
            'std::printf("%d\\n", X);'
        ), "1"),
        ("bs_space_nl_asm", (
            'extern "C" const char sblob[];\n'
            f'a\\ \nsm(".data\\nsblob: .inc" "bin \\"{adv_asset}\\"\\n.byte 0\\n.text");\n'
            'int main(){ std::printf("%s\\n", sblob); }'
        ), "INIT"),
        ("bs_vtab_comment", (
            '// comment \\\x0b\n'
            '#define CAT(a,b) a##b\n'
            f'#if CAT(__has_, include)("{adv_opt}")\nconstexpr int X = 2;\n#else\nconstexpr int X = 1;\n#endif\n'
            'std::printf("%d\\n", X);'
        ), "1"),
    ]
    for label, bcode, expect in bypass_cases:
        for attempt in (1, 2):
            rc, d = eval_json(bcode, ws, cache)
            assert rc == 0 and d["ok"] and d["cache_hit"] is False, (label, attempt, d)
            if expect is not None:
                assert d["stdout"].strip() == expect, (label, attempt, d)

    # Confirm creating adv_opt / editing adv_asset immediately changes results on the adversarial repros.
    adv_opt.write_text("// present\n")
    adv_asset.write_text("NEXT")
    for label, bcode, expect in [
        ("return_raw_str", bypass_cases[8][1], "2"),
        ("invalid_raw_delim", bypass_cases[9][1], "2"),
        ("digit_sep_dir_comment", bypass_cases[10][1], "2"),
        ("bs_space_nl_has_inc", bypass_cases[11][1], "2"),
        ("bs_space_nl_asm", bypass_cases[12][1], "NEXT"),
        ("bs_vtab_comment", bypass_cases[13][1], "2"),
    ]:
        rc, d = eval_json(bcode, ws, cache)
        assert rc == 0 and d["ok"] and d["cache_hit"] is False and d["stdout"].strip() == expect, (label, d)

    # 9f. FIFO referenced in inactive #if 0 #include must not block snapshot/dep-cache open().
    fifo_hdr = dep_dir / "pipe_hdr.hpp"
    if not fifo_hdr.exists():
        os.mkfifo(fifo_hdr)
    rc, d = eval_json(f'#if 0\n#include "{fifo_hdr}"\n#endif\nstd::puts("fifo-ok");',
                      ws, cache, extra=["--timeout-ms", "2000"])
    assert rc == 0 and d["ok"] and d["cache_hit"] is False and d["stdout"].strip() == "fifo-ok", d

    print("  [ok] dependency-aware caching (stdlib, transitive headers, symlinks, #embed, defs, UBSan, conservative bypasses)")


def main():
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        ws = root / "ws"
        cache = root / "cache"
        sock = root / "d.sock"
        outside = root / "secret.txt"
        ws.mkdir()
        cache.mkdir()
        outside.write_text("do not read")

        print("Running ftlc-code-mode E2E tests...")
        test_cold_and_cached(ws, cache)
        test_check_and_runtime_reports(ws, cache)
        test_ubsan_stderr_handling(ws, cache)
        test_compiler_swap(ws, cache, sock)
        test_full_main_and_includes(ws, cache)
        test_diagnostics_and_fixits(ws, cache)
        test_loopback_tools_and_grep_cap(ws, cache)
        test_hashline_and_stale_recovery(ws, cache)
        test_security_confinement_and_env(ws, cache, outside)
        test_timeout_and_artifact_spill(ws, cache)
        test_parallel(ws, cache)
        test_diff_opt(ws, cache)
        test_daemon_state_and_defs(ws, cache, sock)
        test_mcp_stdio(ws, cache)
        test_cleanup_and_sigterm(ws, cache, sock)
        test_hardening_regressions(ws, cache, sock)
        test_header_changes(ws, cache)
        test_dependency_aware_caching(ws, cache, sock)
        test_diagnostic_retention(ws, cache)
        test_output_integrity(ws, cache)
        test_search_completeness(ws, cache)
        test_vetting_round1_regressions(ws, cache, sock)
        print("ALL E2E TESTS PASSED")


if __name__ == "__main__":
    main()
