#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FTLC="${FTLC:-${FTLC_BIN:-$(command -v ftlc || echo "$HOME/.local/bin/ftlc")}}"
OUT="${1:-$ROOT/build/ftlc-code-mode}"

mkdir -p "$(dirname "$OUT")"

flags=(-O3 -Wall -fhardened)
# Older FTLC releases lack static PIE. Only harden the host, never user cells.
if [[ $("$FTLC" help output) == *"  -pie "* ]]; then
    flags+=(-pie)
fi
t0=$(date +%s%3N)
"$FTLC" "${flags[@]}" -I "$ROOT/src" -o "$OUT" "$ROOT/src/main.cpp"
t1=$(date +%s%3N)

echo "Built $OUT with $("$FTLC" --version) in $((t1 - t0)) ms ($(stat -c%s "$OUT") bytes)"
