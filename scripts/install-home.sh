#!/bin/sh
# Populates a TINFOLD_HOME directory (default: $TINFOLD_HOME or ~/.tinfold) from this checkout.
# Usage: scripts/install-home.sh [--link] [--home <dir>]
set -eu
repo=$(CDPATH= cd -P "$(dirname "$0")/.." && pwd)
link_mode=0
home_dir="${TINFOLD_HOME:-$HOME/.tinfold}"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --link) link_mode=1; shift ;;
        --home) home_dir="$2"; shift 2 ;;
        --home=*) home_dir="${1#--home=}"; shift ;;
        *) printf 'usage: %s [--link] [--home <dir>]\n' "$0" >&2; exit 2 ;;
    esac
done

compiler="$repo/build/release2/tinfold"
if [ ! -x "$compiler" ]; then
    compiler="$repo/build/stage2/tinfold"
fi
if [ ! -x "$compiler" ]; then
    printf 'error: build the compiler first (build/release2/tinfold or build/stage2/tinfold)\n' >&2
    exit 1
fi

mkdir -p "$home_dir"
home_dir=$(CDPATH= cd -P "$home_dir" && pwd)
case "$home_dir" in
    /|"$repo"|"$repo/std"|"$repo/std"/*|"$repo/runtime"|"$repo/runtime"/*)
        printf 'error: choose a separate TINFOLD_HOME directory\n' >&2
        exit 1 ;;
esac
if [ -e "$home_dir/compiler/src/main.tin" ]; then
    printf 'error: cannot install over a compiler checkout\n' >&2
    exit 1
fi
mkdir -p "$home_dir/bin" "$home_dir/deps"

install_tool() {
    target="$home_dir/bin/$2"
    if [ ! -x "$1" ]; then
        # Keep tools from a previous layout out of the new compiler's search path.
        if [ -f "$target" ] || [ -L "$target" ] || [ -L "$target.link" ]; then
            backup=$(mktemp -d "$home_dir/previous.XXXXXX")
            for file in "$target" "$target.link"; do
                if [ -f "$file" ] || [ -L "$file" ]; then
                    mv "$file" "$backup/"
                fi
            done
            printf 'Saved previous %s in %s (no current build)\n' "$2" "$backup" >&2
        fi
        return 0
    fi
    # Remove any previous link before writing, so switching modes cannot
    # overwrite the compiler in a checkout.
    rm -f "$target" "$target.link"
    if [ "$link_mode" -eq 1 ]; then
        # realpath and /proc/self/exe lose the invocation symlink. Set the
        # default home before entering the executable in the checkout.
        ln -s "$1" "$target.link"
        cat > "$target" <<'WRAPPER'
#!/bin/sh
# tinfold linked launcher
set -eu
script=$0
while [ -L "$script" ]; do
    dir=$(CDPATH= cd -P "$(dirname "$script")" && pwd)
    link=$(readlink "$script")
    case "$link" in
        /*) script=$link ;;
        *) script=$dir/$link ;;
    esac
done
bin=$(CDPATH= cd -P "$(dirname "$script")" && pwd)
export TINFOLD_HOME="${TINFOLD_HOME:-${bin%/bin}}"
exec "$bin/$(basename "$script").link" "$@"
WRAPPER
        chmod +x "$target"
    else
        cp "$1" "$target"
    fi
}

for tree in std runtime; do
    target="$home_dir/$tree"
    if [ -d "$target" ] && [ ! -L "$target" ]; then
        marker=drop.tin
        [ "$tree" = std ] || marker=tinfold-rt.c
        # Keep unrecognized or incomplete trees intact during repairs.
        if [ ! -f "$target/$marker" ] && ! rmdir "$target" 2>/dev/null; then
            backup=$(mktemp -d "$home_dir/previous.XXXXXX")
            mv "$target" "$backup/"
            printf 'Saved previous %s in %s\n' "$tree" "$backup" >&2
        fi
    fi
    rm -rf "$target"
    if [ "$link_mode" -eq 1 ]; then
        ln -s "$repo/$tree" "$target"
    else
        cp -R "$repo/$tree" "$target"
    fi
done
install_tool "$compiler" tinfold
install_tool "$repo/build/tinfold-lib" tinfold-lib
install_tool "$repo/build/lsp/tinfold-lsp" tinfold-lsp

"$home_dir/bin/tinfold" lib --home="$home_dir" link ml "$repo/libs/ml"
"$home_dir/bin/tinfold" lib --home="$home_dir" link data "$repo/libs/data"
printf 'Installed TINFOLD_HOME at %s\n' "$home_dir"
if [ "$link_mode" -eq 1 ]; then
    printf 'To redirect GitHub-pinned deps to this local checkout:\n'
    printf '  Per-project (.env.local-style): tinfold lib override ml "%s/libs/ml"\n' "$repo"
    printf '  Machine-wide (all projects):    tinfold lib --global override ml "%s/libs/ml"\n' "$repo"
    printf '  One-shot shell override:        export TINFOLD_LIBS="ml=%s/libs/ml,data=%s/libs/data"\n' "$repo" "$repo"
fi
