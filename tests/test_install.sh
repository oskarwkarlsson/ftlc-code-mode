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
INSTALL_DIR="$dest" bash "$root/scripts/install.sh" --source "$root" --no-skill
[[ ! -e $HOME/.agent && ! -e $HOME/.agents ]]
INSTALL_DIR="$dest" bash "$root/scripts/install.sh" --source "$root"
skill=$HOME/.agent/skills/ftlc-code-mode
cmp "$root/skills/ftlc-code-mode/SKILL.md" "$skill/SKILL.md"
for dir in "$HOME"/{.agents,.claude,.cursor}/skills; do
    [[ -L $dir/ftlc-code-mode && $dir/ftlc-code-mode -ef $skill ]]
done
[[ ! -e $dest/ftlc ]]
"$dest/ftlc-update" --help | grep -q -- '--compiler'
"$dest/ftlc-update" --source "$root"
[[ ! -e $HOME/.local/bin/ftlc-code-mode ]]
result=$("$dest/ftlc-code-mode" eval --workspace "$scratch" --socket "$scratch/no-daemon" \
    --no-shell 'std::printf("%d\n", 6 * 7);')
[[ $result == 42* ]]

# A managed skill follows updates, but user edits and independent links survive.
next="$scratch/next"
mkdir -p "$next/skills/ftlc-code-mode"
cp "$root/build.sh" "$next/"
ln -s "$root/src" "$next/src"
ln -s "$root/scripts" "$next/scripts"
cp "$skill/SKILL.md" "$next/skills/ftlc-code-mode/"
printf '\nNew version\n' >> "$next/skills/ftlc-code-mode/SKILL.md"
"$dest/ftlc-update" --source "$next"
cmp "$next/skills/ftlc-code-mode/SKILL.md" "$skill/SKILL.md"
printf 'Personal notes\n' >> "$skill/SKILL.md"
"$dest/ftlc-update" --source "$root"
grep -q 'Personal notes' "$skill/SKILL.md"
other="$scratch/other"
mkdir -p "$other/.cursor/skills"
ln -s "$other/unmanaged" "$other/.cursor/skills/ftlc-code-mode"
HOME="$other" "$dest/ftlc-update" --source "$root"
[[ $(readlink "$other/.cursor/skills/ftlc-code-mode") == "$other/unmanaged" ]]

before=$(sha256sum "$dest/ftlc-code-mode" "$dest/ftlc-update" "$compiler")
# Exercise an actual revision change without a network checkout.
printf 'earlier-build\n' | tee "$dest/.ftlc-code-mode.rev" >/dev/null
"$dest/ftlc-update" --source "$root" --no-skill
[[ $(<"$dest/.ftlc-code-mode.rev") == local ]]
"$dest/ftlc-update" --rollback
[[ $(<"$dest/.ftlc-code-mode.rev") == earlier-build ]]
printf 'corrupt\n' >> "$dest/.ftlc-code-mode.previous/ftlc-code-mode"
if "$dest/ftlc-update" --rollback; then
    echo 'Corrupted rollback unexpectedly installed' >&2
    exit 1
fi
mkdir -p "$scratch/broken/src" "$scratch/broken/scripts"
cp "$root/build.sh" "$scratch/broken/"
cp "$root/scripts/install.sh" "$scratch/broken/scripts/"
printf '#error intentional install test\n' | tee "$scratch/broken/src/main.cpp" >/dev/null
if "$dest/ftlc-update" --source "$scratch/broken"; then
    echo 'Invalid source unexpectedly installed' >&2
    exit 1
fi
# A host that builds and launches but cannot evaluate a cell must fail staging.
printf 'int main(){return 0;}\n' | tee "$scratch/broken/src/main.cpp" >/dev/null
if "$dest/ftlc-update" --source "$scratch/broken" --no-skill; then
    echo 'Broken cell runtime unexpectedly installed' >&2
    exit 1
fi
if "$dest/ftlc-update" --compiler --source "$root"; then
    echo 'External compiler unexpectedly replaced' >&2
    exit 1
fi
[[ $(sha256sum "$dest/ftlc-code-mode" "$dest/ftlc-update" "$compiler") == "$before" ]]
[[ -z $(find "$dest" -name '.ftlc-install.*' -print -quit) ]]
echo 'Installer checks passed.'
