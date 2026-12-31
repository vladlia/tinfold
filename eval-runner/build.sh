#!/bin/sh
# Builds the Tinfold eval runner (`build/eval-runner/tinfold-evals`) using a
# native Tinfold compiler, skipping the rebuild when all inputs are unchanged.
set -eu

script=$0
while [ -L "$script" ]; do
    script_dir=$(CDPATH= cd -P "$(dirname "$script")" && pwd)
    link=$(readlink "$script")
    case "$link" in
        /*) script=$link ;;
        *) script=$script_dir/$link ;;
    esac
done
repo=$(CDPATH= cd -P "$(dirname "$script")/.." && pwd)

compiler="${TINFOLD:-}"
if [ -z "$compiler" ]; then
    if [ -x "$repo/build/release2/tinfold" ]; then
        compiler="$repo/build/release2/tinfold"
    elif [ -x "$repo/build/stage2/tinfold" ]; then
        compiler="$repo/build/stage2/tinfold"
    elif [ -x "$repo/build/stage1/tinfold" ]; then
        compiler="$repo/build/stage1/tinfold"
    else
        # Fallback to main checkout when running inside a fresh worktree.
        common=$(git -C "$repo" rev-parse --git-common-dir 2>/dev/null || true)
        if [ -n "$common" ]; then
            case "$common" in
                /*) common_abs="$common" ;;
                *) common_abs="$repo/$common" ;;
            esac
            main_root=$(CDPATH= cd -P "$common_abs/.." 2>/dev/null && pwd || true)
            if [ -n "$main_root" ] && [ -x "$main_root/build/release2/tinfold" ]; then
                compiler="$main_root/build/release2/tinfold"
            elif [ -n "$main_root" ] && [ -x "$main_root/build/stage2/tinfold" ]; then
                compiler="$main_root/build/stage2/tinfold"
            fi
        fi
    fi
fi

if [ -z "$compiler" ] || [ ! -x "$compiler" ]; then
    echo "eval-runner/build.sh: no native tinfold compiler found; set TINFOLD=<path>" >&2
    exit 2
fi

out_dir="$repo/build/eval-runner"
out_bin="$out_dir/tinfold-evals"
stamp="$out_dir/inputs.key"
mkdir -p "$out_dir"

deps=$(python3 "$repo/scripts/module-deps.py" --home "$repo" --root "$repo/compiler/src" --root "$repo/tools" --extra "$compiler" --extra "$repo/eval-runner/build.sh" "$repo/eval-runner/src")
[ -n "$deps" ]
key=$(printf '%s\n' "$deps" | python3 "$repo/scripts/input-key.py" --base "$repo" --stdin)
if [ "${TINFOLD_GATE_FRESH:-0}" != 1 ] && [ -x "$out_bin" ] && [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$key" ]; then
    exit 0
fi

shared="${TINFOLD_SHARED_CACHE:-}"
if [ "${TINFOLD_GATE_FRESH:-0}" != 1 ] && [ -n "$shared" ] && [ "$shared" != none ]; then
    if python3 "$repo/scripts/shared-cache.py" fetch tool "$shared" "eval-runner-$key" "$out_bin"; then
        printf '%s\n' "$key" > "$stamp"
        exit 0
    fi
fi

tmp_bin="$out_bin.$$"
"$compiler" build --release --import-root "$repo/compiler/src" --import-root "$repo/tools" --source-root "$repo/eval-runner/src" \
    -o "$tmp_bin" "$repo/eval-runner/src/main.tin"
mv -f "$tmp_bin" "$out_bin"
if [ -d "$tmp_bin.dSYM" ]; then
    rm -rf "$out_bin.dSYM"
    mv -f "$tmp_bin.dSYM" "$out_bin.dSYM"
fi
if [ -f "$tmp_bin.ll" ]; then
    mv -f "$tmp_bin.ll" "$out_bin.ll"
fi
printf '%s\n' "$key" > "$stamp"
if [ "${TINFOLD_GATE_FRESH:-0}" != 1 ] && [ "${TINFOLD_SHARED_CACHE_PUBLISH:-1}" = 1 ] && [ -n "$shared" ] && [ "$shared" != none ]; then
    python3 "$repo/scripts/shared-cache.py" publish tool "$shared" "eval-runner-$key" "$out_bin" || true
fi
