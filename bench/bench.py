#!/usr/bin/env python3
"""Quick latency & compute benchmark for ftlc-code-mode vs python3."""

import json
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = str(ROOT / "build" / "ftlc-code-mode")


def median(xs):
    s = sorted(xs)
    return s[len(s) // 2]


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
            while not sock.exists():
                time.sleep(0.01)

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
            print(f"Tiny cell cold -O0: compile={d0['compile_ms']}ms run={d0['run_ms']}ms total={d0['total_ms']}ms")
            print(f"Tiny cell cold -O3: compile={d3['compile_ms']}ms run={d3['run_ms']}ms total={d3['total_ms']}ms")
            print(f"Tiny cell cached hit (median of 10): server={median([x[1]['total_ms'] for x in hits])}ms wall={median([x[0] for x in hits]):.1f}ms")

            # 2. Compute kernel: sum of squares 1..20_000_000
            cpp_compute = """
long long acc = 0;
for (long long i = 1; i <= 20000000LL; ++i) acc += i * i;
std::printf("%lld\\n", acc);
"""
            _, dc_cold = eval_daemon(cpp_compute, opt="3", cache_on=True)
            _, dc_hit = eval_daemon(cpp_compute, opt="3", cache_on=True)
            py_t0 = time.perf_counter()
            subprocess.run(["python3", "-c", "print(sum(i*i for i in range(1, 20000001)))"],
                           capture_output=True, text=True, check=True)
            py_ms = (time.perf_counter() - py_t0) * 1000
            print(f"Sum of squares 20M (FTLC -O3 cold): compile={dc_cold['compile_ms']}ms run={dc_cold['run_ms']}ms total={dc_cold['total_ms']}ms")
            print(f"Sum of squares 20M (FTLC -O3 cached): run={dc_hit['run_ms']}ms total={dc_hit['total_ms']}ms")
            print(f"Sum of squares 20M (python3): total={py_ms:.0f}ms")
            print(f"Speedup vs python3 (cold incl. compile): {py_ms / max(1, dc_cold['total_ms']):.1f}x")
            print(f"Speedup vs python3 (cached): {py_ms / max(1, dc_hit['total_ms']):.1f}x")

            # 3. Single MCP vs CLI overhead note
            subprocess.run([BIN, "stop", "--workspace", str(ws), "--socket", str(sock)],
                           capture_output=True, text=True, check=True)
            proc.wait(timeout=5)
        finally:
            if proc.poll() is None:
                proc.kill()


if __name__ == "__main__":
    main()
