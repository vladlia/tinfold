#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/benchmarks"
TINFOLD="${TINFOLD:-$ROOT/build/release3/tinfold}"
RUNS="${RUNS:-5}"

if [[ ! -x "$TINFOLD" ]]; then
    echo "error: Tinfold compiler not found at $TINFOLD (set TINFOLD=... or run scripts/selfhost.sh)" >&2
    exit 1
fi

mkdir -p "$OUT"

echo "Building Tinfold (--release / clang -O2)..."
"$TINFOLD" build --release -o "$OUT/bench_tin" "$ROOT/benchmarks/bench.tin"

echo "Building Tinfold (--release --no-overflow-checks)..."
"$TINFOLD" build --release --no-overflow-checks -o "$OUT/bench_tin_noovf" "$ROOT/benchmarks/bench.tin"

echo "Building Rust (rustc -C opt-level=2)..."
rustc -C opt-level=2 "$ROOT/benchmarks/bench.rs" -o "$OUT/bench_rs_o2"

echo "Building Rust (rustc -C opt-level=3)..."
rustc -C opt-level=3 "$ROOT/benchmarks/bench.rs" -o "$OUT/bench_rs_o3"

echo ""
echo "Running $RUNS iterations of each binary..."

python3 - "$OUT/bench_tin" "$OUT/bench_tin_noovf" "$OUT/bench_rs_o2" "$OUT/bench_rs_o3" "$RUNS" <<'PY'
import re
import statistics
import subprocess
import sys

tin_bin, tin_noovf_bin, rs_o2_bin, rs_o3_bin, runs_s = sys.argv[1:6]
runs = int(runs_s)
line_re = re.compile(r"^([a-z0-9_]+):\s+(\d+)\s+ms\s+\(res=(\d+)\)$")

def run_many(path):
    times = {}
    results = {}
    for _ in range(runs):
        out = subprocess.check_output([path], text=True)
        for line in out.strip().splitlines():
            m = line_re.match(line.strip())
            if not m:
                raise RuntimeError(f"unexpected output line from {path}: {line!r}")
            name, ms, res = m.group(1), int(m.group(2)), m.group(3)
            times.setdefault(name, []).append(ms)
            if name in results and results[name] != res:
                raise RuntimeError(f"non-deterministic result for {name}: {results[name]} vs {res}")
            results[name] = res
    return times, results

tin_t, tin_r = run_many(tin_bin)
tin_n_t, tin_n_r = run_many(tin_noovf_bin)
rs2_t, rs2_r = run_many(rs_o2_bin)
rs3_t, rs3_r = run_many(rs_o3_bin)

rows = [
    ("collatz_2m", "collatz_2m", "collatz_2m"),
    ("fib_40", "fib_40", "fib_40"),
    ("sieve_50m", "sieve_50m", "sieve_50m"),
    ("vec_sort_4m", "vec_sort_4m", "vec_sort_4m"),
    ("hashmap_2m (vs Rust SipHash)", "hashmap_2m", "hashmap_2m_sip"),
    ("hashmap_2m (vs Rust MixHash)", "hashmap_2m", "hashmap_2m_mix"),
]

for label, tin_k, rs_k in rows:
    assert tin_r[tin_k] == tin_n_r[tin_k] == rs2_r[rs_k] == rs3_r[rs_k], (
        f"checksum mismatch for {label}: tin={tin_r[tin_k]} noovf={tin_n_r[tin_k]} rs2={rs2_r[rs_k]} rs3={rs3_r[rs_k]}"
    )

print(f"\nMedian of {runs} runs (all checksums verified identical):\n")
header = f"{'Benchmark':<30} {'Tin (-O2)':>11} {'Tin (no-ovf)':>13} {'Rust (-O2)':>11} {'Rust (-O3)':>11} {'NoOvf/R(-O2)':>13}"
print(header)
print("-" * len(header))
for label, tin_k, rs_k in rows:
    tm = statistics.median(tin_t[tin_k])
    tn = statistics.median(tin_n_t[tin_k])
    r2 = statistics.median(rs2_t[rs_k])
    r3 = statistics.median(rs3_t[rs_k])
    ratio = tn / r2 if r2 > 0 else float("inf")
    print(f"{label:<30} {tm:>8.1f} ms {tn:>10.1f} ms {r2:>8.1f} ms {r3:>8.1f} ms {ratio:>12.2f}x")
PY
