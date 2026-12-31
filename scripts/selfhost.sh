#!/bin/sh
# The self-hosting gate (docs/COMPILER.md#self-hosting-fixed-point).
#   stage0: the C11 seed compiles compiler/src through C
#   stage1: stage0 builds compiler/src in release mode
#   stage2/release2: stage1 builds compiler/src in debug and in release mode
# Pass criteria: release2 has the LLVM IR of stage1, so the compiler that the
# seed built and the one that it built itself are the same program. stage2 and
# release2 check their own source and pass both eval suites. release2 also
# checks the whole library, because a build skips what it does not use. Diagnostics
# coverage must pass. No build or eval may leave a temporary file behind.
#
# When the last gate left a compiler, that one builds stage2 and release2, and
# the checks run on them while the seed builds stage1. They count only if
# release2 has the LLVM IR of stage1, which makes them the same program, and
# stage2 has the IR that release2 emits. Otherwise the gate starts again and
# waits for the seed chain.
#   --full    authoritative gate (default; TINFOLD_GATE_MODE=full)
#   --fast    explicit fast dev loop (TINFOLD_GATE_MODE=fast; omits seed chain)
#   --only T  comma-separated mainline themes (only with --fast; TINFOLD_GATE_ONLY)
#   --stage3  also build the source with stage2 and with release2, and require
#             the same IR again (TINFOLD_GATE_STAGE3=1)
#   --all-suites  run all optional suites in evals/suites.txt (TINFOLD_EVAL_SUITES=all)
#   --serial  wait for the seed chain before any check (TINFOLD_GATE_SERIAL=1)
#   --fresh   reuse no result or artifact of an earlier gate (TINFOLD_GATE_FRESH=1)
#   --jobs N  gate-wide concurrency budget (TINFOLD_GATE_JOBS=N)
#   --shared-cache DIR|none  cross-worktree artifact cache (TINFOLD_SHARED_CACHE)
#   --gate-lock wait|none    repository-wide gate serialization (TINFOLD_GATE_LOCK)
#   --gate-slots N           concurrent gate slots sharing the host (TINFOLD_GATE_SLOTS, default 2)
# TINFOLD_EVAL_JOBS and TINFOLD_EVAL_TIMEOUT_MS set the eval runner's options.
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

host_cpus=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)

usage() {
    echo "usage: scripts/selfhost.sh [--full|--fast] [--only themes] [--stage3] [--all-suites] [--serial] [--fresh] [--jobs N] [--shared-cache DIR|none] [--gate-lock wait|none] [--gate-slots N]" >&2
    exit 2
}

parse_bool_env() {
    case "${2:-0}" in
        0|1) printf '%s' "${2:-0}" ;;
        *) echo "selfhost.sh: $1 must be 0 or 1, not '$2'" >&2; exit 2 ;;
    esac
}

gate_mode=${TINFOLD_GATE_MODE:-full}
selected=
direct_plan=
tool_plan=
gate_only=${TINFOLD_GATE_ONLY:-}
serial=$(parse_bool_env TINFOLD_GATE_SERIAL "${TINFOLD_GATE_SERIAL:-0}")
fresh=$(parse_bool_env TINFOLD_GATE_FRESH "${TINFOLD_GATE_FRESH:-0}")
stage3=$(parse_bool_env TINFOLD_GATE_STAGE3 "${TINFOLD_GATE_STAGE3:-0}")
eval_suites=${TINFOLD_EVAL_SUITES:-}
gate_jobs=${TINFOLD_GATE_JOBS:-}
gate_lock=${TINFOLD_GATE_LOCK:-wait}
gate_slots=${TINFOLD_GATE_SLOTS:-2}
shared_cache=${TINFOLD_SHARED_CACHE:-}

while [ $# -gt 0 ]; do
    case "$1" in
        --full) gate_mode=full; shift ;;
        --fast) gate_mode=fast; shift ;;
        --with-tools) [ $# -ge 2 ] || usage; tool_plan=$2; shift 2 ;;
        --direct-plan) [ $# -ge 2 ] || usage; direct_plan=$2; selected=direct; shift 2 ;;
        --selected) [ $# -ge 2 ] && [ -n "$2" ] || usage; selected=$2; shift 2 ;;
        --only)
            [ $# -ge 2 ] || usage
            gate_only=$2; shift 2 ;;
        --only=*) gate_only=${1#--only=}; shift ;;
        --serial) serial=1; shift ;;
        --fresh) fresh=1; shift ;;
        --stage3) stage3=1; shift ;;
        --all-suites) eval_suites=all; shift ;;
        --jobs)
            [ $# -ge 2 ] || usage
            gate_jobs=$2; shift 2 ;;
        --jobs=*) gate_jobs=${1#--jobs=}; shift ;;
        --shared-cache)
            [ $# -ge 2 ] || usage
            shared_cache=$2; shift 2 ;;
        --shared-cache=*) shared_cache=${1#--shared-cache=}; shift ;;
        --gate-lock)
            [ $# -ge 2 ] || usage
            gate_lock=$2; shift 2 ;;
        --gate-lock=*) gate_lock=${1#--gate-lock=}; shift ;;
        --gate-slots)
            [ $# -ge 2 ] || usage
            gate_slots=$2; shift 2 ;;
        --gate-slots=*) gate_slots=${1#--gate-slots=}; shift ;;
        *) usage ;;
    esac
done

case "$gate_mode" in
    full|fast) ;;
    *) echo "selfhost.sh: mode must be full or fast, not '$gate_mode'" >&2; exit 2 ;;
