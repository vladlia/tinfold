#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

MODE="--release"
MODE_TAG="release"
if [[ "${1:-}" == "--debug" ]]; then
    MODE=""
    MODE_TAG="debug"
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

OUT_DIR="$REPO_ROOT/build/lsp"
OUT_BIN="$OUT_DIR/tinfold-lsp"
STAMP="$OUT_DIR/inputs.key"
mkdir -p "$OUT_DIR"

TINFOLD_BIN="$(python3 -c 'import os, shutil, sys; p = shutil.which(sys.argv[1]) or sys.argv[1]; print(os.path.realpath(p))' "$TINFOLD")"
DEPS="$(python3 "$REPO_ROOT/scripts/module-deps.py" \
    --lib "$REPO_ROOT/lib" \
    --root "$REPO_ROOT/compiler/src" \
    --root "$REPO_ROOT/tools/lsp" \
    --extra "$TINFOLD_BIN" \
    --extra "$REPO_ROOT/tools/lsp/build.sh" \
    "$REPO_ROOT/tools/lsp/main.tin")"
[[ -n "$DEPS" ]]
BASE_KEY="$(printf '%s\n' "$DEPS" | python3 "$REPO_ROOT/scripts/input-key.py" --base "$REPO_ROOT" --stdin)"
KEY="${BASE_KEY}-${MODE_TAG}"
if [[ "${TINFOLD_GATE_FRESH:-0}" != "1" && -x "$OUT_BIN" && -f "$STAMP" && "$(cat "$STAMP")" == "$KEY" ]]; then
    echo "tinfold-lsp cached (unchanged)"
    exit 0
fi

SHARED="${TINFOLD_SHARED_CACHE:-}"
if [[ "${TINFOLD_GATE_FRESH:-0}" != "1" && -n "$SHARED" && "$SHARED" != "none" ]]; then
    if python3 "$REPO_ROOT/scripts/shared-cache.py" fetch tool "$SHARED" "lsp-$KEY" "$OUT_BIN"; then
        printf '%s\n' "$KEY" > "$STAMP"
        echo "tinfold-lsp materialized from shared cache"
        exit 0
    fi
fi

echo "Building tinfold-lsp with $TINFOLD..."
TMP_BIN="$OUT_BIN.$$"
if [[ -n "$MODE" ]]; then
    "$TINFOLD" build "$MODE" --import-root "$REPO_ROOT/compiler/src" \
        -o "$TMP_BIN" "$REPO_ROOT/tools/lsp/main.tin"
else
    "$TINFOLD" build --import-root "$REPO_ROOT/compiler/src" \
        -o "$TMP_BIN" "$REPO_ROOT/tools/lsp/main.tin"
fi
mv -f "$TMP_BIN" "$OUT_BIN"
if [[ -d "$TMP_BIN.dSYM" ]]; then
    rm -rf "$OUT_BIN.dSYM"
    mv -f "$TMP_BIN.dSYM" "$OUT_BIN.dSYM"
fi
if [[ -f "$TMP_BIN.ll" ]]; then
    mv -f "$TMP_BIN.ll" "$OUT_BIN.ll"
fi
printf '%s\n' "$KEY" > "$STAMP"
if [[ "${TINFOLD_GATE_FRESH:-0}" != "1" && "${TINFOLD_SHARED_CACHE_PUBLISH:-1}" == "1" && -n "$SHARED" && "$SHARED" != "none" ]]; then
    python3 "$REPO_ROOT/scripts/shared-cache.py" publish tool "$SHARED" "lsp-$KEY" "$OUT_BIN" || true
fi
echo "Built $OUT_BIN"
