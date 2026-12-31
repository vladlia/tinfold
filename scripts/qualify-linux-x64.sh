#!/bin/sh
# The linux-x64 gate (docs/LINUX-X64.md §7.3). Run it on Linux x86-64, or
# through scripts/docker-linux-x64.sh. Respects evals/suites.txt by default
# (override with --all-suites or TINFOLD_EVAL_SUITES=all|none) and runs --stage3
# when compiler/codegen inputs changed (or when --stage3 / TINFOLD_GATE_STAGE3=1).
set -eu

repo=$(CDPATH= cd -P "$(dirname "$0")/.." && pwd)
cd "$repo"
say() { printf '== %s\n' "$*"; }

usage() {
    echo "usage: scripts/qualify-linux-x64.sh [--full|--fast] [--only themes] [--stage3] [--all-suites] [--serial] [--fresh] [--jobs N] [--shared-cache DIR|none] [--gate-lock wait|none] [--gate-slots N]" >&2
    exit 2
}

parse_bool_env() {
    case "${2:-0}" in
        0|1) printf '%s' "${2:-0}" ;;
        *) echo "qualify-linux-x64.sh: $1 must be 0 or 1, not '$2'" >&2; exit 2 ;;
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
shared_cache=${TINFOLD_SHARED_CACHE:-}

tool_plan=
while [ $# -gt 0 ]; do
    case "$1" in
        --full) gate_mode=full; shift ;;
        --fast) gate_mode=fast; shift ;;
        --with-tools) [ $# -ge 2 ] || usage; tool_plan=$2; shift 2 ;;
        --only) [ $# -ge 2 ] || usage; gate_only=$2; shift 2 ;;
        --only=*) gate_only=${1#--only=}; shift ;;
        --stage3) stage3=1; shift ;;
        --all-suites) eval_suites=all; shift ;;
        --serial) serial=1; shift ;;
        --fresh) fresh=1; shift ;;
        --jobs) [ $# -ge 2 ] || usage; gate_jobs=$2; shift 2 ;;
        --jobs=*) gate_jobs=${1#--jobs=}; shift ;;
        --shared-cache) [ $# -ge 2 ] || usage; shared_cache=$2; shift 2 ;;
        --shared-cache=*) shared_cache=${1#--shared-cache=}; shift ;;
        --gate-lock) [ $# -ge 2 ] || usage; gate_lock=$2; shift 2 ;;
        --gate-lock=*) gate_lock=${1#--gate-lock=}; shift ;;
        --gate-slots) [ $# -ge 2 ] || usage; gate_slots=$2; shift 2 ;;
        --gate-slots=*) gate_slots=${1#--gate-slots=}; shift ;;
        *) usage ;;
    esac
done

case "$gate_mode" in
    full|fast) ;;
    *) echo "qualify-linux-x64.sh: mode must be full or fast, not '$gate_mode'" >&2; exit 2 ;;
esac
case "$gate_lock" in
    wait|none) ;;
    *) echo "qualify-linux-x64.sh: gate-lock must be wait or none, not '$gate_lock'" >&2; exit 2 ;;
esac
case "$gate_slots" in
    ''|*[!0-9]*|0) echo "qualify-linux-x64.sh: gate-slots must be a positive integer, not '$gate_slots'" >&2; exit 2 ;;
esac
if [ -n "$gate_jobs" ]; then
    case "$gate_jobs" in
        ''|*[!0-9]*|0) echo "qualify-linux-x64.sh: jobs must be a positive integer, not '$gate_jobs'" >&2; exit 2 ;;
    esac
fi
if [ "$fresh" = 1 ] && [ "$gate_mode" = fast ]; then
    echo "qualify-linux-x64.sh: --fresh cannot be combined with --fast" >&2
    exit 2
fi
if [ -n "$gate_only" ] && [ "$gate_mode" != fast ]; then
    echo "qualify-linux-x64.sh: --only requires --fast" >&2
    exit 2
fi

if [ -z "$stage3" ]; then
    if [ "$gate_mode" = fast ]; then
        stage3=0
    elif [ -e .git ]; then
        stage3=$(python3 scripts/needs-stage3.py)
    else
        stage3=1
    fi
fi

