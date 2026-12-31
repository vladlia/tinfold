#!/bin/sh
# Runs the Tinfold compiler against the bootstrap suite (the seed's contract)
# and the mainline suite. By default it uses the native self-built
# build/stage2/tinfold, rebuilding stages 1-2 when compiler/src, std or runtime changed;
# --hosted runs the compiler on the C11 seed instead.
# Usage: compiler-evals.sh [--hosted] [--release] [--fast] [--suite bootstrap|mainline|ml|data] [runner options...]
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
cd "$repo"

suites="bootstrap mainline"
hosted=false
release=false
fast=false
while [ $# -gt 0 ]; do
    case "$1" in
        --hosted) hosted=true; shift ;;
        --release) release=true; shift ;;
        --fast) fast=true; shift ;;
        --suite) suites=$2; shift 2 ;;
        *) break ;;
    esac
done

wait_all() {
    fail=0
    for pid in "$@"; do
        wait "$pid" || fail=1
    done
    return "$fail"
}

stage2=build/stage2/tinfold
export TINFOLD_BASE_CC="${TINFOLD_CC:-clang}"
need_seed=false
if [ "$hosted" = true ] || [ "$fast" = false ]; then
    need_seed=true
elif [ ! -x build/release2/tinfold ] && [ ! -x "$stage2" ]; then
    need_seed=true
fi

if [ "$need_seed" = true ]; then
    bootstrap/build.sh
fi
compiler=scripts/compiler-hosted.sh
if [ "$hosted" = false ]; then
    if [ ! -x "$stage2" ] || [ -n "$(find compiler/src std runtime -newer "$stage2" -print | head -1)" ]; then
        mkdir -p build/stage1 build/stage2
        if [ "$fast" = true ] && [ -x build/release2/tinfold ]; then
            echo "== rebuilding build/stage2 (fast via release2)"
            (cd compiler/src && TINFOLD_CC="$repo/scripts/clang-debug-compiler.sh" "$repo/build/release2/tinfold" build -o "$repo/$stage2" main.tin)
        elif [ "$fast" = true ] && [ -x "$stage2" ]; then
            echo "== rebuilding build/stage2 (fast via stage2)"
            (cd compiler/src && TINFOLD_CC="$repo/scripts/clang-debug-compiler.sh" "$repo/$stage2" build -o "$repo/$stage2.tmp" main.tin)
            mv -f "$stage2.tmp" "$stage2"
            if [ -f "$stage2.tmp.ll" ]; then mv -f "$stage2.tmp.ll" "$stage2.ll"; fi
        else
            echo "== rebuilding build/stage1 and build/stage2"
            (cd compiler/src && "$repo/scripts/compiler-hosted.sh" build -o "$repo/build/stage1/tinfold" main.tin)
            (cd compiler/src && TINFOLD_CC="$repo/scripts/clang-debug-compiler.sh" "$repo/build/stage1/tinfold" build -o "$repo/$stage2" main.tin)
        fi
    fi
    compiler=$stage2
fi
extra=""
if [ "$release" = true ]; then
    extra="--release --no-panic-snippets"
fi

runner_compiler=""
if [ -x "$repo/build/release2/tinfold" ]; then
    runner_compiler="$repo/build/release2/tinfold"
elif [ -x "$repo/$stage2" ]; then
    runner_compiler="$repo/$stage2"
elif [ -x "$repo/build/stage1/tinfold" ]; then
    runner_compiler="$repo/build/stage1/tinfold"
fi
if ! TINFOLD="$runner_compiler" "$repo/eval-runner/build.sh" 2>/dev/null; then
    mkdir -p build/stage0 build/stage1
    build/seed/tinfold build -o build/stage0/tinfold compiler/src/main.tin
    (cd compiler/src && "$repo/build/stage0/tinfold" build --release -o "$repo/build/stage1/tinfold" main.tin)
    TINFOLD="$repo/build/stage1/tinfold" "$repo/eval-runner/build.sh"
fi
runner=build/eval-runner/tinfold-evals

status=0
for suite in $suites; do
    echo "== evals/$suite ($compiler)"
    # shellcheck disable=SC2086
    "$runner" --compiler "$compiler" --suite "evals/$suite" $extra "$@" || status=1
done
exit $status
