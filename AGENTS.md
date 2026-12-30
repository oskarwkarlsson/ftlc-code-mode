# ftlc-code-mode

Fast C++23 Code Mode runtime powered by FTLC (`ftlc`), dogfooded as a single zero-dependency static binary.

## Architecture

- `src/json.hpp`: minimal strict RFC 8259 JSON parser and serializer.
- `src/config.hpp`: CLI/env configuration, workspace canonicalization, `ftlc` discovery, allowlist env scrubbing, `HashlineMode`.
- `src/fs_util.hpp`: atomic writes (preserving existing file mode), workspace path confinement, FNV-1a line hashing, ANSI/CR collapsing, line-boundary artifact spilling with oldest-written eviction, DP globstar matching.
- `src/proc.hpp`: `poll()`-based subprocess runner with pre-`fork()` argv/env/PATH resolution and process-group `SIGINT` → `SIGKILL` timeout escalation (including grandchildren and cancellation).
- `src/tools.hpp`: workspace-confined host tools (`read`, `write`, `edit`, `patch_lines`, `glob`, `grep`, `sh`, `state_*`, `artifact_write`, `list_tools`) and `SessionState` KV store with delta tracking.
- `src/prelude.hpp`: embedded `<cm_prelude.hpp>` header compiled into cells, providing NDJSON RPC over `CM_SOCK` plus `cm::parallel(...)` and `cm::show(...)`.
- `src/runner.hpp`: content-addressed build cache (`ftl::sha256_hex`, with two-level `v2` dependency manifests via FTLC `-MD -MF` verifying SHA-256, `(st_dev, st_ino)`, and `realpath` for `#include`/`#embed`, conservatively bypassed for `--wall`, diagnostics/compiler stderr, and uncertain constructs like `__has_include`/`__has_embed`, inline `asm`/`.incbin`, token pasting, macro-computed includes, or shadowable quoted includes), `stat()`-based compiler identity refresh, compile-only `check` mode, cell wrapping with C++23-aware `main()` detection, FTLC `--diagnostics-format=json` parsing with source-section line mapping and fixits, full-stream `--ubsan` report detection, `--diff-opt`, `poll()`-based cancellable `LoopbackServer`, and strict rendered output budget.
- `src/daemon.hpp`: Unix-socket NDJSON daemon (`serve`, `eval`, `check`, `def`, `reset`, `status`, `stop`). Keep `check` as a distinct wire command so older daemons reject it without executing code.
- `src/mcp.hpp`: MCP stdio JSON-RPC 2.0 server (`ftlc_eval`, `ftlc_def`, `ftlc_reset`, `ftlc_status`). Omits redundant `structuredContent` unless `--mcp-structured` is passed.
- `src/main.cpp`: CLI entry point.

## Build & Test

```sh
./build.sh
bash tests/test_install.sh
uv run --no-project python tests/test_e2e.py
uv run --no-project python bench/bench.py
```

## Agent Traps (FTLC Constraints)

1. No prebuilt libraries (`.o`, `.a`, `.so`, `-lz`, `-lssl`): compile sources directly or use stdlib/FTLC runtime headers.
2. No `dlopen` or shared libraries: cross-cell persistence uses host `cm::state_put/get/del` and `ftlc_def` shared headers.
3. No `std::wregex`, OpenMP, or `-fsanitize=address`. `-Wall` and `-fsanitize=undefined` work.
4. Present structured fix suggestions for review. Avoid `ftlc --fix` because it can change workspace headers.
5. `build.sh` compiles with `-O3 -Wall -fhardened` (plus `-pie` when supported by FTLC) and must finish with zero warnings.
