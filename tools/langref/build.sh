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
    elif [[ -x "$REPO_ROOT/build/tinfold" ]]; then
        TINFOLD="$REPO_ROOT/build/tinfold"
    elif [[ -x "$HOME/.tinfold/bin/tinfold" ]]; then
        TINFOLD="$HOME/.tinfold/bin/tinfold"
    else
        TINFOLD="tinfold"
    fi
fi

OUT_DIR="$REPO_ROOT/build/langref"
OUT_BIN="$OUT_DIR/tinfold-langref"
mkdir -p "$OUT_DIR"

echo "Building tinfold-langref with $TINFOLD..."
if [[ -n "$MODE" ]]; then
    "$TINFOLD" build "$MODE" --import-root "$REPO_ROOT/compiler/src" \
        -o "$OUT_BIN" "$REPO_ROOT/tools/langref/src/main.tin"
else
    "$TINFOLD" build --import-root "$REPO_ROOT/compiler/src" \
        -o "$OUT_BIN" "$REPO_ROOT/tools/langref/src/main.tin"
fi
echo "Built $OUT_BIN"
