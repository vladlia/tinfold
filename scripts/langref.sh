#!/usr/bin/env bash
# Builds and verifies the Tinfold Language Reference (`docs/langref/` -> `build/langref/`).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

COMPILER="${TINFOLD:-}"
CHECK_ONLY=0
NO_EXEC=0
BUNDLE_SOURCES=0
ISOLATE=0
REPO_URL=""

while [[ $# -gt 0 ]]; do
    case "$1" in
        --compiler) COMPILER="$2"; shift 2 ;;
        --check) CHECK_ONLY=1; shift ;;
        --no-exec) NO_EXEC=1; shift ;;
        --bundle-sources) BUNDLE_SOURCES=1; shift ;;
        --isolate) ISOLATE=1; shift ;;
        --repo-url) REPO_URL="$2"; shift 2 ;;
        -h|--help)
            echo "Usage: scripts/langref.sh [--compiler <bin>] [--check] [--no-exec] [--bundle-sources] [--isolate] [--repo-url <url>]"
            exit 0
            ;;
        *)
            echo "langref.sh: unknown option $1" >&2
            exit 2
            ;;
    esac
done

if [[ -z "$COMPILER" ]]; then
    if [[ -x "$REPO_ROOT/build/release2/tinfold" ]]; then
        COMPILER="$REPO_ROOT/build/release2/tinfold"
    elif [[ -x "$REPO_ROOT/build/stage2/tinfold" ]]; then
        COMPILER="$REPO_ROOT/build/stage2/tinfold"
    elif [[ -x "$REPO_ROOT/build/tinfold" ]]; then
        COMPILER="$REPO_ROOT/build/tinfold"
    else
        # Check main checkout if running inside a worktree
        MAIN_COMMON="$(git -C "$REPO_ROOT" rev-parse --git-common-dir 2>/dev/null || true)"
        MAIN_ROOT="$(cd "$MAIN_COMMON/.." 2>/dev/null && pwd || true)"
        if [[ -n "$MAIN_ROOT" && -x "$MAIN_ROOT/build/release2/tinfold" ]]; then
            COMPILER="$MAIN_ROOT/build/release2/tinfold"
        else
            echo "langref.sh: no tinfold compiler found; pass --compiler <bin>" >&2
            exit 2
        fi
    fi
fi

# Build Tinfold eval-runner if inputs changed
EVAL_RUNNER="$REPO_ROOT/build/eval-runner/tinfold-evals"
TINFOLD="$COMPILER" "$REPO_ROOT/eval-runner/build.sh"

# Rebuild tinfold-langref if missing or content inputs changed (including --import-root compiler/src)
GEN_BIN="$REPO_ROOT/build/langref/tinfold-langref"
GEN_STAMP="$REPO_ROOT/build/langref/inputs.key"
mkdir -p "$REPO_ROOT/build/langref"
GEN_DEPS="$(python3 "$REPO_ROOT/scripts/module-deps.py" \
    --home "$REPO_ROOT" \
    --root "$REPO_ROOT/compiler/src" \
    --extra "$COMPILER" \
    --extra "$REPO_ROOT/tools/langref/build.sh" \
    "$REPO_ROOT/tools/langref/src")"
[[ -n "$GEN_DEPS" ]]
GEN_KEY="$(printf '%s\n' "$GEN_DEPS" | python3 "$REPO_ROOT/scripts/input-key.py" --base "$REPO_ROOT" --stdin)"
NEED_BUILD=0
if [[ "${TINFOLD_GATE_FRESH:-0}" == "1" || ! -x "$GEN_BIN" || ! -f "$GEN_STAMP" || "$(cat "$GEN_STAMP")" != "$GEN_KEY" ]]; then
    NEED_BUILD=1
