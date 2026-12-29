#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FTLC="${FTLC:-${FTLC_BIN:-$(command -v ftlc || echo "$HOME/.local/bin/ftlc")}}"
OUT="${1:-$ROOT/build/ftlc-code-mode}"

mkdir -p "$(dirname "$OUT")"

t0=$(date +%s%3N)
"$FTLC" -O3 -Wall -I "$ROOT/src" -o "$OUT" "$ROOT/src/main.cpp"
t1=$(date +%s%3N)

echo "Built $OUT with $("$FTLC" --version) in $((t1 - t0)) ms ($(stat -c%s "$OUT") bytes)"
