#!/bin/sh
set -eu

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname "$0")" && pwd)"
ROOT_DIR="$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)"

CC="${CC:-cc}"
EXTRA_CFLAGS="${CFLAGS:-}"
OUT=""
INSTALL_SRC=""
ASAN=0
RUN_TEST=0
CLEAN=0
JOBS="${TINFOLD_JOBS:-}"

while [ $# -gt 0 ]; do
    case "$1" in
        -o)
            [ $# -ge 2 ] || { echo "usage: $0 [-o <output>] [--cc <cc>] [--jobs <n>] [--asan] [--test] [--clean] [--install <src>]" >&2; exit 2; }
            shift
            OUT="$1"
            ;;
        --install)
            [ $# -ge 2 ] || { echo "usage: $0 [-o <output>] [--cc <cc>] [--jobs <n>] [--asan] [--test] [--clean] [--install <src>]" >&2; exit 2; }
            shift
            INSTALL_SRC="$1"
            ;;
        --cc)
            [ $# -ge 2 ] || { echo "usage: $0 [-o <output>] [--cc <cc>] [--jobs <n>] [--asan] [--test] [--clean] [--install <src>]" >&2; exit 2; }
            shift
            CC="$1"
            ;;
        --cc=*)
            CC="${1#--cc=}"
            ;;
        --jobs)
            [ $# -ge 2 ] || { echo "usage: $0 [-o <output>] [--cc <cc>] [--jobs <n>] [--asan] [--test] [--clean] [--install <src>]" >&2; exit 2; }
            shift
            JOBS="$1"
            ;;
        --jobs=*)
            JOBS="${1#--jobs=}"
            ;;
        --asan)
            ASAN=1
            ;;
        --test)
            RUN_TEST=1
            ;;
        --clean)
            CLEAN=1
            ;;
        *)
            echo "usage: $0 [-o <output>] [--cc <cc>] [--jobs <n>] [--asan] [--test] [--clean] [--install <src>]" >&2
            exit 2
            ;;
    esac
    shift
done

if [ -z "$CC" ]; then
    echo "build.sh: --cc cannot be empty" >&2
    exit 2
fi

if [ -z "$JOBS" ]; then
    JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
fi
case "$JOBS" in
    ''|*[!0-9]*|0*) echo "build.sh: jobs must be a positive integer, not '$JOBS'" >&2; exit 2 ;;
esac
if [ "${#JOBS}" -gt 10 ] || [ "$JOBS" -gt 4294967295 ]; then
    echo "build.sh: jobs value too large: '$JOBS'" >&2
    exit 2
fi

if [ -z "$OUT" ]; then
    if [ "$ASAN" -eq 1 ]; then
        OUT="$ROOT_DIR/build/seed-asan/tinfold"
    else
        OUT="$ROOT_DIR/build/seed/tinfold"
    fi
fi

# Dedicated output-specific object directory and lock owned exclusively by this builder.
OBJ_DIR="${OUT}.obj.d"
LOCK_DIR="${OUT}.lock.d"
mkdir -p -- "$(dirname "$OUT")"

HOLDING_LOCK=0
ACTIVE_PIDS=""
ACTIVE_COUNT=0
FAIL=0

release_lock() {
    if [ "$HOLDING_LOCK" -eq 1 ]; then
        HOLDING_LOCK=0
        rm -rf -- "$LOCK_DIR"
    fi
}
cleanup_on_signal() {
    if [ -n "$ACTIVE_PIDS" ]; then
        # shellcheck disable=SC2086
        kill $ACTIVE_PIDS 2>/dev/null || true
        # shellcheck disable=SC2086
        wait $ACTIVE_PIDS 2>/dev/null || true
        ACTIVE_PIDS=""
    fi
    release_lock
    exit 130
}
acquire_lock() {
    empty_polls=0
    while ! mkdir "$LOCK_DIR" 2>/dev/null; do
        if [ ! -d "$LOCK_DIR" ]; then
            echo "build.sh: cannot create lock directory '$LOCK_DIR'" >&2
            exit 1
        fi
        holder_pid="$(cat "$LOCK_DIR/pid" 2>/dev/null || true)"
        case "$holder_pid" in
            ''|*[!0-9]*)
                empty_polls=$((empty_polls + 1))
                if [ "$empty_polls" -ge 40 ]; then
                    rm -rf -- "$LOCK_DIR"
                    empty_polls=0
                    continue
                fi
                ;;
            *)
                empty_polls=0
                if ! kill -0 "$holder_pid" 2>/dev/null; then
                    rm -rf -- "$LOCK_DIR"
                    continue
                fi
                ;;
        esac
        sleep 0.05
    done
    HOLDING_LOCK=1
    printf '%s\n' "$$" > "$LOCK_DIR/pid"
}
trap release_lock EXIT
trap cleanup_on_signal INT TERM
acquire_lock

