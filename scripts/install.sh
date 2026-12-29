#!/usr/bin/env bash
# The final call is deliberately last so an interrupted curl cannot start a partial install.
set -euo pipefail

usage() {
    cat <<'HELP'
FTLC Code Mode · Linux x86-64

  ftlc-update                Build and install Code Mode from GitHub main
  ftlc-update --check        Show local and upstream versions without installing
  ftlc-update --compiler     Also download the latest FTLC compiler and rebuild
  ftlc-update --rollback     Restore the previous runtime and bundled compiler
  ftlc-update --no-skill     Leave agent skills untouched for this run
  ftlc-update --source DIR   Build from a trusted checkout instead of GitHub
  ftlc-update --help         Print this guide

Install defaults to ~/.local/bin. Set INSTALL_DIR to choose a different directory.
The shared skill in ~/.agent/skills is linked for Codex, Claude and Cursor.
The installed helper updates its own directory. Existing compilers are reused
unless --compiler is requested. External compilers must be updated separately.
Save session data and restart running MCP servers or daemons after an update.
HELP
}

fetch() {
    curl --proto '=https' --proto-redir '=https' --connect-timeout 15 --max-time 180 \
        --retry 2 -fsSL "$@"
}

fail() {
    printf 'ftlc-update: %s\n' "$*" >&2
    exit 1
}

stage=''
probe_rt=''
commit_dest=''
commit_previous=''
commit_active=false
commit_rotated_previous=false
commit_had_previous=false
commit_moved=()
skill_file=''
skill_state_file=''
skill_touched=false
skill_tmp_file=''
skill_tmp_digest=''
skill_links_created=()

