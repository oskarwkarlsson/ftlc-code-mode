#!/usr/bin/env bash
# Offline installer regression checks. Uses the real compiler, never a user's install.
set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." >/dev/null && pwd)
scratch=$(mktemp -d)
short_rt=$(mktemp -d /tmp/ftlc-inst-rt.XXXXXXXX)
trap 'chmod -R u+w -- "$scratch" "$short_rt" 2>/dev/null || true; rm -rf -- "$scratch" "$short_rt"' EXIT
compiler=${FTLC_BIN:-$(command -v ftlc || true)}
if [[ ! -x $compiler ]]; then
    echo 'SKIP: set FTLC_BIN or put ftlc on PATH.'
    exit 0
fi
export FTLC_BIN="$compiler" HOME="$scratch/home" XDG_RUNTIME_DIR="$short_rt" XDG_CACHE_HOME="$scratch/xdg-cache"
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
result=$("$dest/ftlc-code-mode" eval --workspace "$scratch" --socket "$short_rt/no-daemon" \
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

# bd-lll.1: Preserve rollback target A across failed updates (missing skill, failed final move,
# failed skill install) with distinguishable hosts and bundled compilers, then roll back to A.
make_checkout() {
    local dir=$1 tag=$2 with_skill=$3 extra_skill=${4:-}
    mkdir -p "$dir/src" "$dir/scripts"
    cp "$root/build.sh" "$dir/"
    cp "$root/scripts/install.sh" "$dir/scripts/"
    for f in "$root/src"/*.hpp; do
        ln -s "$f" "$dir/src/$(basename "$f")"
    done
    sed "s/ftlc-code-mode - fast C++23/ftlc-code-mode ($tag) - fast C++23/" "$root/src/main.cpp" > "$dir/src/main.cpp"
    if [[ $with_skill == yes ]]; then
        mkdir -p "$dir/skills/ftlc-code-mode"
        cp "$root/skills/ftlc-code-mode/SKILL.md" "$dir/skills/ftlc-code-mode/"
        if [[ -n $extra_skill ]]; then
            printf '\n%s\n' "$extra_skill" >> "$dir/skills/ftlc-code-mode/SKILL.md"
        fi
    fi
}

make_bundled_compiler() {
    local path=$1 ver=$2 tag=$3
    cat > "$path" <<EOF
#!/usr/bin/env bash
# $tag
if [[ \${1:-} == --version ]]; then
    echo "ftlc $ver ($tag)"
    exit 0
fi
exec "$compiler" "\$@"
EOF
    chmod 755 "$path"
}

fake_bin="$scratch/fake-bin"
mkdir -p "$fake_bin"
cat > "$fake_bin/curl" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
out='' url=''
while (($#)); do
    case "$1" in
        -o) out=$2; shift ;;
        https://*) url=$1 ;;
    esac
    shift
done
case "$url" in
    */latest.txt)
        printf '%s\n' "$FAKE_FTLC_VER"
        ;;
    */checksums.txt)
        sum=$(sha256sum < "$FAKE_FTLC_FILE" | awk '{print $1}')
        printf '%s  ftlc-x64-linux\n' "$sum"
        ;;
    */ftlc-x64-linux)
        cp -- "$FAKE_FTLC_FILE" "$out"
        ;;
    *)
        echo "unexpected curl url: $url" >&2
        exit 1
        ;;
esac
EOF
chmod 755 "$fake_bin/curl"

make_checkout "$scratch/src-a" "BUILD_A_MARKER" yes
make_checkout "$scratch/src-b" "BUILD_B_MARKER" yes
make_checkout "$scratch/src-c-noskill" "BUILD_C_MARKER" no
make_checkout "$scratch/src-c-full" "BUILD_C_MARKER" yes "Skill C update"
make_bundled_compiler "$scratch/comp-a" "9.0.1" "test-A"
make_bundled_compiler "$scratch/comp-b" "9.0.2" "test-B"
make_bundled_compiler "$scratch/comp-c" "9.0.3" "test-C"

rb_dest="$scratch/rb-bin"
rb_home="$scratch/rb-home"
mkdir -p "$rb_home"
# Hide any ftlc binary on PATH without losing system utilities even if ftlc lives in /usr/bin.
clean_path=''
shadow_idx=0
IFS=: read -ra path_parts <<< "$PATH"
for p in "${path_parts[@]}"; do
    [[ -n $p ]] || continue
    if [[ -f $p/ftlc && -x $p/ftlc ]]; then
        shadow="$scratch/no-ftlc-$((++shadow_idx))"
        mkdir -p "$shadow"
        for bin in "$p"/*; do
            [[ -e $bin || -L $bin ]] || continue
            [[ ${bin##*/} == ftlc ]] && continue
            ln -s -- "$bin" "$shadow/${bin##*/}"
        done
        clean_path="${clean_path:+$clean_path:}$shadow"
    else
        clean_path="${clean_path:+$clean_path:}$p"
    fi
done