fi
if [[ "$NEED_BUILD" -eq 1 ]]; then
    SHARED="${TINFOLD_SHARED_CACHE:-}"
    if [[ "${TINFOLD_GATE_FRESH:-0}" != "1" && -n "$SHARED" && "$SHARED" != "none" ]] && \
       python3 "$REPO_ROOT/scripts/shared-cache.py" fetch tool "$SHARED" "langref-$GEN_KEY" "$GEN_BIN"; then
        printf '%s\n' "$GEN_KEY" > "$GEN_STAMP"
    else
        TINFOLD="$COMPILER" "$REPO_ROOT/tools/langref/build.sh"
        printf '%s\n' "$GEN_KEY" > "$GEN_STAMP"
        if [[ "${TINFOLD_GATE_FRESH:-0}" != "1" && "${TINFOLD_SHARED_CACHE_PUBLISH:-1}" == "1" && -n "$SHARED" && "$SHARED" != "none" ]]; then
            python3 "$REPO_ROOT/scripts/shared-cache.py" publish tool "$SHARED" "langref-$GEN_KEY" "$GEN_BIN" || true
        fi
    fi
fi

if [[ -n "$REPO_URL" ]]; then
    if [[ -n "$(git -C "$REPO_ROOT" status --porcelain -- std/ runtime/ libs/ compiler/ docs/ 2>/dev/null || true)" ]]; then
        echo "langref.sh: --repo-url requires a clean working tree so published blob URLs match source" >&2
        exit 2
    fi
fi

TARGET_SUB="verified"
if [[ "$NO_EXEC" -eq 1 ]]; then
    TARGET_SUB="preview"
fi

OUT_DIR="$REPO_ROOT/build/langref/$TARGET_SUB"
STAGE_DIR="$REPO_ROOT/build/langref/.stage-${TARGET_SUB}-$$"
TMP_DIR="$REPO_ROOT/build/langref/tmp-$$"
CACHE_DIR="${TINFOLD_LANGREF_CACHE:-$REPO_ROOT/build/langref/cache}"

cleanup() {
    rm -rf "$TMP_DIR" "$STAGE_DIR"
}
trap cleanup EXIT

mkdir -p "$TMP_DIR" "$STAGE_DIR" "$CACHE_DIR"

REV="$(git -C "$REPO_ROOT" rev-parse HEAD 2>/dev/null || true)"

ARGS=(
    --repo "$REPO_ROOT"
    --docs "$REPO_ROOT/docs/langref"
    --out "$STAGE_DIR"
    --cache "$CACHE_DIR"
    --tmp "$TMP_DIR"
    --compiler "$COMPILER"
    --eval-runner "$EVAL_RUNNER"
)
if [[ -n "$REV" ]]; then
    ARGS+=(--revision "$REV")
fi
if [[ -n "$REPO_URL" ]]; then
    ARGS+=(--repo-url "$REPO_URL")
fi
if [[ "$CHECK_ONLY" -eq 1 ]]; then
    ARGS+=(--check)
fi
if [[ "$NO_EXEC" -eq 1 ]]; then
    ARGS+=(--no-exec)
fi
if [[ "$BUNDLE_SOURCES" -eq 1 ]]; then
    ARGS+=(--bundle-sources)
fi
if [[ "$ISOLATE" -eq 1 ]]; then
    ARGS+=(--isolate)
fi

"$GEN_BIN" "${ARGS[@]}"

if [[ "$CHECK_ONLY" -eq 0 ]]; then
    BACKUP_DIR="$REPO_ROOT/build/langref/.prev-${TARGET_SUB}-$$"
    if [[ -d "$OUT_DIR" ]]; then
        mv "$OUT_DIR" "$BACKUP_DIR"
    fi
    if mv "$STAGE_DIR" "$OUT_DIR"; then
        rm -rf "$BACKUP_DIR"
    else
        if [[ -d "$BACKUP_DIR" ]]; then
            mv "$BACKUP_DIR" "$OUT_DIR" || true
        fi
        exit 1
    fi
    echo "Generated $OUT_DIR/index.html"
else
    echo "Tinfold Language Reference verification passed."
fi