esac
case "$gate_lock" in
    wait|none) ;;
    *) echo "selfhost.sh: gate-lock must be wait or none, not '$gate_lock'" >&2; exit 2 ;;
esac
case "$gate_slots" in
    ''|*[!0-9]*|0) echo "selfhost.sh: gate-slots must be a positive integer, not '$gate_slots'" >&2; exit 2 ;;
esac
if [ -z "$gate_jobs" ]; then
    if [ "$gate_lock" = wait ] && [ "$gate_slots" -gt 1 ]; then
        gate_jobs=$((host_cpus / gate_slots))
        [ "$gate_jobs" -ge 1 ] || gate_jobs=1
    else
        gate_jobs=$host_cpus
    fi
fi
case "$gate_jobs" in
    ''|*[!0-9]*|0) echo "selfhost.sh: jobs must be a positive integer, not '$gate_jobs'" >&2; exit 2 ;;
esac
if [ "$fresh" = 1 ] && [ "$gate_mode" = fast ]; then
    echo "selfhost.sh: --fresh cannot be combined with --fast" >&2
    exit 2
fi
# ready.py supplies a plan. Preserve it across both locks and the serial retry.
if [ -n "$direct_plan" ]; then
    [ "$selected" = direct ] && [ "$gate_mode" = full ] && [ -z "$tool_plan" ] || usage
    set -- --direct-plan "$direct_plan"
elif [ -n "$selected" ]; then
    [ "$gate_mode" = full ] && [ "$fresh" = 0 ] || usage
    [ -z "$tool_plan" ] || usage
    set -- --selected "$selected"
elif [ -n "$tool_plan" ]; then
    set -- --with-tools "$tool_plan"
fi
if [ -n "$gate_only" ] && [ "$gate_mode" != fast ]; then
    echo "selfhost.sh: --only requires --fast" >&2
    exit 2
fi
if [ "$fresh" = 1 ]; then
    serial=1
fi

common_git=$(git rev-parse --git-common-dir 2>/dev/null || echo "$repo/.git")
case "$common_git" in
    /*) ;;
    *) common_git="$repo/$common_git" ;;
esac
common_root=$(CDPATH= cd -P "$common_git/.." 2>/dev/null && pwd || echo "$repo")
if [ -z "$shared_cache" ]; then
    shared_cache="$common_root/build/shared-cache"
fi

# Serialize gates within the same worktree first so two invocations in one checkout
# never clobber each other's build/stage2, build/release2, or build/evals/proven.
if [ "$gate_lock" = wait ] && [ "${TINFOLD_WORKTREE_LOCK_HELD:-0}" != 1 ]; then
    worktree_git=$(git rev-parse --git-dir 2>/dev/null || echo "$repo/.git")
    case "$worktree_git" in
        /*) ;;
        *) worktree_git="$repo/$worktree_git" ;;
    esac
    export TINFOLD_WORKTREE_LOCK_HELD=1
    export TINFOLD_GATE_MODE="$gate_mode"
    export TINFOLD_GATE_ONLY="$gate_only"
    export TINFOLD_GATE_SERIAL="$serial"
    export TINFOLD_GATE_FRESH="$fresh"
    export TINFOLD_GATE_STAGE3="$stage3"
    [ -z "$eval_suites" ] || export TINFOLD_EVAL_SUITES="$eval_suites"
    export TINFOLD_GATE_JOBS="$gate_jobs"
    export TINFOLD_SHARED_CACHE="$shared_cache"
    export TINFOLD_GATE_LOCK="$gate_lock"
    export TINFOLD_GATE_SLOTS="$gate_slots"
    exec python3 "$repo/scripts/gate-lock.py" --slots 1 "$worktree_git/tinfold-worktree-gate.lock" "worktree gate" -- "$repo/scripts/selfhost.sh" "$@"
fi

# Repository-wide advisory lock (re-exec once under lock so restarts don't deadlock).
if [ "$gate_lock" = wait ] && [ "${TINFOLD_GATE_LOCK_HELD:-0}" != 1 ]; then
    export TINFOLD_GATE_LOCK_HELD=1
    export TINFOLD_GATE_MODE="$gate_mode"
    export TINFOLD_GATE_ONLY="$gate_only"
    export TINFOLD_GATE_SERIAL="$serial"
    export TINFOLD_GATE_FRESH="$fresh"
    export TINFOLD_GATE_STAGE3="$stage3"
    [ -z "$eval_suites" ] || export TINFOLD_EVAL_SUITES="$eval_suites"
    export TINFOLD_GATE_JOBS="$gate_jobs"
    export TINFOLD_SHARED_CACHE="$shared_cache"
    export TINFOLD_GATE_LOCK="$gate_lock"
    export TINFOLD_GATE_SLOTS="$gate_slots"
    exec python3 "$repo/scripts/gate-lock.py" --slots "$gate_slots" "$common_git/tinfold-gate.lock" "repository gate" -- "$repo/scripts/selfhost.sh" "$@"
fi

export TINFOLD_GATE_MODE="$gate_mode"
export TINFOLD_GATE_ONLY="$gate_only"
export TINFOLD_GATE_STAGE3="$stage3"
[ -z "$eval_suites" ] || export TINFOLD_EVAL_SUITES="$eval_suites"
export TINFOLD_GATE_JOBS="$gate_jobs"
export TINFOLD_SHARED_CACHE="$shared_cache"
export TINFOLD_GATE_LOCK="$gate_lock"
export TINFOLD_GATE_SLOTS="$gate_slots"
export TINFOLD_JOBS="$gate_jobs"
export TINFOLD_GATE_FRESH="$fresh"

say() { printf '== %s\n' "$*"; }

gate_start=$(date +%s)
load_avg=$(uptime 2>/dev/null | sed -n 's/.*load average[s]*: *\([0-9.]*\).*/\1/p')
if [ -n "$load_avg" ]; then
    say "host: ${host_cpus} CPUs, budget ${gate_jobs} jobs, 1m load ${load_avg}"
    if awk "BEGIN { exit !($load_avg > $host_cpus * 2) }" 2>/dev/null; then
        say "warning: host load (${load_avg}) exceeds 2x CPUs (${host_cpus}); builds may be slow"
    fi
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/tinfold-gate.XXXXXX")
fresh_seed=""
fresh_cache=""
cleanup_gate() {
    rm -rf "${work:?}"
    [ -z "$fresh_seed" ] || rm -rf "$fresh_seed"
    [ -z "$fresh_cache" ] || rm -rf "$fresh_cache"
}
trap cleanup_gate EXIT
trap 'exit 130' INT TERM
mkdir "$work/tmp" "$work/step-stamps"
: > "$work/timings"
: > "$work/eval-reuse-keys"
export TINFOLD_TEMP_DIR="$work/tmp"

