#!/usr/bin/env python3
"""End-to-end test suite for ftlc-code-mode."""

import json
import os
import subprocess
import tempfile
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
    return subprocess.run(cmd, input=input_text, capture_output=True, text=True, env=env, timeout=30)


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

    snippet = """#include <algorithm>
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
    assert d["exit_code"] in (0, 1), d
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

        # Cell 1 uses defs + stores state
        rc1, d1 = eval_json('cm::state_put("sq", std::to_string(square(9))); std::printf("saved\\n");',
                            ws, cache, sock=sock)
        assert rc1 == 0 and d1["state_set"] == ["sq"], d1

        # Cell 2 reads state (no delta!)
        rc2, d2 = eval_json('std::printf("val=%s\\n", cm::state_get("sq").value_or("NONE").c_str());',
                            ws, cache, sock=sock)
        assert rc2 == 0 and d2["stdout"].strip() == "val=81", d2
        assert not d2.get("state_set") and not d2.get("state_del"), d2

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
        print("ALL E2E TESTS PASSED")


if __name__ == "__main__":
    main()
