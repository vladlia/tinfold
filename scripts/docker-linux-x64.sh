#!/bin/sh
# Runs a command on this checkout in the linux-x64 reference container
# (docs/LINUX-X64.md §7.1). Without arguments it runs scripts/qualify-linux-x64.sh.
# Usage: scripts/docker-linux-x64.sh [flags...] [--] [command [args...]]
#
# Sources are copied into a volume, so build outputs stay on a Linux file
# system and never mix with the host's. Only files git would track are copied.
# Immutable Linux x86_64 artifacts are shared across volumes via a dedicated
# Linux Docker volume mounted at /shared-cache (default:
# tinfold-linux-x64-shared-cache; override with --shared-cache VOL|none or
# TINFOLD_DOCKER_SHARED_CACHE=VOL|none; TINFOLD_SHARED_CACHE=none also disables).
# Flags (matching scripts/selfhost.sh):
#   --full | --fast          authoritative gate (default) or fast dev loop
#   --only themes            comma-separated mainline themes (only with --fast)
#   --stage3                 force stage3 fixed-point check (default: auto)
#   --all-suites             run all optional suites in evals/suites.txt
#   --serial                 wait for the seed chain before checks
#   --fresh                  bypass and skip mounting all caches
#   --jobs N                 gate-wide concurrency budget
#   --shared-cache VOL|none  Linux shared-cache Docker volume (or none)
#   --gate-lock wait|none    repository-wide gate serialization
#   --gate-slots N           concurrent gate slots sharing the host (default 2)
# TINFOLD_DOCKER_VOLUME names the work volume, TINFOLD_DOCKER_IMAGE the image,
# and TINFOLD_DOCKER_FLAGS adds `docker run` flags.
set -eu

repo=$(CDPATH= cd -P "$(dirname "$0")/.." && pwd)
cd "$repo"
image=${TINFOLD_DOCKER_IMAGE:-tinfold-linux-x64}
volume=${TINFOLD_DOCKER_VOLUME:-tinfold-linux-x64-work}

usage() {
    echo "usage: scripts/docker-linux-x64.sh [--full|--fast] [--only themes] [--stage3] [--all-suites] [--serial] [--fresh] [--jobs N] [--shared-cache VOL|none] [--gate-lock wait|none] [--gate-slots N] [--] [command [args...]]" >&2
    exit 2
}

parse_bool_env() {
    case "${2:-0}" in
        0|1) printf '%s' "${2:-0}" ;;
        *) echo "docker-linux-x64.sh: $1 must be 0 or 1, not '$2'" >&2; exit 2 ;;
    esac
}

gate_mode=${TINFOLD_GATE_MODE:-full}
gate_only=${TINFOLD_GATE_ONLY:-}
serial=$(parse_bool_env TINFOLD_GATE_SERIAL "${TINFOLD_GATE_SERIAL:-0}")
fresh=$(parse_bool_env TINFOLD_GATE_FRESH "${TINFOLD_GATE_FRESH:-0}")
stage3=${TINFOLD_GATE_STAGE3:-}
[ -z "$stage3" ] || stage3=$(parse_bool_env TINFOLD_GATE_STAGE3 "$stage3")
eval_suites=${TINFOLD_EVAL_SUITES:-}
gate_jobs=${TINFOLD_GATE_JOBS:-}
gate_lock=${TINFOLD_GATE_LOCK:-wait}
gate_slots=${TINFOLD_GATE_SLOTS:-2}
shared_cache_vol=${TINFOLD_DOCKER_SHARED_CACHE:-}
if [ -z "$shared_cache_vol" ]; then
    if [ "${TINFOLD_SHARED_CACHE:-}" = none ]; then
        shared_cache_vol=none
    else
        shared_cache_vol=tinfold-linux-x64-shared-cache
    fi
fi