# Run a deterministic step unless its content-addressed stamp matches locally or in shared cache.
# Stamps are staged in $work/step-stamps and published only after full gate pass + cleanup.
# Must be called outside any `if`/`||` conditional so `set -e` aborts before writing the stamp.
step_cached() {
    sc_name=$1
    sc_key=$2
    shift 2
    if [ "$fresh" = 0 ] && python3 scripts/step-cache.py check "build/evals/steps/$sc_name.key" "$sc_key"; then
        echo "cached (unchanged)"
        return 0
    fi
    if [ "$fresh" = 0 ] && [ "$shared_cache" != none ] && \
       python3 scripts/shared-cache.py fetch step "$shared_cache" "${sc_name}__${sc_key}" "$work/step-stamps/$sc_name.key"; then
        echo "cached (shared)"
        return 0
    fi
    "$@"
    printf '%s\n' "$sc_key" > "$work/step-stamps/$sc_name.key"
}

cache_header_key() {
    python3 -c 'import hashlib, pathlib, sys
parts = [hashlib.sha256(pathlib.Path(p).read_bytes()).hexdigest() for p in sys.argv[1:]]
hdr = " ".join(parts)
print(hdr + "|" + hashlib.sha256(hdr.encode()).hexdigest())' "$@"
}

seed_file_cache() {
    sfc_name=$1
    sfc_comp=$2
    sfc_script=$3
    sfc_local="build/evals/$sfc_name.cache"
    sfc_work="$work/$sfc_name.cache"
    [ "$fresh" = 0 ] || return 0
    sfc_pair=$(cache_header_key "$sfc_comp" "$sfc_script")
    sfc_hdr=${sfc_pair%%|*}
    sfc_key=${sfc_pair#*|}
    if [ -f "$sfc_local" ] && [ "$(head -n 1 "$sfc_local" 2>/dev/null || true)" = "$sfc_hdr" ]; then
        cp -p "$sfc_local" "$sfc_work"
    elif [ "$shared_cache" != none ]; then
        python3 scripts/shared-cache.py fetch cache "$shared_cache" "$sfc_name-$sfc_key" "$sfc_work" || true
    fi
    printf '%s\n' "$sfc_name-$sfc_key" > "$work/$sfc_name.key"
}

eval_reuse_base_key() {
    erb_comp=$1
    erb_deps=$(deps_key --home . \
        --extra "$erb_comp" \
        --extra "$runner" \
        --extra tinfold.json \
        std/drop.tin std/iter.tin std/nullable.tin std/meta.tin)
    printf '%s|%s\n' "$repo" "$erb_deps" | \
        python3 -c 'import hashlib,sys; print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest())'
}

# Compute an input key from module-deps.py without masking producer failure in a pipeline.
deps_key() {
    dk_list=$(python3 scripts/module-deps.py "$@")
    [ -n "$dk_list" ]
    printf '%s\n' "$dk_list" | python3 scripts/input-key.py --base "$repo" --stdin
}

seed_dir="build/seed"
if [ "$fresh" = 1 ]; then
    # Keep fresh seed and object cache under $repo/build so current_exe() ancestor walks find $repo/std/ and $repo/runtime/.
    mkdir -p "$repo/build"
    fresh_seed=$(mktemp -d "$repo/build/fresh-seed.XXXXXX")
    fresh_cache=$(mktemp -d "$repo/build/fresh-cache.XXXXXX")
    mkdir -p "$work/fresh-langref"
    export TINFOLD_CACHE_DIR="$fresh_cache"
    export TINFOLD_LANGREF_CACHE="$work/fresh-langref"
    seed_dir="$fresh_seed"
fi

record_time() {
    printf '%s=%ss\n' "$1" "$(($(date +%s) - $2))" >> "$work/timings"
}

print_timings() {
    total=$(($(date +%s) - gate_start))
    summary=$(tr '\n' ' ' < "$work/timings" | sed 's/ $//')
    say "timing (total ${total}s): ${summary}"
}

# A build's directory goes when its process ends, so allow a moment.
no_temporary_files() {
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        [ -n "$(ls -A "$work/tmp")" ] || return 0
        sleep 0.2
    done
    echo "temporary files left behind:" >&2
    ls -A "$work/tmp" >&2
    return 1
}

# build <compiler...> -- <output> [flags]: build compiler/src with a compiler.
stage() {
    out=$1
    shift
    mkdir -p "$(dirname "$out")"
    (cd compiler/src && "$@" -o "$repo/$out" main.tin)
}

same() {
    if cmp -s "$1" "$2"; then
        say "identical: $1 $2"
    else
        say "DIFFERENT: $1 $2"
        return 1
    fi
}

same_binary() {
    if cmp -s "$1" "$2"; then
        say "identical: $1 $2"
    else
        say "warning: binaries differ (clang/ld output): $1 $2"
    fi
}

# Eval passes run sequentially with the full gate budget (clamped by TINFOLD_EVAL_JOBS).
eval_jobs=$gate_jobs
if [ -n "${TINFOLD_EVAL_JOBS:-}" ]; then
    case "$TINFOLD_EVAL_JOBS" in
        ''|*[!0-9]*|0) echo "selfhost.sh: TINFOLD_EVAL_JOBS must be a positive integer, not '$TINFOLD_EVAL_JOBS'" >&2; exit 2 ;;
    esac
    if [ "$TINFOLD_EVAL_JOBS" -lt "$eval_jobs" ]; then
        eval_jobs=$TINFOLD_EVAL_JOBS
    fi
