#!/usr/bin/env python3
"""Quick latency & compute benchmark for ftlc-code-mode vs python3."""

import json
import socket
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = str(ROOT / "build" / "ftlc-code-mode")


def median(xs):
    s = sorted(xs)
    return s[len(s) // 2]


def wait_for_daemon(proc, sock, timeout_s=5.0):
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            err = proc.stderr.read() if proc.stderr else ""
            raise RuntimeError(f"daemon exited early ({proc.returncode}): {err.strip()}")
        if sock.exists():
            try:
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                    s.settimeout(0.2)
                    s.connect(str(sock))
                return
            except OSError:
                pass
        time.sleep(0.01)
    raise RuntimeError(f"daemon socket did not appear within {timeout_s}s")


def main():
    with tempfile.TemporaryDirectory() as td:
        ws = Path(td) / "ws"
        cache = Path(td) / "cache"
        sock = Path(td) / "d.sock"
        ws.mkdir()
        cache.mkdir()

        proc = subprocess.Popen(
            [BIN, "serve", "--workspace", str(ws), "--cache-dir", str(cache), "--socket", str(sock)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            wait_for_daemon(proc, sock)

            def eval_daemon(code, opt="3", cache_on=True):
                cmd = [BIN, "eval", "--json", "--workspace", str(ws), "--cache-dir", str(cache),
                       "--socket", str(sock), "--opt", opt]
                if not cache_on:
                    cmd.append("--no-cache")
                cmd.append(code)
                t0 = time.perf_counter()
                r = subprocess.run(cmd, capture_output=True, text=True, check=True)
                wall = (time.perf_counter() - t0) * 1000
                return wall, json.loads(r.stdout)

            # 1. Tiny cell: cold -O0, cold -O3, cached hit
            _, d0 = eval_daemon('std::printf("ok\\n"); // a', opt="0", cache_on=False)
            _, d3 = eval_daemon('std::printf("ok\\n"); // b', opt="3", cache_on=False)
            _, _ = eval_daemon('std::printf("ok\\n");', opt="3", cache_on=True)
            hits = [eval_daemon('std::printf("ok\\n");', opt="3", cache_on=True) for _ in range(10)]
            assert all(x[1]["cache_hit"] for x in hits), hits
            print(f"Tiny cell cold -O0: compile={d0['compile_ms']}ms run={d0['run_ms']}ms total={d0['total_ms']}ms")
            print(f"Tiny cell cold -O3: compile={d3['compile_ms']}ms run={d3['run_ms']}ms total={d3['total_ms']}ms")
            print(f"Tiny cell cached hit (median of 10): server={median([x[1]['total_ms'] for x in hits])}ms wall={median([x[0] for x in hits]):.1f}ms")
            included = '#include <set>\n#include <algorithm>\nstd::set<int> s{3,1,2}; std::printf("%zu\\n", s.size());'
            _, inc_cold = eval_daemon(included)
            inc_hits = [eval_daemon(included) for _ in range(5)]
            assert all(x[1]["cache_hit"] for x in inc_hits), inc_hits
            print(f"Tiny cell with <set>+<algorithm> (cold -> cached): cold={inc_cold['total_ms']}ms hit_wall={median([x[0] for x in inc_hits]):.1f}ms")

            hdr = ws / "bench_hdr.hpp"
            hdr.write_text("constexpr int BENCH_VAL = 42;\n")
            local_inc = f'#include "{hdr}"\nstd::printf("%d\\n", BENCH_VAL);'
            _, loc_cold = eval_daemon(local_inc)
            loc_hits = [eval_daemon(local_inc) for _ in range(5)]
            assert all(x[1]["cache_hit"] for x in loc_hits), loc_hits
            print(f"Tiny cell with local header (cold -> cached): cold={loc_cold['total_ms']}ms hit_wall={median([x[0] for x in loc_hits]):.1f}ms")

            uncertain = f'#if __has_include("{ws}/missing_opt.hpp")\n#include "{ws}/missing_opt.hpp"\n#endif\nstd::printf("ok\\n");'
            eval_daemon(uncertain)
            wall_u, bypass = eval_daemon(uncertain)
            assert not bypass["cache_hit"], bypass
            print(f"Tiny cell with __has_include (bypassed): server={bypass['total_ms']}ms wall={wall_u:.1f}ms")

            # 2. Compute kernel: modular sum of squares 1..20_000_000 (overflow-free, verified vs python3)
            cpp_compute = """
constexpr uint64_t MOD = 1000000007ULL;
uint64_t acc = 0;
for (uint64_t i = 1; i <= 20000000ULL; ++i) {
    acc += (i * i) % MOD;
    if (acc >= MOD) acc -= MOD;
}
std::printf("%llu\\n", static_cast<unsigned long long>(acc));
"""
            _, dc_cold = eval_daemon(cpp_compute, opt="3", cache_on=True)
            _, dc_hit = eval_daemon(cpp_compute, opt="3", cache_on=True)
            assert dc_hit["cache_hit"], dc_hit
            py_t0 = time.perf_counter()
            py_res = subprocess.run(
                ["python3", "-c", "MOD=1000000007; acc=0\nfor i in range(1,20000001):\n acc=(acc+(i*i)%MOD)%MOD\nprint(acc)"],
                capture_output=True, text=True, check=True,
            )
            py_ms = (time.perf_counter() - py_t0) * 1000
            assert dc_cold["stdout"].strip() == py_res.stdout.strip(), (dc_cold["stdout"], py_res.stdout)
            assert dc_hit["stdout"].strip() == py_res.stdout.strip()
            print(f"Mod sum of squares 20M (FTLC -O3 cold): compile={dc_cold['compile_ms']}ms run={dc_cold['run_ms']}ms total={dc_cold['total_ms']}ms")
            print(f"Mod sum of squares 20M (FTLC -O3 cached): run={dc_hit['run_ms']}ms total={dc_hit['total_ms']}ms")
            print(f"Mod sum of squares 20M (python3): total={py_ms:.0f}ms")
            print(f"Speedup vs python3 (cold incl. compile): {py_ms / max(1, dc_cold['total_ms']):.1f}x")
            print(f"Speedup vs python3 (cached): {py_ms / max(1, dc_hit['total_ms']):.1f}x")

            subprocess.run([BIN, "stop", "--workspace", str(ws), "--socket", str(sock)],
                           capture_output=True, text=True, check=True)
            proc.wait(timeout=5)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)


if __name__ == "__main__":
    main()