while [ $# -gt 0 ]; do
    case "$1" in
        --full) gate_mode=full; shift ;;
        --fast) gate_mode=fast; shift ;;
        --only) [ $# -ge 2 ] || usage; gate_only=$2; shift 2 ;;
        --only=*) gate_only=${1#--only=}; shift ;;
        --stage3) stage3=1; shift ;;
        --all-suites) eval_suites=all; shift ;;
        --serial) serial=1; shift ;;
        --fresh) fresh=1; shift ;;
        --jobs) [ $# -ge 2 ] || usage; gate_jobs=$2; shift 2 ;;
        --jobs=*) gate_jobs=${1#--jobs=}; shift ;;
        --shared-cache) [ $# -ge 2 ] || usage; shared_cache_vol=$2; shift 2 ;;
        --shared-cache=*) shared_cache_vol=${1#--shared-cache=}; shift ;;
        --gate-lock) [ $# -ge 2 ] || usage; gate_lock=$2; shift 2 ;;
        --gate-lock=*) gate_lock=${1#--gate-lock=}; shift ;;
        --gate-slots) [ $# -ge 2 ] || usage; gate_slots=$2; shift 2 ;;
        --gate-slots=*) gate_slots=${1#--gate-slots=}; shift ;;
        --) shift; break ;;
        -*) echo "docker-linux-x64.sh: unknown option '$1'" >&2; usage ;;
        *) break ;;
    esac
done

case "$gate_mode" in
    full|fast) ;;
    *) echo "docker-linux-x64.sh: mode must be full or fast, not '$gate_mode'" >&2; exit 2 ;;
esac
case "$gate_lock" in
    wait|none) ;;
    *) echo "docker-linux-x64.sh: TINFOLD_GATE_LOCK must be wait or none, not '$gate_lock'" >&2; exit 2 ;;
esac
case "$gate_slots" in
    ''|*[!0-9]*|0) echo "docker-linux-x64.sh: TINFOLD_GATE_SLOTS must be a positive integer, not '$gate_slots'" >&2; exit 2 ;;
esac
if [ -n "$gate_jobs" ]; then
    case "$gate_jobs" in
        ''|*[!0-9]*|0) echo "docker-linux-x64.sh: jobs must be a positive integer, not '$gate_jobs'" >&2; exit 2 ;;
    esac
fi
if [ "$fresh" = 1 ] && [ "$gate_mode" = fast ]; then
    echo "docker-linux-x64.sh: --fresh cannot be combined with --fast" >&2
    exit 2
fi
if [ -n "$gate_only" ] && [ "$gate_mode" != fast ]; then
    echo "docker-linux-x64.sh: --only requires --fast" >&2
    exit 2