fi

# suites <compiler> <results> [option...]: prints each suite's summary, the
# failures too; fails if any case fails. Always runs bootstrap and mainline,
# plus any optional suites in `extra_suites`. The passes are kept under the
# name <results>, or not if it is empty.
suites() {
    comp=$1
    results=$2
    shift 2
    suites_status=0
    er_base=""
    if [ "$fresh" = 0 ] && [ "$shared_cache" != none ] && [ -n "$results" ]; then
        er_base=$(eval_reuse_base_key "$comp")
    fi
    for suite in bootstrap mainline $extra_suites; do
        er_entry=""
        if [ -n "$er_base" ]; then
            er_key=$(printf '%s|%s|%s\n' "$er_base" "$suite" "$results" | \
                python3 -c 'import hashlib,sys; print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest())')
            er_entry="$suite-$results-$er_key"
            python3 scripts/shared-cache.py fetch eval-reuse "$shared_cache" "$er_entry" "build/evals/$suite-$results" || true
        fi
        suites_rc=0
        out=$(
            set -- --compiler "$comp" --suite "evals/$suite" \
                --jobs "$eval_jobs" --timeout-ms "${TINFOLD_EVAL_TIMEOUT_MS:-90000}" "$@"
            if [ "$fresh" = 0 ] && [ -n "$results" ]; then
                set -- "$@" --reuse "build/evals/$suite-$results"
            fi
            if [ "$suite" = mainline ] && [ -n "$gate_only" ]; then
                set -- "$@" --only "$gate_only"
            fi
            "$runner" "$@" 2>&1
        ) || suites_rc=$?
        if [ -n "$er_entry" ] && [ "$suites_rc" -eq 0 ]; then
            er_gen=$(ls -1t "build/evals/$suite-$results/programs" 2>/dev/null | head -n 1 || true)
            printf '%s|%s|%s\n' "$er_entry" "build/evals/$suite-$results" "${er_gen:--}" >> "$work/eval-reuse-keys"
        fi
        if [ "$suites_rc" -ne 0 ]; then
            suites_status=1
            printf '%s\n' "$out" | grep -A3 '^FAIL' || true
        fi
        printf '%s\n' "$out" | tail -1
    done
    return "$suites_status"
}

wait_all() {
    fail=0
    for pid in "$@"; do
        wait "$pid" || fail=1
    done
    return "$fail"
}

t_seed=$(date +%s)
seed="$seed_dir/tinfold"
seed_cc="${CC:-cc}"
seed_key() {
    (
        python3 scripts/input-key.py --base "$repo" bootstrap/build.sh bootstrap/src
        "$seed_cc" --version
        "$seed_cc" -dumpmachine 2>/dev/null || uname -sm
        printf 'CC=%s\nCFLAGS=%s\n' "$seed_cc" "${CFLAGS:-}"
    ) | python3 -c 'import hashlib,sys; print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest())'
}
skey=$(seed_key)
skey_file="$seed_dir/tinfold.skey"
if [ "$fresh" = 0 ] && [ "$shared_cache" != none ] && python3 scripts/shared-cache.py fetch seed "$shared_cache" "$skey" "$work/cached-seed"; then
    bootstrap/build.sh --install "$work/cached-seed" -o "$seed"
    rm -f -- "$work/cached-seed"
    say "seed materialized from shared cache"
else
    if [ "$fresh" = 1 ] || [ ! -f "$skey_file" ] || [ "$(cat "$skey_file" 2>/dev/null || true)" != "$skey" ]; then
        CC="$seed_cc" bootstrap/build.sh --clean -o "$seed"
    else
        CC="$seed_cc" bootstrap/build.sh -o "$seed"
    fi
    printf '%s\n' "$skey" > "$skey_file"
    if [ "$fresh" = 0 ] && [ "$shared_cache" != none ]; then
        case "${CFLAGS:-}" in
            *-fsanitize=*) ;;
            *) python3 scripts/shared-cache.py publish seed "$shared_cache" "$skey" "$seed" || true ;;
        esac
    fi
