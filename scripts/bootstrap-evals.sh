#!/bin/sh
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

bootstrap/build.sh
bootstrap/build.sh --test
if [ ! -x build/release2/tinfold ] && [ ! -x build/stage2/tinfold ] && [ ! -x build/stage1/tinfold ]; then
    if ! "$repo/eval-runner/build.sh" 2>/dev/null; then
        mkdir -p build/stage0 build/stage1
        build/seed/tinfold build -o build/stage0/tinfold compiler/src/main.tin
        (cd compiler/src && "$repo/build/stage0/tinfold" build --release -o "$repo/build/stage1/tinfold" main.tin)
    fi
fi
"$repo/eval-runner/build.sh"
# The seed's own programs can't be grouped: it only builds an executable from C.
status=0
for seed in build/seed/tinfold scripts/seed-native.sh; do
    build/eval-runner/tinfold-evals --isolate \
        --compiler "$seed" --suite evals/bootstrap "$@" || status=1
done
exit "$status"