if [ -n "$INSTALL_SRC" ]; then
    rm -rf -- "$OBJ_DIR" "${OUT}.skey"
    tmp_out="${OUT}.tmp.$$"
    cp -f -- "$INSTALL_SRC" "$tmp_out"
    case "$tmp_out" in
        /*) chmod +x "$tmp_out" ;;
        *)  chmod +x "./$tmp_out" ;;
    esac
    mv -f -- "$tmp_out" "$OUT"
    exit 0
fi

if [ "$CLEAN" -eq 1 ]; then
    rm -rf -- "$OBJ_DIR"
fi
mkdir -p -- "$OBJ_DIR"

# Invalidate cached objects whenever compiler, target, sanitizer mode, or flags change.
CC_VER="$("$CC" --version 2>/dev/null | head -n 1 || true)"
CC_MACH="$("$CC" -dumpmachine 2>/dev/null || uname -sm)"
CFG_FILE="$OBJ_DIR/build.cfg"
CFG_VAL="$(printf 'CC=%s\nVER=%s\nMACH=%s\nASAN=%s\nCFLAGS=%s\n' "$CC" "$CC_VER" "$CC_MACH" "$ASAN" "$EXTRA_CFLAGS")"
if [ ! -f "$CFG_FILE" ] || [ "$(cat "$CFG_FILE")" != "$CFG_VAL" ]; then
    rm -rf -- "$OBJ_DIR"
    mkdir -p -- "$OBJ_DIR"
    printf '%s\n' "$CFG_VAL" > "$CFG_FILE"
fi

GEN_HDR="$OBJ_DIR/prelude_embed.h"
PRELUDE_SRC="$SCRIPT_DIR/src/native/prelude.c"

# Regenerate prelude_embed.h if missing or older than prelude.c (pure POSIX sh/od/awk)
if [ ! -f "$GEN_HDR" ] || [ "$PRELUDE_SRC" -nt "$GEN_HDR" ]; then
    PRELUDE_LEN=$(wc -c < "$PRELUDE_SRC" | tr -d ' ')
    GEN_TMP="$GEN_HDR.tmp.$$"
    {
        printf 'static const size_t SEED_PRELUDE_LEN = %s;\n' "$PRELUDE_LEN"
        printf 'static const unsigned char SEED_PRELUDE[] = {\n'
        od -An -tx1 -v "$PRELUDE_SRC" | awk '{ for (i = 1; i <= NF; i++) printf "0x%s,", $i; print "" }'
        printf '0};\n'
    } > "$GEN_TMP"
    mv -f -- "$GEN_TMP" "$GEN_HDR"
fi

if [ "$ASAN" -eq 1 ]; then
    BASE_FLAGS="-std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -DSEED_ASAN_POISON"
    LINK_FLAGS="-fsanitize=address,undefined"
else
    BASE_FLAGS="-std=c11 -Wall -Wextra -Werror -O2"
    LINK_FLAGS=""
fi

SOURCES="
src/arena.c
src/intern.c
src/tables.c
src/os.c
src/layout.c
src/syntax/lexer.c
src/syntax/parser.c
src/syntax/stmt.c
src/syntax/expr.c
src/check/module.c
src/check/lower.c
src/check/bit_fields.c
src/check/cleanup.c
src/check/destroy.c
src/check/stmt.c
src/check/loops.c
src/check/match.c
src/check/traits.c
src/check/comptime.c
src/check/closure.c
src/check/expr.c
src/check/call.c
src/eval/eval.c
src/eval/sys.c
src/native/emit.c
src/native/build.c
"

HEADER_RELS="
src/seed.h
src/tables.h
src/layout.h
src/mir.h
src/syntax/ast.h
src/check/check.h
src/eval/eval_priv.h
"

needs_rebuild() {
    src_file="$1"
    obj_file="$2"
    [ ! -f "$obj_file" ] && return 0
    [ "$src_file" -nt "$obj_file" ] && return 0
    [ "$GEN_HDR" -nt "$obj_file" ] && return 0
    [ "$CFG_FILE" -nt "$obj_file" ] && return 0
    for hrel in $HEADER_RELS; do
        [ "$SCRIPT_DIR/$hrel" -nt "$obj_file" ] && return 0
    done
    return 1
}

reap_one() {
    set -- $ACTIVE_PIDS
    first_pid=$1
    shift
    ACTIVE_PIDS="$*"
    ACTIVE_COUNT=$((ACTIVE_COUNT - 1))
    if ! wait "$first_pid"; then
        FAIL=1
    fi
}

compile_one() {
    src_file="$1"
    obj_file="$2"
    while [ "$ACTIVE_COUNT" -ge "$JOBS" ]; do
        reap_one
    done
    # shellcheck disable=SC2086
    "$CC" $BASE_FLAGS $EXTRA_CFLAGS -I"$SCRIPT_DIR/src" -I"$OBJ_DIR" -c "$src_file" -o "$obj_file" &
    ACTIVE_PIDS="$ACTIVE_PIDS $!"
    ACTIVE_COUNT=$((ACTIVE_COUNT + 1))
}

for rel in $SOURCES; do
    src_file="$SCRIPT_DIR/$rel"
    base="$(printf '%s' "$rel" | tr '/.' '__')"
    obj_file="$OBJ_DIR/$base.o"
    if needs_rebuild "$src_file" "$obj_file"; then
        compile_one "$src_file" "$obj_file"
    fi
done

MAIN_SRC="$SCRIPT_DIR/src/main.c"
MAIN_OBJ="$OBJ_DIR/src_main_c.o"
if [ "$RUN_TEST" -eq 0 ]; then
    if needs_rebuild "$MAIN_SRC" "$MAIN_OBJ"; then
        compile_one "$MAIN_SRC" "$MAIN_OBJ"
    fi
fi

while [ "$ACTIVE_COUNT" -gt 0 ]; do
    reap_one
done
if [ "$FAIL" -ne 0 ]; then
    exit 1
fi

# Build positional parameter list of object files (preserving spaces in OBJ_DIR).
set --
for rel in $SOURCES; do
    base="$(printf '%s' "$rel" | tr '/.' '__')"
    set -- "$@" "$OBJ_DIR/$base.o"
done

if [ "$RUN_TEST" -eq 1 ]; then
    TEST_BIN="${OUT}.test"
    # shellcheck disable=SC2086
    "$CC" $BASE_FLAGS $EXTRA_CFLAGS -UNDEBUG -I"$SCRIPT_DIR/src" -I"$OBJ_DIR" -DSEED_TEST_MAIN \
        "$SCRIPT_DIR/tests/test_seed.c" "$@" $LINK_FLAGS -o "$TEST_BIN"
    release_lock
    trap - EXIT INT TERM
    case "$TEST_BIN" in
        */*) ;;
        *) TEST_BIN="./$TEST_BIN" ;;
    esac
    exec "$TEST_BIN" "$ROOT_DIR/lib/std"
fi

# Relink if executable is missing or any linked object is newer than it.
NEED_LINK=0
if [ ! -f "$OUT" ] || [ "$MAIN_OBJ" -nt "$OUT" ]; then
    NEED_LINK=1
else
    for obj in "$@"; do
        if [ "$obj" -nt "$OUT" ]; then
            NEED_LINK=1
            break
        fi
    done
fi

if [ "$NEED_LINK" -eq 1 ]; then
    # shellcheck disable=SC2086
    "$CC" $BASE_FLAGS $EXTRA_CFLAGS "$@" "$MAIN_OBJ" $LINK_FLAGS -o "$OUT"
fi