fi
record_time seed "$t_seed"
debug_cc=$repo/scripts/clang-debug-compiler.sh
export TINFOLD_BASE_CC="${TINFOLD_CC:-clang}"
runner=build/eval-runner/tinfold-evals

# both <compiler> <debug output> <release output>: build compiler/src twice within gate_jobs.
both() {
    half=$((gate_jobs / 2))
    if [ "$half" -lt 1 ]; then half=1; fi
    if [ "$gate_jobs" -le 1 ]; then
        stage "$2" env TINFOLD_JOBS=1 TINFOLD_CC="$debug_cc" "$repo/$1" build &&
            stage "$3" env TINFOLD_JOBS=1 "$repo/$1" build --release
    else
        stage "$2" env TINFOLD_JOBS="$half" TINFOLD_CC="$debug_cc" "$repo/$1" build &
        pid_debug=$!
        stage "$3" env TINFOLD_JOBS="$half" "$repo/$1" build --release &
        pid_release=$!
        wait_all "$pid_debug" "$pid_release"
    fi
}

seed_to_stage1() {
    say "stage0 (seed, through C)"
    mkdir -p build/stage0
    "$seed" build -o build/stage0/tinfold compiler/src/main.tin
    say "stage1"
    stage build/stage1/tinfold "$repo/build/stage0/tinfold" build --release
}

seed_chain() {
    seed_to_stage1
    say "stage2 + release2"
    both build/stage1/tinfold build/stage2/tinfold build/release2/tinfold
}

# Builds stage2 and release2 with the last gate's compiler. The first build
# only brings that compiler up to this source.
build_ahead() {
    [ -x build/release2/tinfold ] || return 1
    stage build/ahead/tinfold "$repo/build/release2/tinfold" build --release || return 1
    both build/ahead/tinfold build/stage2/tinfold build/release2/tinfold
}

proof() {
    seed_to_stage1
    : > "$work/chained"
}

# What stage1 would build in debug mode, once release2 proves to be stage1.
proof_debug() {
    stage build/proof2/tinfold env TINFOLD_CC="$debug_cc" "$repo/build/release2/tinfold" build
}

# stage1 is this source in release mode, so release2 must be the same program.
fixed_point() { same build/release2/tinfold.ll build/stage1/tinfold.ll; }

# When stage1 built neither, stage2 must also be what that program builds.
same_as_proof() {
    fixed_point &&
        same build/stage2/tinfold.ll build/proof2/tinfold.ll
}

# What the seed chain reads (conservative transitive std closure, fail-closed), and what it made.
source_key() {
    deps_key --home . --extra scripts/module-deps.py --extra "$seed" --extra scripts/clang-debug-compiler.sh compiler/src
}
result_key() {
    python3 scripts/input-key.py --base "$repo" build/stage2/tinfold build/stage2/tinfold.ll \
        build/release2/tinfold build/release2/tinfold.ll
}

# Share object cache across worktrees when enabled; sweep local cache under worktree lock
# and shared cache only when running exclusively (gate_slots == 1).
gate_owned_cache=""
cache_is_shared=0
if [ "$fresh" = 0 ] && [ "$shared_cache" != none ] && [ -z "${TINFOLD_CACHE_DIR:-}" ]; then
    export TINFOLD_CACHE_DIR="$shared_cache/objects"
    gate_owned_cache="$shared_cache/objects"
    cache_is_shared=1
elif [ -z "${TINFOLD_CACHE_DIR:-}" ]; then
    gate_owned_cache="build/cache"
fi
case "${TINFOLD_CACHE_MODE:-read-write}" in
    read-only|off) gate_owned_cache="" ;;
esac
if [ "$gate_lock" = wait ] && [ -n "$gate_owned_cache" ] && [ -d "$gate_owned_cache" ]; then
    if [ "$cache_is_shared" = 0 ] || [ "$gate_slots" = 1 ]; then
        find "$gate_owned_cache" -type f -mtime +6 -delete 2> /dev/null || true
    fi
fi
sources=$(source_key)

t_chain=$(date +%s)
proven=build/evals/proven
# Check both the import grammar and toolchain layout before trusting a warm
# compiler. A branch switch can leave incompatible binaries in build/.
warm_compiler() {
    [ -x build/release2/tinfold ] || return 1
    printf 'import _drop "std:drop"\nfun main() {}\n' > "$work/probe.tin"
    build/release2/tinfold check --home="$repo" "$work/probe.tin" > "$work/probe.log" 2>&1
}

chain=unchanged
if [ "$serial$fresh" = 00 ] && [ -e "$proven" ] && [ "$sources $(result_key 2> /dev/null)" = "$(cat "$proven")" ]; then
    say "stage2 + release2 unchanged since the seed chain last built them"
elif [ "$serial$fresh" = 00 ] && [ "$shared_cache" != none ] && python3 scripts/shared-cache.py fetch compiler "$shared_cache" "$sources" build; then
    mkdir -p build/evals
    echo "$sources $(result_key)" > "$proven"
    say "stage2 + release2 materialized from shared cache"
elif [ "$gate_mode" = fast ] && [ "$serial" = 0 ] && warm_compiler; then
    say "fast mode: seedless fixed point via previous release2 (3 builds)"
    rm -f "$proven"
    stage build/fast1/tinfold "$repo/build/release2/tinfold" build --release
    both build/fast1/tinfold build/stage2/tinfold build/release2/tinfold
    same build/release2/tinfold.ll build/fast1/tinfold.ll
    chain=fast
