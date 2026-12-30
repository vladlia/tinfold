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

mkdir -p "$home_dir/bin" "$home_dir/deps"

if [ "$link_mode" -eq 1 ]; then
    ln -sfn "$compiler" "$home_dir/bin/tinfold"
    if [ -x "$repo/build/tinfold-lib" ]; then
        ln -sfn "$repo/build/tinfold-lib" "$home_dir/bin/tinfold-lib"
    fi
    if [ -x "$repo/build/lsp/tinfold-lsp" ]; then
        ln -sfn "$repo/build/lsp/tinfold-lsp" "$home_dir/bin/tinfold-lsp"
    fi
    ln -sfn "$repo/lib" "$home_dir/lib"
else
    cp "$compiler" "$home_dir/bin/tinfold"
    if [ -x "$repo/build/tinfold-lib" ]; then
        cp "$repo/build/tinfold-lib" "$home_dir/bin/tinfold-lib"
    fi
    if [ -x "$repo/build/lsp/tinfold-lsp" ]; then
        cp "$repo/build/lsp/tinfold-lsp" "$home_dir/bin/tinfold-lsp"
    fi
    rm -rf "$home_dir/lib"
    cp -R "$repo/lib" "$home_dir/lib"
fi

"$home_dir/bin/tinfold" lib --home="$home_dir" link ml "$repo/libs/ml"
"$home_dir/bin/tinfold" lib --home="$home_dir" link data "$repo/libs/data"
printf 'Installed TINFOLD_HOME at %s\n' "$home_dir"
if [ "$link_mode" -eq 1 ]; then
    printf 'To redirect GitHub-pinned deps to this local checkout:\n'
    printf '  Per-project (.env.local-style): tinfold lib override ml "%s/libs/ml"\n' "$repo"
    printf '  Machine-wide (all projects):    tinfold lib --global override ml "%s/libs/ml"\n' "$repo"
    printf '  One-shot shell override:        export TINFOLD_LIBS="ml=%s/libs/ml,data=%s/libs/data"\n' "$repo" "$repo"
fi
