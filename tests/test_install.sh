#!/usr/bin/env bash
# Offline installer regression checks. Uses the real compiler, never a user's install.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
scratch=$(mktemp -d)
trap 'rm -r -- "$scratch"' EXIT
compiler=${FTLC_BIN:-$(command -v ftlc || true)}
if [[ ! -x $compiler ]]; then
    echo 'SKIP: set FTLC_BIN or put ftlc on PATH.'
    exit 0
fi
export FTLC_BIN="$compiler" HOME="$scratch/home"
dest="$scratch/custom bin"
unset INSTALL_DIR
INSTALL_DIR="$dest" bash "$root/scripts/install.sh" --source "$root"
[[ ! -e $dest/ftlc ]]
"$dest/ftlc-update" --help | grep -q -- '--compiler'
"$dest/ftlc-update" --source "$root"
[[ ! -e $HOME/.local/bin/ftlc-code-mode ]]
result=$("$dest/ftlc-code-mode" eval --workspace "$scratch" --socket "$scratch/no-daemon" \
    --no-shell 'std::printf("%d\n", 6 * 7);')
[[ $result == 42* ]]

before=$(sha256sum "$dest/ftlc-code-mode" "$dest/ftlc-update" "$compiler")
mkdir -p "$scratch/broken/src" "$scratch/broken/scripts"
cp "$root/scripts/install.sh" "$scratch/broken/scripts/"
printf '#error intentional install test\n' | tee "$scratch/broken/src/main.cpp" >/dev/null
if "$dest/ftlc-update" --source "$scratch/broken"; then
    echo 'Invalid source unexpectedly installed' >&2
    exit 1
fi
if "$dest/ftlc-update" --compiler --source "$root"; then
    echo 'External compiler unexpectedly replaced' >&2
    exit 1
fi
[[ $(sha256sum "$dest/ftlc-code-mode" "$dest/ftlc-update" "$compiler") == "$before" ]]
[[ -z $(find "$dest" -name '.ftlc-install.*' -print -quit) ]]
echo 'Installer checks passed.'