recover_commit() {
    local t l failed=false
    if [[ -n $skill_tmp_file && -e $skill_tmp_file ]]; then
        rm -f -- "$skill_tmp_file" || failed=true
    fi
    if [[ -n $skill_tmp_digest && -e $skill_tmp_digest ]]; then
        rm -f -- "$skill_tmp_digest" || failed=true
    fi
    if $skill_touched; then
        if [[ -f $stage/orig-skill/SKILL.md ]]; then
            if [[ ! -f $skill_file ]] || ! cmp -s -- "$stage/orig-skill/SKILL.md" "$skill_file"; then
                mv -fT -- "$stage/orig-skill/SKILL.md" "$skill_file" ||
                    cp -pf -- "$stage/orig-skill/SKILL.md" "$skill_file" ||
                    failed=true
            fi
        elif [[ -n $skill_file && -e $skill_file ]]; then
            rm -f -- "$skill_file" || failed=true
        fi
        if [[ -f $stage/orig-skill/skill.sha256 ]]; then
            if [[ ! -f $skill_state_file ]] || ! cmp -s -- "$stage/orig-skill/skill.sha256" "$skill_state_file"; then
                mv -fT -- "$stage/orig-skill/skill.sha256" "$skill_state_file" ||
                    cp -pf -- "$stage/orig-skill/skill.sha256" "$skill_state_file" ||
                    failed=true
            fi
        elif [[ -n $skill_state_file && -e $skill_state_file ]]; then
            rm -f -- "$skill_state_file" || failed=true
        fi
        if ((${#skill_links_created[@]})); then
            for l in "${skill_links_created[@]}"; do
                rm -f -- "$l" || failed=true
            done
        fi
    fi
    if ((${#commit_moved[@]})); then
        for t in "${commit_moved[@]}"; do
            if [[ -f $stage/orig/$t ]]; then
                if [[ ! -f $commit_dest/$t ]] || ! cmp -s -- "$stage/orig/$t" "$commit_dest/$t"; then
                    mv -fT -- "$stage/orig/$t" "$commit_dest/$t" ||
                        cp -pf -- "$stage/orig/$t" "$commit_dest/$t" ||
                        failed=true
                fi
            else
                rm -f -- "$commit_dest/$t" || failed=true
            fi
        done
    fi
    if $commit_rotated_previous; then
        if [[ -d $commit_previous ]]; then
            mv -T -- "$commit_previous" "$stage/failed-previous" ||
                rm -rf -- "$commit_previous" || failed=true
        fi
        if $commit_had_previous && [[ -d $stage/retired ]]; then
            mv -T -- "$stage/retired" "$commit_previous" || failed=true
        fi
    fi
    if $failed; then
        printf 'ftlc-update: Failed to fully restore previous installation in %s.\n' "$commit_dest" >&2
        return 1
    fi
    printf 'ftlc-update: Restored previous installation in %s.\n' "$commit_dest" >&2
    return 0
}

cleanup() {
    local status=$? keep_stage=false
    set +e
    if $commit_active && [[ -n $stage && -d $stage ]]; then
        if ! recover_commit; then
            keep_stage=true
            printf 'ftlc-update: Preserving recovery staging directory: %s\n' "$stage" >&2
        fi
    fi
    if [[ -n $probe_rt && -d $probe_rt ]]; then
        chmod -R u+w -- "$probe_rt" 2>/dev/null || true
        rm -rf -- "$probe_rt"
    fi
    if ! $keep_stage && [[ -n $stage && -d $stage ]]; then
        chmod -R u+w -- "$stage" 2>/dev/null || true
        rm -rf -- "$stage"
    fi
    return "$status"
}

validate_skill_source() {
    local src="$1/skills/ftlc-code-mode/SKILL.md"
    [[ -f $src && -s $src && ! -L $src ]] || fail "Missing skill: $src"
}

validate_backup_dir() {
    local dir=$1 tool
    [[ -f $dir/checksums && ! -L $dir/checksums ]] || fail 'Unrecognized backup directory.'
    for tool in "$dir"/* "$dir"/.[!.]* "$dir"/..?*; do
        [[ -e $tool || -L $tool ]] || continue
        [[ -f $tool && ! -L $tool ]] || fail 'Unexpected file in backup directory.'
        case "${tool##*/}" in
            ftlc|ftlc-code-mode|.ftlc-code-mode.rev|checksums) ;;
            *) fail 'Unexpected file in backup directory.' ;;
        esac
    done
}

install_skill() {
    local src="$1/skills/ftlc-code-mode/SKILL.md"
    local base="$HOME/.agent/skills/ftlc-code-mode"
    local state="$HOME/.local/state/ftlc-code-mode"
    local file="$base/SKILL.md" digest previous='' dir link
    validate_skill_source "$1"
    if [[ -L $base || -L $file || ( -e $file && ! -f $file ) ]]; then
        printf 'Keeping existing skill path %s\n' "$base" >&2
        return
    fi
    if [[ -f $state/skill.sha256 ]]; then
        previous=$(<"$state/skill.sha256")
    fi
    if [[ -f $file ]] && ! cmp -s -- "$src" "$file"; then
        digest=$(sha256sum < "$file")
        if [[ ${digest%% *} != "$previous" ]]; then
            printf 'Keeping locally edited skill %s\n' "$file" >&2
            return
        fi
    fi
    mkdir -p -- "$stage/orig-skill"
    if [[ -f $file ]]; then
        cp -p -- "$file" "$stage/orig-skill/SKILL.md"
    fi
    if [[ -f $state/skill.sha256 ]]; then
        cp -p -- "$state/skill.sha256" "$stage/orig-skill/skill.sha256"
    fi
    skill_file=$file
    skill_state_file=$state/skill.sha256
    skill_links_created=()
    skill_tmp_file=''
    skill_tmp_digest=''
    skill_touched=true
    mkdir -p -- "$base" "$state"
    # Stage both temp files before replacing SKILL.md so a digest-dir failure cannot leave a mismatch.
    if [[ ! -f $file ]] || ! cmp -s -- "$src" "$file"; then
        skill_tmp_file=$(mktemp "$base/.skill.XXXXXXXX")
        install -m 644 -- "$src" "$skill_tmp_file"
    fi
    digest=$(sha256sum < "$src")
    skill_tmp_digest=$(mktemp "$state/.digest.XXXXXXXX")
    printf '%s\n' "${digest%% *}" | tee "$skill_tmp_digest" >/dev/null
    if [[ -n $skill_tmp_file ]]; then
        mv -fT -- "$skill_tmp_file" "$file"
        skill_tmp_file=''
    fi
    mv -fT -- "$skill_tmp_digest" "$state/skill.sha256"
    skill_tmp_digest=''
    for dir in "$HOME"/{.agents,.claude,.cursor}/skills; do
        mkdir -p -- "$dir"
        link=$dir/ftlc-code-mode
        if [[ ! -e $link && ! -L $link ]]; then
            ln -sT -- "$base" "$link"
            skill_links_created+=("$link")
        elif [[ ! $link -ef $base ]]; then
            printf 'Keeping existing agent skill %s\n' "$link" >&2
        fi
    done
    printf 'Shared skill ready at %s\n' "$base"
}

smoke_test() {
    local host=$1 compiler=$2 result tmp_base=${TMPDIR:-/tmp}
    # Isolate socket and runtime dir in a short private directory so long INSTALL_DIR
    # paths never hit the Unix sun_path limit or leave src-* dirs in XDG_RUNTIME_DIR.
    # Keep the compiled probe executable under $stage so noexec /tmp mounts still work.
    if (( ${#tmp_base} > 15 )); then
        tmp_base=/tmp
    fi
    probe_rt=$(mktemp -d "$tmp_base/ftlc-probe.XXXXXXXX")
    if ! result=$(HOME="$probe_rt" XDG_RUNTIME_DIR="$probe_rt" XDG_CACHE_HOME="$probe_rt" \
        "$host" eval --workspace "$probe_rt" --socket "$probe_rt/p.sock" \
        --cache-dir "$stage/probe-cache" --no-cache --no-shell --ftlc "$compiler" \
        'std::printf("%d\n", 6 * 7);'); then
        [[ -z $result ]] || printf '%s\n' "$result" >&2
        fail 'Test cell failed. Installation unchanged.'
    fi
    rm -rf -- "$probe_rt"
    probe_rt=''
    [[ $result == 42$'\n'* ]] || fail 'Unexpected test cell result. Installation unchanged.'
}

main() {
    local repo=https://github.com/oskarwkarlsson/ftlc-code-mode.git
    local releases=https://github.com/rysana-os/ftlc/releases
    local dest='' source_dir='' check=false upgrade=false skill=true
    local compiler='' current=missing latest revision installed=unknown tool expected actual
    local rollback=false previous
    while (($#)); do
        case "$1" in
            -h|--help) usage; return ;;
            --check) check=true ;;
            --compiler) upgrade=true ;;
            --rollback) rollback=true ;;
            --no-skill) skill=false ;;
            --source) [[ -n ${2:-} ]] || fail 'Pass a checkout directory after --source.'
                      source_dir=$2; shift ;;
            *) fail "Unknown option: $1. Try --help." ;;
        esac
        shift
    done
    [[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || fail 'Requires x86-64 Linux or WSL.'
    for tool in curl git sha256sum mktemp realpath awk cmp; do
        command -v "$tool" >/dev/null || fail "Install $tool first."
    done
    if [[ -n ${INSTALL_DIR:-} ]]; then
        dest=$INSTALL_DIR
    elif [[ $0 == */ftlc-update || $0 == ftlc-update ]]; then
        dest=$(dirname -- "$(realpath -- "$0")")
    elif [[ -n ${HOME:-} ]]; then
        dest=$HOME/.local/bin
    else
        fail 'Set HOME or INSTALL_DIR.'
    fi
    dest=$(realpath -m -- "$dest")
    previous=$dest/.ftlc-code-mode.previous
    if $rollback && { $check || $upgrade || [[ -n $source_dir ]]; }; then
        fail 'Use --rollback by itself.'
    fi
    if ! $rollback && ! $check && $skill && [[ -z ${HOME:-} ]]; then
        fail 'HOME is not set; set HOME or pass --no-skill.'
    fi
    if [[ -n ${FTLC_BIN:-} ]]; then
        compiler=$(command -v -- "$FTLC_BIN") || fail 'FTLC_BIN is not executable.'
    elif [[ -f $dest/ftlc && -x $dest/ftlc ]]; then
        compiler=$dest/ftlc
    elif [[ -n ${HOME:-} && -f $HOME/.local/bin/ftlc && -x $HOME/.local/bin/ftlc ]]; then
        compiler=$HOME/.local/bin/ftlc
    else
        compiler=$(command -v ftlc || true)
    fi
    if [[ -n $compiler ]]; then
        compiler=$(realpath -- "$compiler")
        if ! $rollback; then
            current=$("$compiler" --version) || fail "Cannot run $compiler."
        fi
    fi
    if [[ -f $dest/ftlc-code-mode && -f $dest/.ftlc-code-mode.rev ]]; then
        installed=$(<"$dest/.ftlc-code-mode.rev")
    fi
    if $check; then
        [[ -z $source_dir && $upgrade == false ]] || fail 'Use --check by itself.'
        revision=$(git ls-remote --exit-code "$repo" refs/heads/main | cut -f1)
        latest=$(fetch "$releases/latest/download/latest.txt")
        printf 'Code Mode  installed %.12s  |  main %.12s\n' "$installed" "$revision"
        printf 'Compiler   %s  |  latest %s\n' "$current" "$latest"
        printf 'Directory  %s\n' "$dest"
        return
    fi
    if $upgrade && [[ -n $compiler && $compiler != "$dest/ftlc" ]]; then
        fail "External compiler at $compiler. Update it separately, then run ftlc-update."
    fi
    mkdir -p -- "$dest"
    for tool in ftlc-code-mode ftlc-update .ftlc-code-mode.rev; do
        [[ ! -L $dest/$tool && ( ! -e $dest/$tool || -f $dest/$tool ) ]] ||
            fail "Refusing to replace symlink or special file: $dest/$tool"
    done
    stage=$(mktemp -d "$dest/.ftlc-install.XXXXXXXX")
    trap cleanup EXIT
    [[ ! -L $previous && ( ! -e $previous || -d $previous ) ]] ||
        fail 'Refusing an invalid backup directory.'
    if $rollback; then
        [[ -d $previous ]] || fail 'No previous installation saved.'
        validate_backup_dir "$previous"
        local -a restore=(ftlc-code-mode .ftlc-code-mode.rev)
        if [[ -f $previous/ftlc ]]; then
            [[ ! -L $dest/ftlc && ( ! -e $dest/ftlc || -f $dest/ftlc ) ]] ||
                fail "Refusing to replace symlink or special file: $dest/ftlc"
            [[ -z $compiler || $compiler == "$dest/ftlc" ]] ||
                fail 'Cannot roll back over an external compiler.'
            restore+=(ftlc)
            compiler=$stage/ftlc
        fi
        [[ -n $compiler ]] || fail 'No compiler available to verify rollback.'
        for tool in "${restore[@]}"; do
            [[ -f $previous/$tool && ! -L $previous/$tool ]] ||
                fail 'Backup is incomplete. Installation unchanged.'
            cp -p -- "$previous/$tool" "$stage/$tool"
        done
        (cd "$stage" && sha256sum "${restore[@]}") | cmp -s - "$previous/checksums" ||
            fail 'Backup checksum mismatch. Installation unchanged.'
        smoke_test "$stage/ftlc-code-mode" "$compiler"
        mkdir "$stage/orig"
        for tool in "${restore[@]}"; do
            if [[ -e $dest/$tool ]]; then
                cp -p -- "$dest/$tool" "$stage/orig/$tool"
            fi
        done
        commit_dest=$dest
        commit_previous=$previous
        commit_had_previous=false
        commit_rotated_previous=false
        commit_moved=()
        commit_active=true
        for tool in "${restore[@]}"; do
            commit_moved+=("$tool")
            mv -fT -- "$stage/$tool" "$dest/$tool" || fail "Failed to restore $dest/$tool."
        done
        commit_active=false
        printf 'Restored previous runtime. Save session data and restart your servers.\n'
        return
    fi
    if [[ -z $source_dir ]]; then
        printf 'Fetching Code Mode from GitHub main…\n'
        source_dir=$stage/source
        git clone -q --depth 1 --branch main "$repo" "$source_dir"
        revision=$(git -C "$source_dir" rev-parse HEAD)
    else
        source_dir=$(realpath -- "$source_dir")
        revision=local
    fi
    [[ -f $source_dir/src/main.cpp && -f $source_dir/build.sh && -f $source_dir/scripts/install.sh ]] ||
        fail 'Expected an FTLC Code Mode checkout containing build.sh and scripts/install.sh.'
    if [[ -z $compiler ]] || $upgrade; then
        [[ ! -L $dest/ftlc && ( ! -e $dest/ftlc || ( -f $dest/ftlc && -x $dest/ftlc ) ) ]] ||
            fail "Refusing to replace unmanaged file: $dest/ftlc"
        latest=$(fetch "$releases/latest/download/latest.txt")
        [[ $latest =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || fail 'Invalid upstream FTLC version.'
        printf 'Downloading FTLC %s for Linux x86-64…\n' "$latest"
        local url=$releases/download/$latest
        expected=$(fetch "$url/checksums.txt" | awk '$2 == "ftlc-x64-linux" {print $1}')
        [[ $expected =~ ^[0-9a-f]{64}$ ]] || fail 'Missing or invalid compiler checksum.'
        compiler=$stage/ftlc
        fetch "$url/ftlc-x64-linux" -o "$compiler"
        actual=$(sha256sum < "$compiler")
        [[ ${actual%% *} == "$expected" ]] || fail 'FTLC checksum mismatch. Installation unchanged.'
        chmod 755 "$compiler"
        current=$("$compiler" --version)
        [[ $current == "ftlc $latest "* ]] || fail "Unexpected compiler version: $current"
    fi
    printf 'Building Code Mode %.12s with %s\n' "$revision" "$current"
    FTLC="$compiler" bash "$source_dir/build.sh" "$stage/ftlc-code-mode"
    smoke_test "$stage/ftlc-code-mode" "$compiler"
    install -m 755 -- "$source_dir/scripts/install.sh" "$stage/ftlc-update"
    printf '%s\n' "$revision" | tee "$stage/.ftlc-code-mode.rev" >/dev/null
    if $skill; then
        validate_skill_source "$source_dir"
    fi
    local need_backup=false
    if [[ -x $dest/ftlc-code-mode && -f $dest/.ftlc-code-mode.rev ]] &&
       { ! cmp -s -- "$dest/ftlc-code-mode" "$stage/ftlc-code-mode" ||
         ! cmp -s -- "$dest/.ftlc-code-mode.rev" "$stage/.ftlc-code-mode.rev" ||
         { [[ $compiler == "$stage/ftlc" ]] && ! cmp -s -- "$dest/ftlc" "$stage/ftlc"; }; }; then
        need_backup=true
        local -a save=(ftlc-code-mode .ftlc-code-mode.rev)
        if [[ -f $dest/ftlc && ! -L $dest/ftlc && ( $compiler == "$dest/ftlc" || $compiler == "$stage/ftlc" ) ]]; then
            save+=(ftlc)
        fi
        mkdir "$stage/save"
        for tool in "${save[@]}"; do
            cp -p -- "$dest/$tool" "$stage/save/$tool"
        done
        (cd "$stage/save" && sha256sum "${save[@]}") | tee "$stage/save/checksums" >/dev/null
        if [[ -d $previous ]]; then
            validate_backup_dir "$previous"
        fi
    fi
    local -a targets=()
    if [[ $compiler == "$stage/ftlc" ]]; then
        targets+=(ftlc)
    fi
    targets+=(ftlc-code-mode ftlc-update .ftlc-code-mode.rev)
    mkdir "$stage/orig"
    for tool in "${targets[@]}"; do
        if [[ -e $dest/$tool ]]; then
            cp -p -- "$dest/$tool" "$stage/orig/$tool"
        fi
    done
    commit_dest=$dest
    commit_previous=$previous
    commit_had_previous=false
    if [[ -d $previous ]]; then
        commit_had_previous=true
    fi
    commit_rotated_previous=false
    commit_moved=()
    commit_active=true
    for tool in "${targets[@]}"; do
        commit_moved+=("$tool")
        mv -fT -- "$stage/$tool" "$dest/$tool" || fail "Failed to install $dest/$tool."
    done
    if $need_backup; then
        if $commit_had_previous; then
            mv -T -- "$previous" "$stage/retired" || fail 'Failed to rotate previous backup.'
            commit_rotated_previous=true
        fi
        mv -T -- "$stage/save" "$previous" || fail 'Failed to save previous backup.'
        commit_rotated_previous=true
    fi
    if $skill; then
        install_skill "$source_dir"
    fi
    commit_active=false
    printf 'Installed in %s\n' "$dest"
    if [[ $(command -v ftlc-code-mode || true) != "$dest/ftlc-code-mode" ]]; then
        printf "Add to PATH: export PATH=%q:\$PATH\n" "$dest"
    fi
    printf '%s\n' "Try: ftlc-code-mode eval 'std::printf(\"%d\\n\", 6*7);'" \
        'Save session data, then restart running MCP servers or daemons.'
}

main "$@"