elif [ "$serial" = 0 ] && warm_compiler; then
    rm -f "$proven"
    proof > "$work/proof.log" 2>&1 &
    pid_proof=$!
    if build_ahead > "$work/ahead.log" 2>&1; then
        say "stage2 + release2 from the last gate's compiler"
        chain=behind
    else
        wait "$pid_proof" || true
        cat "$work/proof.log"
        [ -e "$work/chained" ]
        say "stage2 + release2, which the last gate's compiler can't build"
        both build/stage1/tinfold build/stage2/tinfold build/release2/tinfold
        chain=ahead
    fi
else
    rm -f "$proven"
    seed_chain
    chain=ahead
fi

# Runs steps within the `gate_jobs` concurrency cap.
# Each step runs directly in its own `set -eu` subshell (never inside `if`/`||`)
# so shell errexit stays active throughout called functions.
steps=""
active_steps=""
active_count=0

reap_oldest_step() {
    set -- $active_steps
    oldest=$1
    shift
    active_steps="$*"
    active_count=$((active_count - 1))
    eval "rpid=\$pid_$oldest"
    rrc=0
    wait "$rpid" || rrc=$?
    eval "rc_$oldest=$rrc"
    eval "pid_$oldest="
}

start() {
    name=$1
    shift
    while [ "$active_count" -ge "$gate_jobs" ]; do
        reap_oldest_step
    done
    t0=$(date +%s)
    eval "t0_$name=$t0"
    (
        set -eu
        export TINFOLD_JOBS=1
        "$@"
    ) > "$work/$name.log" 2>&1 &
    eval "pid_$name=$!"
    steps="$steps $name"
    active_steps="$active_steps $name"
    active_count=$((active_count + 1))
    if [ "$gate_jobs" -le 1 ]; then
        reap_oldest_step
        record_time "$name" "$t0"
    fi
}

# Prints each step's output in order; fails if any step fails.
finish() {
    finish_failed=0
    for name in $steps; do
        eval "pid=\${pid_$name:-}"
        step_rc=0
        if [ -n "$pid" ]; then
            wait "$pid" || step_rc=$?
            eval "st0=\${t0_$name:-}"
            [ -z "$st0" ] || record_time "$name" "$st0"
        else
            eval "step_rc=\${rc_$name:-0}"
        fi
        say "$name"
        cat "$work/$name.log"
        if [ "$step_rc" -ne 0 ]; then
            say "FAILED: $name"
            finish_failed=1
        fi
    done
    return "$finish_failed"
}

stage3_debug() {
    stage build/stage3/tinfold env TINFOLD_CC="$debug_cc" "$repo/build/stage2/tinfold" build
    same build/stage2/tinfold.ll build/stage3/tinfold.ll
    same_binary build/stage2/tinfold build/stage3/tinfold
}

stage3_release() {
    stage build/release3/tinfold "$repo/build/release2/tinfold" build --release
    same build/release2/tinfold.ll build/release3/tinfold.ll
    same_binary build/release2/tinfold build/release3/tinfold
}

self_check() {
    sc_tag=$1
    sc_comp=$2
    sc_key=$(python3 scripts/input-key.py --base "$repo" "$sc_comp" | awk -v s="$sources" '{print $1 "-" s}')
    step_cached "self_check_$sc_tag" "$sc_key" sh -eu -c 'cd compiler/src && "$1" check main.tin' _ "$repo/$sc_comp"
}

check_library_cached() {
    cl_key=$(python3 scripts/input-key.py --base "$repo" build/release2/tinfold scripts/check-library.sh tinfold.json std libs)
    step_cached "library" "$cl_key" ./scripts/check-library.sh build/release2/tinfold
}

formatting() {
    if [ "$fresh" = 0 ]; then
        seed_file_cache fmt-corpus build/stage2/tinfold scripts/fmt-evals.py
        python3 scripts/fmt-evals.py build/stage2/tinfold --corpus --cache "$work/fmt-corpus.cache"
    else
        python3 scripts/fmt-evals.py build/stage2/tinfold --corpus
    fi
    python3 scripts/fmt-evals.py build/release2/tinfold
}

lexeme_blobs() {
    lb_key=$(deps_key --home . --root evals/mainline --extra build/release2/tinfold --extra scripts/selfhost.sh evals/mainline/lexemes/lexeme_comptime_only.tin)
    step_cached "lexeme_blobs" "$lb_key" sh -eu -c '
        rm -f build/lexeme-comptime-only.ll
        build/release2/tinfold build --release -o build/lexeme-comptime-only evals/mainline/lexemes/lexeme_comptime_only.tin
        if grep -Eq "@tf_sdata_|ComptimeOnlyMarker" build/lexeme-comptime-only.ll; then
            printf "%s\n" "Unexpected lexeme data in runtime IR" >&2
            exit 1
        fi'
}

# The compiler does not itself use every syntax transformer operation.
expansion() {
    ex_key=$(deps_key --home . --root evals/mainline --extra build/stage2/tinfold --extra build/release2/tinfold --extra scripts/selfhost.sh evals/mainline/ast/flow_where.tin)
    step_cached "expansion" "$ex_key" sh -eu -c '
        check_exp() {
            m=$1; c=$2; shift 2
            rm -f "build/flow-$m-1.ll" "build/flow-$m-2.ll"
            for p in 1 2; do "$c" build "$@" -o "build/flow-$m-$p" evals/mainline/ast/flow_where.tin; done
            cmp -s "build/flow-$m-1.ll" "build/flow-$m-2.ll"
            if grep -q ExpansionOnlyMarker "build/flow-$m-1.ll"; then
                printf "%s\n" "Unexpected expansion scratch data in runtime IR" >&2
                exit 1
            fi
        }
        check_exp debug build/stage2/tinfold
        check_exp release build/release2/tinfold --release'
}

