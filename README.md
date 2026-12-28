<p align="center">
  <img src="assets/banner.png" alt="ftlc-code-mode — space synthwave header" width="100%">
</p>

# ftlc-code-mode

A **fast C++23 Code Mode runtime powered by [FTLC](https://github.com/rysana-os/ftlc)** — giving AI coding agents native-speed compute, workspace-confined loopback tools, and aggressive context-token savings in a **single zero-dependency static binary** (~620 KB, compiled by FTLC itself in ~150–210 ms).

## Why `ftlc-code-mode`?

Instead of serial JSON tool calls (`grep` → `read` → `edit` → `sh`) or cold-starting an interpreter on every turn, agents run one fast C++23 cell:

- **Code Mode batching:** Orchestrate searches, edits, shell commands, and heavy numeric computation inside one C++23 cell instead of burning serial JSON tool turns.
- **Native speed + content-addressed caching:** Cold `-O3` cell compile+run takes tens of milliseconds; cached re-runs execute the binary directly in ~1–2 ms. `cm::parallel(...)` fans out work across real `std::thread`s with no GIL.
- **Cross-cell persistence (without `dlopen`):** Because FTLC emits static executables only, sessions persist data in a host-side KV store (`cm::state_put` / `state_get` / `state_del` / `state_keys`) and shared structs/helpers via `ftlc_def`.
- **Context-first by design:**
  - MCP responses emit compact `content[0].text` only (no duplicate `structuredContent` JSON unless `--mcp-structured` is set).
  - Single **total** output budget (`--max-output-bytes`, default 16 KiB) shared across diagnostics, `error`, `stdout`, and `stderr`, with line-boundary head+tail spilling to FIFO (oldest-written) evicted artifact files.
  - Automatic ANSI escape stripping and `\r` progress-bar collapsing.
  - Per-line length cap on `grep` (default 300 chars) so minified files can't blow up context.
  - Delta-only `state` footer (`state +k1 -k2`) instead of repeating all keys every turn.
- **Structured FTLC diagnostics:** Parses `--diagnostics-format=json`, remaps line numbers back to your cell (line 1 = start of snippet), and returns `did you mean` labels and exact `fixit` replacements.
- **Zero sleep-poll loops:** Uses `poll()` on non-blocking pipes and wake pipes everywhere, with process-group `SIGINT` → `SIGKILL` timeout escalation.

## Quickstart

### Build

Requires [`ftlc`](https://github.com/rysana-os/ftlc) (`curl -fsSL https://ftlc.sh | bash`) on x86-64 Linux:

```sh
./build.sh
```

Produces `build/ftlc-code-mode` (static executable).

### Use as an MCP Server

```json
{
  "mcpServers": {
    "ftlc-code-mode": {
      "command": "/path/to/ftlc-code-mode/build/ftlc-code-mode",
      "args": ["mcp", "--workspace", "/path/to/your/workspace"]
    }
  }
}
```

MCP tools exposed:
- `ftlc_eval` — compile & run a C++23 snippet (or full `main()`), with optional `session`, `opt`, `timeout_ms`, `max_output_bytes`, `diff_opt`, `wall`, `ubsan`, `reset`, `cache`.
- `ftlc_def` — register/append shared C++23 structs, helpers, or `#include`s compiled into subsequent cells.
- `ftlc_reset` — clear session KV state and defs.
- `ftlc_status` — inspect FTLC version, workspace, cache dir, and session summary.

### Use as a CLI Daemon

```sh
./build/ftlc-code-mode serve --workspace . &
./build/ftlc-code-mode def 'inline int square(int x) { return x * x; }'
./build/ftlc-code-mode eval 'cm::state_put("x", std::to_string(square(9)));'
./build/ftlc-code-mode eval 'std::printf("%s\n", cm::state_get("x")->c_str());'
./build/ftlc-code-mode reset
./build/ftlc-code-mode stop
```

Without a running daemon, `eval` runs cleanly standalone in one shot.

## Preloaded Cell Prelude (`<cm_prelude.hpp>`)

Automatically included in every cell:

| Helper | Purpose |
|---|---|
| `cm::read(path, start_line=0, end_line=0, hashed=-1)` | Read workspace files or spilled artifacts (optional `line:hh\|` anchors). |
| `cm::write(path, content)` | Atomic workspace file write. |
| `cm::edit(path, old, new, replace_all=false)` | Exact string replacement (rejects missing/ambiguous targets). |
| `cm::patch_lines(path, ops)` | Atomic bottom-up hash-verified line edits (rejects stale anchors with `±3` lines of fresh context). |
| `cm::glob(pattern, limit=200)` | Globstar (`**`) file listing skipping `.git`, `target`, `node_modules`, `.venv`, etc. |
| `cm::grep_json(pattern, path="", glob="", limit=100, hashed=-1)` | Regex search with per-line length cap. |
| `cm::sh(cmd, cwd="", timeout_ms=0)` | Scrubbed-env shell command returning `{code, ok, timed_out, elapsed_ms, stdout_str, stderr_str}`. |
| `cm::state_get/put/del/keys` | Host-persisted cross-cell KV store. |
| `cm::artifact_write(tag, content, ext="log")` | Persist large data or visualizations (e.g. `"svg"`, `"html"`, `"csv"`) to artifact storage and return the path. For binary files (e.g. PNG), write directly to `CM_ARTIFACT_DIR`. |
| `cm::parallel(fn1, fn2, ...)` | Run callables concurrently on native `std::thread`s. |
| `cm::show(val)` | Debug-print any value using `ftl::debug_string`. |
| `ftl::sha256_hex(s)` | Built-in FTLC SHA-256 helper. |

## Tests & Benchmarks

```sh
python3 tests/test_e2e.py
python3 bench/bench.py
```

## Security Model

- Workspace confinement applies **only to the `cm::*` loopback file tools** (`read`, `write`, `edit`, `patch_lines`, `glob`, `grep_json`) and `cm::sh()` `cwd` (artifact reads are also allowed inside the runtime artifact dir).
- **Compiled C++23 cells run natively as the local user with NO OS sandbox** (even with `--no-shell`), and `cm::sh()` runs `/bin/sh -c` without an OS sandbox. Run inside a container/VM/sandbox wrapper if executing untrusted code.
- Secrets (`AWS_*`, `OPENAI_*`, `ANTHROPIC_*`, `GITHUB_TOKEN`, etc.) are stripped from both cells and `cm::sh()`; pass explicit names with `--allow-env <VAR>`.
- Subprocesses run in isolated process groups for clean `SIGINT` → `SIGKILL` timeout cleanup (including background grandchildren holding pipes open).

## License

MIT ([LICENSE](LICENSE))