if [ -z "$shared_cache" ]; then
    common_git=$(git rev-parse --git-common-dir 2>/dev/null || echo "$repo/.git")
    case "$common_git" in
        /*) ;;
        *) common_git="$repo/$common_git" ;;
    esac
    common_root=$(CDPATH= cd -P "$common_git/.." 2>/dev/null && pwd || echo "$repo")
    shared_cache="$common_root/build/shared-cache"
fi

export TINFOLD_GATE_MODE="$gate_mode"
export TINFOLD_GATE_ONLY="$gate_only"
export TINFOLD_GATE_SERIAL="$serial"
export TINFOLD_GATE_FRESH="$fresh"
export TINFOLD_GATE_STAGE3="$stage3"
export TINFOLD_GATE_LOCK="$gate_lock"
export TINFOLD_GATE_SLOTS="$gate_slots"
export TINFOLD_SHARED_CACHE="$shared_cache"
[ -z "$gate_jobs" ] || export TINFOLD_GATE_JOBS="$gate_jobs"
[ -z "$eval_suites" ] || export TINFOLD_EVAL_SUITES="$eval_suites"
export TINFOLD_EVAL_TIMEOUT_MS="${TINFOLD_EVAL_TIMEOUT_MS:-300000}"

q_start=$(date +%s)
work=$(mktemp -d "${TMPDIR:-/tmp}/tinfold-linux-qual.XXXXXX")
fresh_cache=""
lsp_tested=""
cleanup_qual() {
    if [ -f "$work/lsp-tested.path" ]; then
        lsp_tmp=$(cat "$work/lsp-tested.path" 2>/dev/null || true)
        [ -z "$lsp_tmp" ] || rm -rf "$lsp_tmp"
    fi
    rm -rf "${work:?}"
    [ -z "$fresh_cache" ] || rm -rf "$fresh_cache"
}
trap cleanup_qual EXIT
trap 'exit 130' INT TERM
mkdir "$work/step-stamps"

step_cached() {
    sc_name=$1
    sc_key=$2
    shift 2
    if [ "$fresh" = 0 ] && python3 scripts/step-cache.py check "build/evals/steps/$sc_name.key" "$sc_key"; then
        echo "$sc_name: cached (unchanged)"
        return 0
    fi
    if [ "$fresh" = 0 ] && [ "$shared_cache" != none ] && \
       python3 scripts/shared-cache.py fetch step "$shared_cache" "${sc_name}__${sc_key}" "$work/step-stamps/$sc_name.key"; then
        echo "$sc_name: cached (shared)"
        return 0
    fi
    "$@"
    printf '%s\n' "$sc_key" > "$work/step-stamps/$sc_name.key"
}

deps_key() {
    dk_list=$(python3 scripts/module-deps.py "$@")
    [ -n "$dk_list" ]
    printf '%s\n' "$dk_list" | python3 scripts/input-key.py --base "$repo" --stdin
}

say "toolchain"
clang --version | head -1
cc --version | head -1
ld.lld --version
ldd --version | head -1

say "selfhost (mode=$gate_mode stage3=$stage3 suites=${TINFOLD_EVAL_SUITES:-changed})"
if [ -n "$tool_plan" ]; then set -- --with-tools "$tool_plan"; fi
scripts/selfhost.sh "$@"
# Compare these with the macOS build of the same sources.
sha256sum build/stage2/tinfold.ll build/release2/tinfold.ll

if [ "$gate_mode" = fast ]; then
    say "FAST MODE SUMMARY (non-authoritative; run full linux-x64 gate before merge)"
    say "  omitted: object-cache.py, inspect-elf.py, tinfold-lsp build+tests, LLD-linked evals"
    say "  timing (total $(($(date +%s) - q_start))s)"
    say "linux-x64 fast qualification passed"
    exit 0
fi

if [ "$fresh" = 1 ]; then
    # Keep fresh object cache under $repo/build so `tinfold run` finds $repo/std/ and $repo/runtime/.
    mkdir -p "$repo/build"
    fresh_cache=$(mktemp -d "$repo/build/fresh-linux-cache.XXXXXX")
    mkdir -p "$work/fresh-langref"
    export TINFOLD_CACHE_DIR="$fresh_cache"
    export TINFOLD_LANGREF_CACHE="$work/fresh-langref"
fi
# Defer shared tool publication (e.g. tinfold-lsp) until all qualification checks pass.
export TINFOLD_SHARED_CACHE_PUBLISH=0

object_cache_check() {
    oc_key=$(deps_key --home . --root evals/mainline --root evals/ml \
        --extra build/release2/tinfold \
        --extra scripts/object-cache.py \
        --extra evals/mainline/support \
        evals/mainline/support/empty_program.tin \
        evals/mainline/tooling/scale.tin \
        evals/ml/tensor/review.tin)
    step_cached linux_object_cache "$oc_key" python3 scripts/object-cache.py build/release2/tinfold
}

language_server() {
    TINFOLD=build/release2/tinfold TINFOLD_SHARED_CACHE_PUBLISH=0 tools/lsp/build.sh
    # Keep the tested snapshot under $repo/build so tinfold-lsp's current_exe() walk finds $repo/std/ and $repo/runtime/.
    mkdir -p "$repo/build"
    lsp_tested=$(mktemp -d "$repo/build/lsp-tested.XXXXXX")
    printf '%s\n' "$lsp_tested" > "$work/lsp-tested.path"
    cp -p build/lsp/inputs.key "$work/lsp-inputs.key"
    cp -p build/lsp/tinfold-lsp "$lsp_tested/tinfold-lsp"
    [ ! -f build/lsp/tinfold-lsp.ll ] || cp -p build/lsp/tinfold-lsp.ll "$lsp_tested/tinfold-lsp.ll"
    [ ! -d build/lsp/tinfold-lsp.dSYM ] || cp -Rp build/lsp/tinfold-lsp.dSYM "$lsp_tested/tinfold-lsp.dSYM"
    lsp_bin_sha=$(sha256sum "$lsp_tested/tinfold-lsp" | awk '{print $1}')
    lsp_deps_key=$(python3 scripts/input-key.py --base "$repo" \
        build/release2/tinfold \
        tools/lsp/test_lsp.py tools/lsp/test_root.py \
        evals/mainline/ast/ast_capture.tin std runtime libs/data)
    lsp_key=$(printf '%s|%s\n' "$lsp_bin_sha" "$lsp_deps_key" | sha256sum | awk '{print $1}')
    step_cached linux_lsp_tests "$lsp_key" sh -eu -c \
        'python3 tools/lsp/test_lsp.py "$1" && python3 tools/lsp/test_root.py "$1" build/release2/tinfold' _ "$lsp_tested/tinfold-lsp"
}

inspect_elf_check() {
    ie_key=$(deps_key --home . --root evals/mainline --root evals/ml \
        --extra build/release2/tinfold \
        --extra scripts/inspect-elf.py \
        --extra tinfold.json \
        --extra "$(command -v ld.lld)" \
        --extra "$(command -v ld.bfd)" \
        --extra "$(command -v llvm-dwarfdump-18)" \
        --extra "$(command -v readelf)" \
        --extra "$(command -v nm)" \
        --extra "$(command -v objdump)" \
        evals/mainline/runtime/diag_panic_div_zero.tin \
        evals/mainline/concurrency/chan_mutex.tin \
        evals/ml/tensor/review.tin)
    step_cached linux_inspect_elf "$ie_key" python3 scripts/inspect-elf.py build/release2/tinfold
}

t_extras=$(date +%s)
say "object caches + language server + ELF files in parallel"
object_cache_check &
pid_cache=$!
language_server &
pid_lsp=$!
inspect_elf_check &
pid_elf=$!
failed=0
for pid in "$pid_cache" "$pid_lsp" "$pid_elf"; do
    wait "$pid" || failed=1
done
[ "$failed" = 0 ]
extras_s=$(($(date +%s) - t_extras))

# The evals above linked with the system's default linker. These themes depend
# most on the linker: unwinding, traces, threads and the debugger.
t_lld=$(date +%s)
say "evals linked with LLD"
mkdir -p build/lld
printf '#!/bin/sh\nexec %s -fuse-ld=lld -Wno-unused-command-line-argument "$@"\n' "$(command -v clang)" > build/lld/clang
chmod +x build/lld/clang
# A program is reused only if this linker linked it.
linker=$(cat build/lld/clang "$(command -v ld.lld)" | sha256sum | cut -c1-16)
jobs=${TINFOLD_GATE_JOBS:-$(nproc)}
[ "${TINFOLD_EVAL_JOBS:-$jobs}" -ge "$jobs" ] || jobs=$TINFOLD_EVAL_JOBS

lld_base_key=$(python3 -c '
import importlib.util, subprocess, sys
from pathlib import Path
repo = Path.cwd()
suite = repo / "evals/mainline"
themes = ["runtime", "platform", "concurrency", "debugger"]
entries = [suite / t for t in themes]
spec = importlib.util.spec_from_file_location("md", repo / "scripts/module-deps.py")
md = importlib.util.module_from_spec(spec); spec.loader.exec_module(md)
extras = [
    repo / "build/release2/tinfold",
    repo / "build/eval-runner/tinfold-evals",
    repo / "build/lld/clang",
    Path(sys.argv[1]),
    repo / "scripts/qualify-linux-x64.sh",
    repo / "tinfold.json",
    suite / "support",
]
default_entries = []
plain_cases = set()
overlay_pairs = []
for d in entries:
    for p in sorted(d.rglob("*")):
        if not p.is_file():
            continue
        if p.suffix != ".expect":
            default_entries.append(p)
            continue
        extras.append(p)
        overlay = None
        case_file = p.with_suffix(".tin")
        for line in p.read_text().splitlines():
            if line.startswith("file="):
                fp = (suite / line[len("file="):]).resolve()
                if fp.exists():
                    case_file = fp
                    default_entries.append(fp)
            elif line.startswith("same_as="):
                sp = (suite / line[len("same_as="):]).resolve()
                if sp.exists():
                    default_entries.append(sp)
                    plain_cases.add(sp)
                pe = sp.with_suffix(".expect")
                if pe.exists():
                    extras.append(pe)
            elif line.startswith("toolchain="):
                ov = (suite / line[len("toolchain="):]).resolve()
                if ov.is_dir():
                    overlay = ov
        if case_file.exists():
            if overlay is not None:
                overlay_pairs.append((case_file.resolve(), overlay))
            else:
                plain_cases.add(case_file.resolve())
overlay_cases = {cf for cf, _ov in overlay_pairs} - plain_cases
default_entries = [p for p in default_entries if p.resolve() not in overlay_cases]
all_deps, _fb = md.discover(repo, [suite], default_entries, extras)
dep_set = set(all_deps)
for case_file, ov in overlay_pairs:
    ov_deps, _ov_fb = md.discover(repo, [suite], [case_file], [], [ov])
    dep_set.update(ov_deps)
res = subprocess.run(
    ["python3", "scripts/input-key.py", "--base", str(repo), "--stdin"],
    input="\n".join(str(p) for p in sorted(dep_set)) + "\n",
    text=True,
    capture_output=True,
    check=True,
)
print(res.stdout.strip())
' "$(command -v ld.lld)")

run_lld_evals() {
    lld_jobs=$1
    lld_timeout=$2
    lld_fresh=$3
    lld_reuse=$4
    lld_mode=$5
    set -- --compiler build/release2/tinfold --suite evals/mainline \
        --only runtime,platform,concurrency,debugger \
        --jobs "$lld_jobs" --timeout-ms "$lld_timeout"
    if [ "$lld_mode" = release ]; then
        set -- "$@" --release --no-panic-snippets
    fi
    if [ "$lld_fresh" = 0 ]; then
        set -- "$@" --reuse "$lld_reuse"
    fi
    PATH="$repo/build/lld:$PATH" build/eval-runner/tinfold-evals "$@"
}

for mode in debug release; do
    lld_key=$(printf '%s|%s|%s\n' "$lld_base_key" "$linker" "$mode" | sha256sum | awk '{print $1}')
    step_cached "linux_lld_$mode" "$lld_key" run_lld_evals \
        "$jobs" "$TINFOLD_EVAL_TIMEOUT_MS" "$fresh" "build/evals/mainline-lld-$linker-$mode" "$mode"
done
lld_s=$(($(date +%s) - t_lld))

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
    lsp_tested_dir=$(cat "$work/lsp-tested.path" 2>/dev/null || true)
    if [ "$shared_cache" != none ] && [ -f "$work/lsp-inputs.key" ] && [ -n "$lsp_tested_dir" ] && [ -x "$lsp_tested_dir/tinfold-lsp" ]; then
        lsp_built_key=$(cat "$work/lsp-inputs.key")
        lsp_now_deps=$(python3 scripts/module-deps.py --home "$repo" --root "$repo/compiler/src" --root "$repo/tools/lsp" \
            --extra "$repo/build/release2/tinfold" --extra "$repo/tools/lsp/build.sh" "$repo/tools/lsp/main.tin")
        lsp_now_key="$(printf '%s\n' "$lsp_now_deps" | python3 scripts/input-key.py --base "$repo" --stdin)-release"
        if [ "$lsp_built_key" = "$lsp_now_key" ]; then
            python3 scripts/shared-cache.py publish tool "$shared_cache" "lsp-$lsp_built_key" "$lsp_tested_dir/tinfold-lsp" || true
        fi
    fi
    [ -z "$lsp_tested_dir" ] || rm -rf "$lsp_tested_dir"
fi

say "linux timing (total $(($(date +%s) - q_start))s): extras=${extras_s}s lld=${lld_s}s"
say "linux-x64 qualification passed"