# Pin the published representation independently of the runtime decoder.
# Bool states, sparse enum gap, Some(None), first-field tie, offset field and array.
optional_bytes() {
    ob_key=$(deps_key --home . --root evals/mainline --extra build/stage2/tinfold --extra build/release2/tinfold --extra scripts/selfhost.sh evals/mainline/niche/optional_published.tin)
    step_cached "optional_bytes" "$ob_key" sh -eu -c '
        check_ob() {
            m=$1; c=$2; shift 2
            rm -f "build/niche-$m.ll"
            "$c" build "$@" -o "build/niche-$m" evals/mainline/niche/optional_published.tin
            grep -Fq '\''constant [32 x i8] c"\02\00\01\03\02\02\00\00\00\00\00\00\00\00\00\00\02\00\00\00\00\00\00\00\02\00\00\00\00\00\00\00"'\'' "build/niche-$m.ll" || {
                echo "unexpected published optional bytes in $m" >&2; exit 1
            }
        }
        check_ob debug build/stage2/tinfold
        check_ob release build/release2/tinfold --release'
}

# Check the release IR before Clang chooses target-specific vector widths.
optional_lowering() {
    ol_key=$(deps_key --home . --root evals/mainline --extra build/release2/tinfold --extra scripts/selfhost.sh evals/mainline/niche/optional_scalar_return.tin evals/mainline/types/result_split_returns.tin)
    step_cached "optional_lowering" "$ol_key" sh -eu -c '
        rm -f build/optional-scalar.ll build/result-split.ll
        build/release2/tinfold build --release -o build/optional-scalar evals/mainline/niche/optional_scalar_return.tin
        grep -Eq '\''and i8 %[^,]+, 1$'\'' build/optional-scalar.ll
        grep -Fq '\''ret { i32, i32 }'\'' build/optional-scalar.ll
        build/release2/tinfold build --release -o build/result-split evals/mainline/types/result_split_returns.tin
        python3 - <<'\''PY'\''
import pathlib, re
txt = pathlib.Path("build/result-split.ll").read_text()
assert not re.search(r"^define .*\{ i8, i64 \} @", txt, re.M), "unexpected 16-byte split return"
want = {
    "make_u64": "ptr noalias nocapture writeonly %ret)",
    "make_opt_only": "ptr noalias nocapture writeonly %ret)",
    "make_pair": " { i8, i64, i64 } @",
    "wrap_pair": "ptr noalias nocapture writeonly %ret)",
}
seen = set()
for chunk in re.split(r"(?m)^(?=@tf_argc = external global i64$)", txt):
    sps = {m.group(1): m.group(2) for m in re.finditer(r"^(!\d+) = distinct !DISubprogram\(name: \"([^\"]+)\"", chunk, re.M)}
    for ln in chunk.splitlines():
        if not ln.startswith("define "):
            continue
        m = re.search(r"!dbg (!\d+)", ln)
        name = sps.get(m.group(1)) if m else None
        if name in want:
            assert want[name] in ln, f"{name}: unexpected signature: {ln}"
            seen.add(name)
assert seen == set(want), f"missing functions in result-split.ll: {sorted(set(want) - seen)}"
PY'
}

langref_cached() {
    lr_key=$(python3 scripts/input-key.py --base "$repo" build/release2/tinfold "$runner" scripts/langref.sh docs/langref tools/langref compiler/src std runtime libs)
    step_cached "langref" "$lr_key" env TINFOLD_SHARED_CACHE_PUBLISH="$runner_publish" ./scripts/langref.sh --check --compiler build/release2/tinfold
}

# Do not publish tools built by unproved (--fast or speculative) compilers into the shared cache.
# Pass inline so TINFOLD_SHARED_CACHE_PUBLISH never leaks into eval child environments.
if [ "$gate_mode" = full ] && [ "$chain" != behind ]; then
    runner_publish=1
else
    runner_publish=0
fi

if [ -z "$selected" ]; then
    say "eval-runner (Tinfold)"
    TINFOLD="$repo/build/release2/tinfold" TINFOLD_SHARED_CACHE_PUBLISH="$runner_publish" "$repo/eval-runner/build.sh"

    extra_suites=$(python3 scripts/select-suites.py)
    say "optional eval suites selected: ${extra_suites:-none}"
fi

lint() {
    if [ "$fresh" = 0 ]; then
        seed_file_cache lint build/release2/tinfold scripts/lint-sources.py
        python3 scripts/lint-sources.py build/release2/tinfold --cache "$work/lint.cache"
    else
        python3 scripts/lint-sources.py build/release2/tinfold
    fi
    lp_key=$(python3 scripts/input-key.py --base "$repo" build/release2/tinfold scripts/selfhost.sh)
    step_cached "lint_probe" "$lp_key" sh -eu -c '
        lint_compiler=build/release2/tinfold
        lint_probe=$1
        awk '\''BEGIN { print "fun main() {}"; for (i = 1; i < 500; i++) print "// padding" }'\'' > "$lint_probe/limit.tin"
        "$lint_compiler" lint "$lint_probe/limit.tin"
        printf '\''// padding\n'\'' >> "$lint_probe/limit.tin"
        if "$lint_compiler" lint "$lint_probe/limit.tin" > "$lint_probe/out" 2>&1; then
            printf "%s\n" "Expected lint to reject a 501-line source file" >&2
            exit 1
        fi
        grep -Fq "error[E0804]: file has 501 lines, exceeding limit 500" "$lint_probe/out"' _ "$work"
}

