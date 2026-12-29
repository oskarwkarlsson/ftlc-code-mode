#!/usr/bin/env bash
set -euo pipefail

ROOT="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" >/dev/null && pwd)"
if [[ -n ${FTLC:-} ]]; then
    :
elif [[ -n ${FTLC_BIN:-} ]]; then
    FTLC=$FTLC_BIN
elif [[ -n ${HOME:-} && -f $HOME/.local/bin/ftlc && -x $HOME/.local/bin/ftlc ]]; then
    FTLC=$HOME/.local/bin/ftlc
else
    FTLC=$(command -v ftlc || echo "${HOME:-/root}/.local/bin/ftlc")
fi
OUT="${1:-$ROOT/build/ftlc-code-mode}"

mkdir -p -- "$(dirname -- "$OUT")"

flags=(-O3 -Wall -fhardened)
# Older FTLC releases lack static PIE. Only harden the host, never user cells.
if [[ $("$FTLC" help output 2>/dev/null || true) =~ [[:space:]]-pie([[:space:],]|$) ]]; then
    flags+=(-pie)
fi
t0=$(date +%s%3N)
"$FTLC" "${flags[@]}" -I "$ROOT/src" -o "$OUT" "$ROOT/src/main.cpp"
t1=$(date +%s%3N)

echo "Built $OUT with $("$FTLC" --version) in $((t1 - t0)) ms ($(stat -c%s -- "$OUT") bytes)"