# Install A with bundled compiler A.
(
    unset FTLC_BIN
    INSTALL_DIR="$rb_dest" HOME="$rb_home" PATH="$fake_bin:$clean_path" \
        FAKE_FTLC_VER=9.0.1 FAKE_FTLC_FILE="$scratch/comp-a" \
        bash "$scratch/src-a/scripts/install.sh" --source "$scratch/src-a"
)
"$rb_dest/ftlc-code-mode" --help | grep -q 'BUILD_A_MARKER'
[[ $("$rb_dest/ftlc" --version) == 'ftlc 9.0.1 (test-A)' ]]
printf 'rev-A\n' > "$rb_dest/.ftlc-code-mode.rev"
sum_a=$(cd "$rb_dest" && sha256sum ftlc-code-mode .ftlc-code-mode.rev ftlc)

# Upgrade to B with bundled compiler B; A becomes the rollback target.
(
    unset FTLC_BIN
    HOME="$rb_home" PATH="$fake_bin:$clean_path" \
        FAKE_FTLC_VER=9.0.2 FAKE_FTLC_FILE="$scratch/comp-b" \
        "$rb_dest/ftlc-update" --compiler --source "$scratch/src-b"
)
"$rb_dest/ftlc-code-mode" --help | grep -q 'BUILD_B_MARKER'
[[ $("$rb_dest/ftlc" --version) == 'ftlc 9.0.2 (test-B)' ]]
[[ $(cd "$rb_dest/.ftlc-code-mode.previous" && sha256sum ftlc-code-mode .ftlc-code-mode.rev ftlc) == "$sum_a" ]]
live_b=$(cd "$rb_dest" && sha256sum ftlc-code-mode ftlc-update .ftlc-code-mode.rev ftlc)
prev_a=$(cd "$rb_dest/.ftlc-code-mode.previous" && sha256sum ftlc-code-mode .ftlc-code-mode.rev ftlc checksums)

# 1) Failed update from buildable checkout missing the skill must preserve B live and A in backup.
if (
    unset FTLC_BIN
    HOME="$rb_home" PATH="$fake_bin:$clean_path" \
        FAKE_FTLC_VER=9.0.3 FAKE_FTLC_FILE="$scratch/comp-c" \
        "$rb_dest/ftlc-update" --compiler --source "$scratch/src-c-noskill"
); then
    echo 'Missing-skill update unexpectedly succeeded' >&2
    exit 1
fi
[[ $(cd "$rb_dest" && sha256sum ftlc-code-mode ftlc-update .ftlc-code-mode.rev ftlc) == "$live_b" ]]
[[ $(cd "$rb_dest/.ftlc-code-mode.previous" && sha256sum ftlc-code-mode .ftlc-code-mode.rev ftlc checksums) == "$prev_a" ]]

# 2) Failed final move (after ftlc, ftlc-code-mode, and ftlc-update moved) must recover B and keep A.
fail_mv_bin="$scratch/fail-mv-bin"
real_mv=$(command -v mv)
mkdir -p "$fail_mv_bin"
cat > "$fail_mv_bin/mv" <<EOF
#!/usr/bin/env bash
for arg in "\$@"; do
    prev_arg=\${last_arg:-}
    last_arg=\$arg