fi
if [ "$shared_cache_vol" != none ]; then
    case "$shared_cache_vol" in
        ''|*/*) echo "docker-linux-x64.sh: --shared-cache must be a Docker volume name or 'none', not '$shared_cache_vol'" >&2; exit 2 ;;
    esac
fi

[ $# -gt 0 ] || set -- scripts/qualify-linux-x64.sh

# Preserve resolved options across gate-lock re-execs.
export TINFOLD_GATE_MODE="$gate_mode"
export TINFOLD_GATE_ONLY="$gate_only"
export TINFOLD_GATE_SERIAL="$serial"
export TINFOLD_GATE_FRESH="$fresh"
[ -z "$stage3" ] || export TINFOLD_GATE_STAGE3="$stage3"
[ -z "$eval_suites" ] || export TINFOLD_EVAL_SUITES="$eval_suites"
[ -z "$gate_jobs" ] || export TINFOLD_GATE_JOBS="$gate_jobs"
export TINFOLD_DOCKER_SHARED_CACHE="$shared_cache_vol"
export TINFOLD_GATE_LOCK="$gate_lock"
export TINFOLD_GATE_SLOTS="$gate_slots"

# Serialize concurrent runs targeting the exact same Docker context + volume first
# (so a volume waiter does not hold a repository gate slot while idle).
if [ "${TINFOLD_DOCKER_LOCK_HELD:-0}" != 1 ] && [ "$gate_lock" = wait ]; then
    docker_ctx=$(docker context show 2>/dev/null || echo default)
    lock_key=$(python3 -c 'import hashlib,sys; print(hashlib.sha256(("|".join(sys.argv[1:])).encode()).hexdigest()[:16])' "${DOCKER_HOST:-}" "$docker_ctx" "$volume")
    export TINFOLD_DOCKER_LOCK_HELD=1
    exec python3 "$repo/scripts/gate-lock.py" --slots 1 "/tmp/tinfold-docker-${lock_key}.lock" "docker volume $volume" -- "$repo/scripts/docker-linux-x64.sh" -- "$@"
fi

# Acquire one slot of the shared repository gate lock so macOS and Linux gates
# share the host's CPU budget cleanly (default 2 concurrent gates total).
if [ "${TINFOLD_DOCKER_LOCK_HELD:-0}" = 1 ] && [ "${TINFOLD_GATE_LOCK_HELD:-0}" != 1 ] && [ "$gate_lock" = wait ]; then
    common_git=$(git rev-parse --git-common-dir 2>/dev/null || echo "$repo/.git")
    case "$common_git" in
        /*) ;;
        *) common_git="$repo/$common_git" ;;
    esac
    export TINFOLD_GATE_LOCK_HELD=1
    exec python3 "$repo/scripts/gate-lock.py" --slots "$gate_slots" "$common_git/tinfold-gate.lock" "repository gate" -- "$repo/scripts/docker-linux-x64.sh" -- "$@"
fi

# Default container job budget to host_cpus / gate_slots when unset.
if [ "$gate_lock" = wait ] && [ "$gate_slots" -gt 1 ]; then
    host_cpus=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)
    slot_jobs=$((host_cpus / gate_slots))
    [ "$slot_jobs" -ge 1 ] || slot_jobs=1
    if [ -z "${TINFOLD_GATE_JOBS:-}" ]; then
        TINFOLD_GATE_JOBS="$slot_jobs"
        export TINFOLD_GATE_JOBS
    fi
    if [ -z "${TINFOLD_EVAL_JOBS:-}" ]; then
        TINFOLD_EVAL_JOBS="$slot_jobs"
        export TINFOLD_EVAL_JOBS
    fi
fi

# Tag by Dockerfile hash when untagged so concurrent worktrees with different
# Dockerfiles do not overwrite and GC each other's image between build and run.
case "$image" in
    *:*) ;;
    *)
        df_hash=$(python3 -c 'import hashlib, pathlib; print(hashlib.sha256(pathlib.Path("docker/linux-x64.Dockerfile").read_bytes()).hexdigest()[:12])')
        image="${image}:${df_hash}"
        ;;
esac
image=$(docker build --quiet --platform linux/amd64 -t "$image" -f docker/linux-x64.Dockerfile docker)

list=$(mktemp)
list_after=$(mktemp)
sig_before=$(mktemp)
sig_after=$(mktemp)
cname="tinfold-x64-$$-$(date +%s)"
cleanup() {
    rm -f "$list" "$list_after" "$sig_before" "$sig_after"
    docker rm -f "$cname" >/dev/null 2>&1 || true
}
trap cleanup EXIT
trap 'cleanup; exit 130' INT TERM

write_source_list() {
    # Deleted but uncommitted files are still listed, so keep only existing ones.
    git ls-files -coz --exclude-standard | python3 -c '
import os, sys
names = sys.stdin.buffer.read().split(b"\0")
sys.stdout.buffer.write(b"\0".join(n for n in names if n and os.path.lexists(n)))' > "$1"
}

snapshot_sig() {
    python3 -c '
import hashlib, os, sys
paths = sorted(p for p in open(sys.argv[1], "rb").read().split(b"\0") if p)
h = hashlib.sha256()
for p in paths:
    try:
        st = os.lstat(p)
        h.update(p + b"\0" + f"{st.st_mode}:{st.st_size}:{st.st_mtime_ns}\n".encode())
    except FileNotFoundError:
        h.update(p + b"\0MISSING\n")
print(h.hexdigest())' "$1"
}

write_source_list "$list"

# Snapshot metadata and resolve host-side suites/stage3 right around the tar
# copy so the selection matches the exact sources copied into Docker.
snapshot_sig "$list" > "$sig_before"
if [ "$1" = scripts/qualify-linux-x64.sh ]; then
    if { [ -z "$eval_suites" ] && { [ -z "${TINFOLD_EVAL_LIBRARIES:-}" ] || [ "${TINFOLD_EVAL_LIBRARIES:-}" = changed ]; }; } || [ "$eval_suites" = changed ]; then
        picked=$(python3 "$repo/scripts/select-suites.py")
        if [ -z "$picked" ]; then
            eval_suites=none
        else
            eval_suites=$(printf '%s' "$picked" | tr ' ' ',')
        fi
        export TINFOLD_EVAL_SUITES="$eval_suites"
    fi
    if [ -z "$stage3" ]; then
        if [ "$gate_mode" = fast ]; then
            stage3=0
        else
            stage3=$(python3 "$repo/scripts/needs-stage3.py")
        fi
        export TINFOLD_GATE_STAGE3="$stage3"
    fi
    printf '== host auto-select: mode=%s suites=%s stage3=%s shared_cache=%s\n' \
        "$gate_mode" "${TINFOLD_EVAL_SUITES:-${TINFOLD_EVAL_LIBRARIES:-changed}}" "$stage3" \
        "$(if [ "$fresh" = 1 ]; then echo none; else echo "$shared_cache_vol"; fi)"
fi

COPYFILE_DISABLE=1 tar --null -T "$list" -cf - | docker run --rm -i --platform linux/amd64 \
    -v "$volume":/work "$image" sh -c '
        set -e
        rm -rf /work/incoming
        mkdir -p /work/incoming /work/tinfold
        tar -xf - -C /work/incoming 2>/dev/null
        rsync -a --delete --exclude=/build \
            /work/incoming/ /work/tinfold/
        rm -rf /work/incoming'

write_source_list "$list_after"
snapshot_sig "$list_after" > "$sig_after"
if ! cmp -s "$sig_before" "$sig_after"; then
    echo "docker-linux-x64.sh: working tree changed during source snapshot; aborting" >&2
    exit 1
fi

# Host already holds the volume lock and repository gate slot, so disable
# redundant container-side locking (and racy shared-cache object sweeping).
forward="-e TINFOLD_GATE_LOCK=none -e TINFOLD_GATE_SLOTS=$gate_slots"
cache_mount=""
if [ "$fresh" = 1 ] || [ "$shared_cache_vol" = none ]; then
    forward="$forward -e TINFOLD_SHARED_CACHE=none"
else
    cache_mount="-v ${shared_cache_vol}:/shared-cache"
    forward="$forward -e TINFOLD_SHARED_CACHE=/shared-cache"
fi
for name in TINFOLD_EVAL_SUITES TINFOLD_EVAL_LIBRARIES TINFOLD_EVAL_TIMEOUT_MS TINFOLD_EVAL_JOBS \
    TINFOLD_GATE_JOBS TINFOLD_GATE_MODE TINFOLD_GATE_ONLY TINFOLD_GATE_FRESH \
    TINFOLD_GATE_SERIAL TINFOLD_GATE_STAGE3; do
    forward="$forward -e $name"
done
# Run in background with inherited stdin (<&0) + wait so INT/TERM traps fire
# immediately and remove the container without breaking piped/interactive stdin.
# shellcheck disable=SC2086
docker run --rm --name "$cname" --platform linux/amd64 $forward $cache_mount ${TINFOLD_DOCKER_FLAGS:-} \
    -v "$volume":/work -w /work/tinfold "$image" "$@" <&0 &
docker_pid=$!
wait "$docker_pid"
