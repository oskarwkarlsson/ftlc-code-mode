#!/usr/bin/env bash
# The final call is deliberately last so an interrupted curl cannot start a partial install.
set -euo pipefail

usage() {
    cat <<'HELP'
FTLC Code Mode · Linux x86-64

  ftlc-update                Build and install Code Mode from GitHub main
  ftlc-update --check        Show local and upstream versions without installing
  ftlc-update --compiler     Also download the latest FTLC compiler and rebuild
  ftlc-update --source DIR   Build from a trusted checkout instead of GitHub
  ftlc-update --help         Print this guide

Install defaults to ~/.local/bin. Set INSTALL_DIR to choose a different directory.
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

main() {
    local repo=https://github.com/oskarwkarlsson/ftlc-code-mode.git
    local releases=https://github.com/rysana-os/ftlc/releases
    local dest="$HOME/.local/bin" source_dir='' check=false upgrade=false
    local compiler='' current=missing latest revision installed=unknown tool expected actual
    if [[ $0 == */ftlc-update || $0 == ftlc-update ]]; then
        dest=$(dirname "$(realpath "$0")")
    fi
    dest=${INSTALL_DIR:-$dest}
    while (($#)); do
        case "$1" in
            -h|--help) usage; return ;;
            --check) check=true ;;
            --compiler) upgrade=true ;;
            --source) [[ -n ${2:-} ]] || fail 'Pass a checkout directory after --source.'
                      source_dir=$2; shift ;;
            *) fail "Unknown option: $1. Try --help." ;;
        esac
        shift
    done
    [[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || fail 'Requires x86-64 Linux or WSL.'
    for tool in curl git sha256sum mktemp realpath awk; do
        command -v "$tool" >/dev/null || fail "Install $tool first."
    done
    dest=$(realpath -m -- "$dest")
    if [[ -n ${FTLC_BIN:-} ]]; then
        compiler=$(command -v -- "$FTLC_BIN") || fail 'FTLC_BIN is not executable.'
    elif [[ -x $dest/ftlc ]]; then
        compiler=$dest/ftlc
    elif [[ -x $HOME/.local/bin/ftlc ]]; then
        compiler=$HOME/.local/bin/ftlc
    else
        compiler=$(command -v ftlc || true)
    fi
    if [[ -n $compiler ]]; then
        compiler=$(realpath -- "$compiler")
        current=$("$compiler" --version) || fail "Cannot run $compiler."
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
    trap 'rm -r -- "$stage"' EXIT
    if [[ -z $source_dir ]]; then
        printf 'Fetching Code Mode from GitHub main…\n'
        source_dir=$stage/source
        git clone -q --depth 1 --branch main "$repo" "$source_dir"
        revision=$(git -C "$source_dir" rev-parse HEAD)
    else
        source_dir=$(realpath -- "$source_dir")
        revision=local
    fi
    [[ -f $source_dir/src/main.cpp && -f $source_dir/scripts/install.sh ]] ||
        fail 'Expected an FTLC Code Mode checkout containing scripts/install.sh.'
    if [[ -z $compiler ]] || $upgrade; then
        [[ ! -L $dest/ftlc && ( ! -e $dest/ftlc || -x $dest/ftlc ) ]] ||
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
    "$compiler" -O3 -Wall -I "$source_dir/src" -o "$stage/ftlc-code-mode" "$source_dir/src/main.cpp"
    "$stage/ftlc-code-mode" --help >/dev/null
    install -m 755 "$source_dir/scripts/install.sh" "$stage/ftlc-update"
    printf '%s\n' "$revision" | tee "$stage/.ftlc-code-mode.rev" >/dev/null
    if [[ $compiler == "$stage/ftlc" ]]; then
        mv -fT -- "$compiler" "$dest/ftlc"
    fi
    for tool in ftlc-code-mode ftlc-update .ftlc-code-mode.rev; do
        mv -fT -- "$stage/$tool" "$dest/$tool"
    done
    printf 'Installed in %s\n' "$dest"
    if [[ $(command -v ftlc-code-mode || true) != "$dest/ftlc-code-mode" ]]; then
        printf "Add to PATH: export PATH=%q:\$PATH\n" "$dest"
    fi
    printf '%s\n' "Try: ftlc-code-mode eval 'std::printf(\"%d\\n\", 6*7);'" \
        'Save session data, then restart running MCP servers or daemons.'
}

main "$@"
