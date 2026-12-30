<p align="center">
  <img src="assets/banner.png" alt="ftlc-code-mode — space synthwave header" width="100%">
</p>

# ftlc-code-mode

A **C++23 Code Mode runtime powered by [FTLC](https://github.com/rysana-os/ftlc)**. Agents can batch workspace operations and native computation in a single cell. The runtime is a static binary and uses the FTLC compiler to build cells.

[Install](#install-and-update) · [Update](#update-code-mode-and-ftlc) · [Agent skill](#companion-skill-for-coding-agents) · [MCP setup](#use-as-an-mcp-server)

> **29 December 2026 · [Commit ef2e24b](https://github.com/oskarwkarlsson/ftlc-code-mode/commit/ef2e24bf510d2f7afe5c03d036f67323f9146650)**
> Tested with FTLC 0.5.4. The installer now includes the shared skill for Codex, Claude and Cursor. If you installed an earlier version, rerun the [curl installer](#install-and-update) once to get the skill and the new updater.

## Why `ftlc-code-mode`?

Instead of serial JSON tool calls (`grep` → `read` → `edit` → `sh`) or cold-starting an interpreter on every turn, agents run one fast C++23 cell:

- **Code Mode batching:** Orchestrate searches, edits, shell commands, and heavy numeric computation inside one C++23 cell instead of burning serial JSON tool turns.
- **Native speed + dependency-aware content-addressed caching:** Cold `-O3` cell compile+run takes tens of milliseconds. Cache hits typically take ~1–2 ms — including cells with standard `#include <...>` headers and verified workspace headers (validated by SHA-256 on each hit). Uncertain constructs still recompile conservatively. See [cache and output limits](#cache-and-output-limits).
- **Cross-cell persistence (without `dlopen`):** Because FTLC emits static executables only, sessions persist data in a host-side KV store (`cm::state_put` / `state_get` / `state_del` / `state_keys`) and shared structs/helpers via `ftlc_def`.
- **Context-first by design:**
  - MCP responses emit compact `content[0].text` only (no duplicate `structuredContent` JSON unless `--mcp-structured` is set).
  - A single output budget (`--max-output-bytes`, default 16 KiB) covers rendered evaluation text, including diagnostics, artifact references and the status footer. JSON framing and optional structured metadata are outside that budget.
  - Automatic ANSI escape stripping and `\r` progress-bar collapsing.
  - Per-line length cap on `grep` (default 300 chars) so minified files can't blow up context.
  - Delta-only `state` footer (`state +k1 -k2`) instead of repeating all keys every turn.
- **Structured FTLC diagnostics:** Parses `--diagnostics-format=json`, remaps line numbers back to your cell (line 1 = start of snippet), and returns `did you mean` labels and exact `fixit` replacements.
- **Zero sleep-poll loops:** Uses `poll()` on non-blocking pipes and wake pipes everywhere, with process-group `SIGINT` → `SIGKILL` timeout escalation.

## Quickstart

### Install and update

On **x86-64 Linux or WSL**, install with Bash, Git, curl, awk, `cmp` (GNU diffutils) and GNU coreutils. Review the [installer](scripts/install.sh) before running it.

```sh
curl -fsSL https://raw.githubusercontent.com/oskarwkarlsson/ftlc-code-mode/main/scripts/install.sh | bash
```

**Verify the installation** in a trusted directory. The following cell should print `42`.

```sh
export PATH="$HOME/.local/bin:$PATH"
ftlc-code-mode eval 'std::printf("%d\n", 6 * 7);'
```

The installer builds GitHub `main` in a temporary directory and puts `ftlc-code-mode` and `ftlc-update` in `~/.local/bin`. It reuses your compiler if available. Otherwise it downloads FTLC from the upstream GitHub release and checks the published SHA-256 before running it. It requires no sudo and leaves your shell profile alone.

### Update Code Mode and FTLC

Tested with [FTLC 0.5.4](https://github.com/rysana-os/ftlc/releases/tag/0.5.4) on x86-64 Linux. Run `ftlc-update --compiler` to upgrade an existing local compiler. Restart any running Code Mode servers after saving your session data. The compiler version is part of each cell's cache key, so you can leave the cache in place.

```sh
ftlc-update --check      # Compare versions without installing
ftlc-update              # Rebuild Code Mode, keeping the compiler
ftlc-update --compiler   # Upgrade the local compiler and rebuild Code Mode
ftlc-update --rollback   # Restore the previous runtime and bundled compiler
ftlc-update --no-skill   # Leave agent skills untouched on this run
ftlc-update --source .   # Rebuild from the current trusted checkout
ftlc-update --help       # Show all options
```

For a custom directory or a trusted local checkout, run `INSTALL_DIR="$HOME/tools/bin" bash scripts/install.sh --source .` and add that directory to `PATH`. The helper remembers its directory. If you manage FTLC elsewhere, keep `FTLC_BIN` set to its absolute path for both installation and execution, and update that compiler separately.

Before replacing the binaries, the installer compiles and runs a test cell with the candidate host and compiler. A failed download, build, checksum or test leaves the installed binaries unchanged. The updater keeps one previous runtime and its revision in `.ftlc-code-mode.previous` beside the executable, including the compiler when managed locally. Rollback verifies the backup and runs the same test offline. It leaves the updater, companion skill and externally managed compilers in place. Updaters installed before backup support cannot save a rollback snapshot on their first upgrade; rerun the installer once before relying on `--rollback`.

### Companion skill for coding agents

The [FTLC Code Mode skill](skills/ftlc-code-mode/SKILL.md) shows agents how to batch searches, spot incomplete results, keep output small and reuse session state. The installer and `ftlc-update` maintain a shared copy in `~/.agent/skills/ftlc-code-mode`. They link it into `~/.agents/skills` for Codex, `~/.claude/skills` for Claude and `~/.cursor/skills` for Cursor. Updates preserve local edits and existing links.

Reload skills or start a new agent session. [Configure MCP](#use-as-an-mcp-server) or use the CLI. To skip skill installation, append `-s -- --no-skill` after `bash` in the curl command above.

Try asking your agent to “Use ftlc-code-mode to count how many headers under src mention SearchInfo, then show where it’s defined.”

### Build manually

With [`ftlc`](https://github.com/rysana-os/ftlc) available on x86-64 Linux, run the following in a checkout.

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
- `ftlc_eval` — compile and optionally run a C++23 snippet (or full `main()`), with optional `check`, `session`, `opt`, `timeout_ms`, `max_output_bytes`, `diff_opt`, `wall`, `ubsan`, `reset`, `cache`.
- `ftlc_def` — register/append shared C++23 structs, helpers, or `#include`s compiled into subsequent cells.
- `ftlc_reset` — clear session KV state and defs.
- `ftlc_status` — inspect FTLC version, workspace, cache dir, and session summary.

### Check a cell before running it

```sh
ftlc-code-mode check --wall 'cm::write("report.txt", "ready");'
ftlc-code-mode check --json 'std::map<int, int> counts;'
```

The first command compiles and links without writing the report. The second intentionally omits `<map>` to demonstrate the include suggestion. A successful check can populate the cache for a subsequent `eval`. Checks reject `--reset` and `--diff-opt`. Compilation still reads source and headers, so use trusted inputs.

For MCP, confirm the server advertises `check` in the `ftlc_eval` schema before sending `{"code":"cm::write(\"report.txt\", \"ready\");","check":true}`. **Older MCP servers can ignore unknown fields and execute the cell.** Restart them after upgrading. Non-boolean `check` values (including `null`) are rejected with JSON-RPC `-32602` instead of running the cell.

- `--wall` enables `-Wall` and `-Wperf` (supported across FTLC 0.4.22+). Diagnostic JSON includes warning flags, help, notes and the compiler's `fixits` when available. `fixit` retains the first suggestion for older clients. Suggestions are never applied automatically.
- `eval --ubsan` runs the instrumented cell. Runtime reports from compiled cell or header files are detected across the full runtime stderr stream (even past the 16 MiB capture limit), set `ok=false`, and increment `ubsan_errors` even if the program exits zero. `exit_code` preserves the program's exit status (and nonzero exits also appear in the text footer). Run `--diff-opt` separately.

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
| `cm::glob(pattern, limit=200, info=nullptr)` | Globstar (`**`) file listing skipping `.git`, `target`, `node_modules`, `.venv`, etc. |
| `cm::grep_json(pattern, path="", glob="", limit=100, hashed=-1, info=nullptr)` | Regex search with per-line length cap. |
| `cm::sh(cmd, cwd="", timeout_ms=0)` | Scrubbed-env shell command returning `{code, ok, timed_out, elapsed_ms, stdout_str, stderr_str}`. |
| `cm::state_get/put/del/keys` | Host-persisted cross-cell KV store. |
| `cm::artifact_write(tag, content, ext="log")` | Persist large data or visualizations (e.g. `"svg"`, `"html"`, `"csv"`) to artifact storage and return the path. For binary files (e.g. PNG), write directly to `CM_ARTIFACT_DIR`. |
| `cm::parallel(fn1, fn2, ...)` | Run callables concurrently on native `std::thread`s. |
| `cm::show(val)` | Debug-print any value using `ftl::debug_string`. |
| `ftl::sha256_hex(s)` | Built-in FTLC SHA-256 helper. |

### Checking search completeness

Both helpers warn on stderr when a search is incomplete. To handle this in code, pass a `cm::SearchInfo` pointer. Each call replaces the previous status and suppresses the warning.

```cpp
cm::SearchInfo info;
auto hits = cm::grep_json("TODO", "src", "*.hpp", 100, -1, &info);
if (info.truncated()) {
    std::fprintf(stderr, "Incomplete search. Narrow the path or raise the match limit.\n");
    return 1;
}
std::printf("%s\n", hits.c_str());
```

`more_matches` means at least one match was omitted. `walk_limited` means traversal found more than 20,000 files. `skipped` counts filesystem errors and oversized text inputs (over 8 MiB). Check `first_skipped` for the first affected path. Directory walks exclude symlinks and ignored directories. Grep excludes files containing a NUL byte, checking only the first 8 KiB for oversized files.

### Cache and output limits

The host checks compiler identity before each evaluation and status request by `stat()`ing the resolved compiler path (following symlinks). Replacing the compiler binary or retargeting a symlink refreshes the version and cache key automatically. Note that an unchanged wrapper script executing a separately updated compiler binary at another path will not change the wrapper's `stat()` identity — point `FTLC_BIN` / `--ftlc` directly at the compiler (or symlink), restart the server, or pass `--no-cache` after updating behind a wrapper. Builds that emit compiler diagnostics or compiler stderr are not cached, so repeat `check` and `eval` calls consistently preserve default warnings and compiler messages. Cells using standard `#include <...>`, `#define`, or workspace `#include "..."` / `#embed "..."` headers use a two-level dependency manifest (`-MD -MF`) that validates every direct and transitive dependency by SHA-256, inode `(st_dev, st_ino)`, and canonical `realpath` before reusing a cached binary (invalidating immediately on edits, deletions, or symlink retargets). When dependency discovery is uncertain (`__has_include`, `__has_embed`, `#include_next`, inline `asm`/`.incbin`, macro token pasting `##`/`%:%:`/`#%:`/`%:#`, macro-computed includes, `__DATE__`/`__TIME__`, or shadowable quoted fallback includes across the wrapped cell, defs, or any transitive header), the host retains its conservative cache bypass and recompiles. Each prelude version has its own source directory and cache key.

Cell stdout and stderr are captured up to 16 MiB each. Oversized responses preserve previews and spill to a shared artifact store limited to 64 files and 16 MiB total. The host protects files created with `cm::artifact_write` during that evaluation. A write that would exceed either limit within one evaluation throws an exception. Stderr gets priority over stdout for the remaining space. Later evaluations can evict older files. Large diagnostic reports spill as JSON Lines, with complete diagnostics and an omission count shown when space permits.

If capture or storage cannot retain everything, the status footer reports lost bytes and structured responses include `stdout_dropped_bytes` or `stderr_dropped_bytes`. For larger data, write a workspace file directly. The separate `cm::sh` helper marks truncation at 4 MiB per stream.

## Tests & Benchmarks

```sh
bash tests/test_install.sh
uv run --no-project python tests/test_e2e.py
uv run --no-project python bench/bench.py
```

## Security Model

The Linux host builds with `-fhardened` (supported in FTLC 0.4.22+) and adds static `-pie` automatically when supported by the compiler (e.g. FTLC 0.5.4). These flags apply to the host only.

- Workspace confinement applies **only to the `cm::*` loopback file tools** (`read`, `write`, `edit`, `patch_lines`, `glob`, `grep_json`) and `cm::sh()` `cwd` (artifact reads are also allowed inside the runtime artifact dir).
- **Compiled C++23 cells run natively as the local user with NO OS sandbox** (even with `--no-shell`), and `cm::sh()` runs `/bin/sh -c` without an OS sandbox. Run inside a container/VM/sandbox wrapper if executing untrusted code.
- Secrets (`AWS_*`, `OPENAI_*`, `ANTHROPIC_*`, `GITHUB_TOKEN`, etc.) are stripped from both cells and `cm::sh()`; pass explicit names with `--allow-env <VAR>`.
- Subprocesses run in isolated process groups for clean `SIGINT` → `SIGKILL` timeout cleanup (including background grandchildren holding pipes open).

## License

MIT ([LICENSE](LICENSE))