done
if [[ \${last_arg:-} == "$rb_dest/.ftlc-code-mode.rev" && \${prev_arg:-} != */orig/* ]]; then
    echo "injected mv failure for \$last_arg" >&2
    exit 1
fi
exec "$real_mv" "\$@"
EOF
chmod 755 "$fail_mv_bin/mv"
if (
    unset FTLC_BIN
    HOME="$rb_home" PATH="$fail_mv_bin:$fake_bin:$clean_path" \
        FAKE_FTLC_VER=9.0.3 FAKE_FTLC_FILE="$scratch/comp-c" \
        "$rb_dest/ftlc-update" --compiler --source "$scratch/src-c-full"
); then
    echo 'Failed-final-move update unexpectedly succeeded' >&2
    exit 1
fi
[[ $(cd "$rb_dest" && sha256sum ftlc-code-mode ftlc-update .ftlc-code-mode.rev ftlc) == "$live_b" ]]
[[ $(cd "$rb_dest/.ftlc-code-mode.previous" && sha256sum ftlc-code-mode .ftlc-code-mode.rev ftlc checksums) == "$prev_a" ]]

# 3) Late failure inside install_skill AFTER SKILL.md and skill.sha256 were updated
# (blocked by a regular file at ~/.claude/skills, which fails even as root) must recover
# live B, backup A, and B's original SKILL.md + skill.sha256 with no leftover temp files.
skill_b_sum=$(sha256sum "$rb_home/.agent/skills/ftlc-code-mode/SKILL.md" "$rb_home/.local/state/ftlc-code-mode/skill.sha256")
rm -rf -- "$rb_home/.claude/skills"
printf 'blocker\n' > "$rb_home/.claude/skills"
late_rc=0
(
    unset FTLC_BIN
    HOME="$rb_home" PATH="$fake_bin:$clean_path" \
        FAKE_FTLC_VER=9.0.3 FAKE_FTLC_FILE="$scratch/comp-c" \
        "$rb_dest/ftlc-update" --compiler --source "$scratch/src-c-full"
) || late_rc=$?
rm -f -- "$rb_home/.claude/skills"
mkdir -p -- "$rb_home/.claude/skills"
if [[ $late_rc -eq 0 ]]; then
    echo 'Late skill-install failure unexpectedly succeeded' >&2
    exit 1
fi
[[ $(cd "$rb_dest" && sha256sum ftlc-code-mode ftlc-update .ftlc-code-mode.rev ftlc) == "$live_b" ]]
[[ $(cd "$rb_dest/.ftlc-code-mode.previous" && sha256sum ftlc-code-mode .ftlc-code-mode.rev ftlc checksums) == "$prev_a" ]]
[[ $(sha256sum "$rb_home/.agent/skills/ftlc-code-mode/SKILL.md" "$rb_home/.local/state/ftlc-code-mode/skill.sha256") == "$skill_b_sum" ]]
[[ -z $(find "$rb_home/.agent/skills/ftlc-code-mode" "$rb_home/.local/state/ftlc-code-mode" -name '.*.*' -print -quit) ]]

# 4) Rollback over an external compiler must be rejected when backup includes a bundled compiler,
# and a failed mv during rollback must recover live B and preserve backup A.
if (
    HOME="$rb_home" FTLC_BIN="$compiler" "$rb_dest/ftlc-update" --rollback
); then
    echo 'Rollback over external compiler unexpectedly succeeded' >&2
    exit 1
fi
if (
    unset FTLC_BIN
    HOME="$rb_home" PATH="$fail_mv_bin:$clean_path" "$rb_dest/ftlc-update" --rollback
); then
    echo 'Failed-mv rollback unexpectedly succeeded' >&2
    exit 1
fi
[[ $(cd "$rb_dest" && sha256sum ftlc-code-mode ftlc-update .ftlc-code-mode.rev ftlc) == "$live_b" ]]
[[ $(cd "$rb_dest/.ftlc-code-mode.previous" && sha256sum ftlc-code-mode .ftlc-code-mode.rev ftlc checksums) == "$prev_a" ]]

# 5) Actual rollback restores host A and bundled compiler A cleanly even with non-canonical FTLC_BIN.
(
    HOME="$rb_home" PATH="$clean_path" FTLC_BIN="$rb_dest/./ftlc" "$rb_dest/ftlc-update" --rollback
)
[[ $(cd "$rb_dest" && sha256sum ftlc-code-mode .ftlc-code-mode.rev ftlc) == "$sum_a" ]]
"$rb_dest/ftlc-code-mode" --help | grep -q 'BUILD_A_MARKER'
[[ $("$rb_dest/ftlc" --version) == 'ftlc 9.0.1 (test-A)' ]]
rb_res=$("$rb_dest/ftlc-code-mode" eval --workspace "$scratch" --socket "$short_rt/rb-no-daemon" \
    --no-shell --ftlc "$rb_dest/ftlc" 'std::printf("%d\n", 6 * 7);')
[[ $rb_res == 42* ]]
[[ -z $(find "$rb_dest" -name '.ftlc-install.*' -print -quit) ]]

# bd-lll.3: Install, update, and rollback succeed with INSTALL_DIR > 80 bytes, long TMPDIR,
# and relative FTLC_BIN during rollback, leaving no src-* dirs behind.
long_dest="$scratch/very-long-install-path-segment-one/very-long-install-path-segment-two/very-long-bin-dir"
(( ${#long_dest} > 90 ))
long_rt="$scratch/long-xdg-rt"
long_cache="$scratch/long-xdg-cache"
long_tmp="$scratch/very-long-tmpdir-segment-for-fallback-check"
mkdir -p "$long_rt" "$long_cache" "$long_tmp"
(
    XDG_RUNTIME_DIR="$long_rt" XDG_CACHE_HOME="$long_cache" TMPDIR="$long_tmp" \
        INSTALL_DIR="$long_dest" bash "$scratch/src-a/scripts/install.sh" --source "$scratch/src-a" --no-skill
)
printf 'long-rev-A\n' > "$long_dest/.ftlc-code-mode.rev"
(
    XDG_RUNTIME_DIR="$long_rt" XDG_CACHE_HOME="$long_cache" TMPDIR="$long_tmp" \
        "$long_dest/ftlc-update" --source "$scratch/src-b" --no-skill
)
"$long_dest/ftlc-code-mode" --help | grep -q 'BUILD_B_MARKER'
ln -s "$compiler" "$scratch/rel-ftlc"
(
    cd "$scratch"
    XDG_RUNTIME_DIR="$long_rt" XDG_CACHE_HOME="$long_cache" TMPDIR="$long_tmp" \
        FTLC_BIN="./rel-ftlc" "$long_dest/ftlc-update" --rollback
)
"$long_dest/ftlc-code-mode" --help | grep -q 'BUILD_A_MARKER'
[[ -z $(find "$long_rt" "$long_cache" "$long_tmp" "$long_dest" -name 'src-*' -print -quit) ]]
[[ -z $(find "$long_dest" -name '.ftlc-install.*' -print -quit) ]]
echo 'Installer checks passed.'
