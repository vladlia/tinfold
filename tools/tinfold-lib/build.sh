#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

MODE="--release"
if [[ "${1:-}" == "--debug" ]]; then
    MODE=""
fi

if [[ -z "${TINFOLD:-}" ]]; then
    if [[ -n "${TINFOLD_HOME:-}" && -x "$TINFOLD_HOME/bin/tinfold" ]]; then
        TINFOLD="$TINFOLD_HOME/bin/tinfold"
    elif [[ -x "$REPO_ROOT/build/release2/tinfold" ]]; then
        TINFOLD="$REPO_ROOT/build/release2/tinfold"
    elif [[ -x "$REPO_ROOT/build/stage2/tinfold" ]]; then
        TINFOLD="$REPO_ROOT/build/stage2/tinfold"
    elif [[ -x "$HOME/.tinfold/bin/tinfold" ]]; then
        TINFOLD="$HOME/.tinfold/bin/tinfold"
    else
        TINFOLD="tinfold"
    fi
fi

OUT_BIN="$REPO_ROOT/build/tinfold-lib"
mkdir -p "$REPO_ROOT/build"

echo "Building tinfold-lib with $TINFOLD..."
if [[ -n "$MODE" ]]; then
    "$TINFOLD" build "$MODE" --import-root "$REPO_ROOT/compiler/src" --import-root "$REPO_ROOT/tools" \
        -o "$OUT_BIN" "$REPO_ROOT/tools/tinfold-lib/main.tin"
else
    "$TINFOLD" build --import-root "$REPO_ROOT/compiler/src" --import-root "$REPO_ROOT/tools" \
        -o "$OUT_BIN" "$REPO_ROOT/tools/tinfold-lib/main.tin"
fi
echo "Built $OUT_BIN"