if [ "$chain" = behind ]; then
    steps=" proof"
    # The seed chain takes longest, so the other steps give way to it.
    renice -n 10 $$ > /dev/null || true
    start proof_debug proof_debug
fi
if [ "$stage3" = 1 ]; then
    start stage3_debug stage3_debug
    start stage3_release stage3_release
fi
run_eval_passes() {
    eval_status=0
    for pass in debug release interpret; do
        t_eval=$(date +%s)
        say "evals_$pass"
        case "$pass" in
            debug) suites build/stage2/tinfold debug || eval_status=1 ;;
            release) suites build/release2/tinfold release --release --no-panic-snippets || eval_status=1 ;;
            interpret) suites build/release2/tinfold interpret --engine interpret || eval_status=1 ;;
        esac
        record_time "evals_$pass" "$t_eval"
    done
    return "$eval_status"
}

if [ -z "$selected" ]; then
    start self_check_debug self_check debug build/stage2/tinfold
    start self_check_release self_check release build/release2/tinfold
    start library check_library_cached
    start formatting formatting
    start coverage ./scripts/diagnostics-coverage.sh
    start lexeme_blobs lexeme_blobs
    start expansion expansion
    start optional_bytes optional_bytes
    start optional_lowering optional_lowering
    start lint lint
    start langref langref_cached
else
    # Match complete job names in ready.py's JSON array.
    case "$selected" in
        *'"sources"'*) start formatting formatting; start lint lint ;;
    esac
fi
status=0
finish || status=$?
if [ "$chain" = behind ] && [ -e "$work/chained" ] && ! same_as_proof; then
    say "the last gate's compiler gave different compilers; starting again from the seed"
    rm -rf "${work:?}"
    unset TINFOLD_TEMP_DIR
    exec "$repo/scripts/selfhost.sh" --serial "$@"
fi
[ -n "$selected" ] || run_eval_passes || status=1
if [ "$chain" = ahead ] && ! fixed_point; then
    status=1
fi
[ "$status" = 0 ] || exit "$status"
if [ -n "$direct_plan" ]; then
    python3 -B scripts/direct_jobs.py "$direct_plan" "$eval_jobs"
elif [ -n "$selected$tool_plan" ]; then
    TINFOLD_SHARED_CACHE_PUBLISH=0 python3 scripts/run-selected.py "$selected$tool_plan" "$eval_jobs"
fi
if [ -n "$selected" ]; then
    no_temporary_files
    [ "$(source_key)" = "$sources" ] || exit 1
    print_timings
    say "selected checks passed (no full gate provenance published)"
    exit 0
fi
no_temporary_files
# Without this, an edit made during the gate would count as tested.
if [ "$(source_key)" = "$sources" ]; then
    if [ "$gate_mode" = full ]; then
        mkdir -p build/evals
        echo "$sources $(result_key)" > "$proven"
        if [ "$fresh" = 0 ]; then
            for st in "$work/step-stamps"/*.key; do
                [ -f "$st" ] || continue
                st_name=$(basename "$st" .key)
                st_key=$(cat "$st")
                python3 scripts/step-cache.py write "build/evals/steps/$st_name.key" "$st_key"
                if [ "$shared_cache" != none ]; then
                    python3 scripts/shared-cache.py publish step "$shared_cache" "${st_name}__${st_key}" "$st" || true
                fi
            done
            for cname in fmt-corpus lint; do
                if [ -f "$work/$cname.cache" ]; then
                    mv -f "$work/$cname.cache" "build/evals/$cname.cache"
                    if [ "$shared_cache" != none ] && [ -f "$work/$cname.key" ]; then
                        python3 scripts/shared-cache.py publish cache "$shared_cache" "$(cat "$work/$cname.key")" "build/evals/$cname.cache" || true
                    fi
                fi
            done
            if [ "$shared_cache" != none ] && [ -s "$work/eval-reuse-keys" ]; then
                while IFS='|' read -r er_entry er_dir er_gen; do
                    [ -n "$er_entry" ] || continue
                    if [ -n "$er_gen" ]; then
                        python3 scripts/shared-cache.py publish eval-reuse "$shared_cache" "$er_entry" "$er_dir" "$er_gen" || true
                    else
                        python3 scripts/shared-cache.py publish eval-reuse "$shared_cache" "$er_entry" "$er_dir" || true
                    fi
                done < "$work/eval-reuse-keys"
            fi
        fi
        if [ "$fresh" = 0 ] && [ "$shared_cache" != none ]; then
            python3 scripts/shared-cache.py publish compiler "$shared_cache" "$sources" build || true
        fi
    else
        say "FAST MODE SUMMARY (non-authoritative; run full gate before merge)"
        if [ "$chain" = fast ]; then
            say "  omitted: seed chain (stage0 -> stage1)"
        fi
        if [ -n "$gate_only" ]; then
            say "  mainline themes: $gate_only (other mainline themes omitted)"
        fi
        say "  authoritative provenance: NOT published"
    fi
else
    say "the compiler's sources changed during the gate; not publishing authoritative provenance"
    exit 1
fi
print_timings
say "gate passed"
