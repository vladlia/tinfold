"""Render the attention results checked into results/."""
from collections import defaultdict
import csv
from statistics import median

from attention import HERE, MODELS, POLICIES

HEADER = """# Causal grouped attention on Apple M5

Measured on a 10-core Apple M5 running macOS 27.0.1. Thermal state was not recorded.
The [378 fresh processes](results/attention.csv) cover all seven tensor
policies. Each process allocates the full layer count at the tested capacity
and rotates through the caches for one token, one layer per call. The table
reports one layer, including the library call and synchronization. These
are synthetic FP32 attention results. They exclude projection, rotation,
cache append, loading a model and sampling tokens.

| Model | Layers | Query heads | KV heads | Width | Maximum positions | Full cache | Decode score scratch |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| SmolLM2 | 30 | 9 | 3 | 64 | 8,192 | 360 MiB | 288 KiB |
| TinyMoE | 10 | 8 | 4 | 48 | 1,024 | 15 MiB | 32 KiB |
| NanoWhale | 8 | 8 | 1 | 96 | 2,048 | 6 MiB | 64 KiB |

Before uses the library at 74c86579. Per KV head it transposes the small
query group, computes K × Qᵀ with a strided matrix view, applies ordered
shifted softmax and computes probabilities × V. Both versions preallocate
scratch and use the same position-major cache. NanoWhale shares K and V.
After calls grouped attention once. Before and after both validate every
output against ordered FP32 FMA and the standard exp approximation. All
layers have identical deterministic contents at different addresses.

Init includes allocation, synthetic cache and query initialization and
workspace setup. An untimed scalar reference reads the first layer before
the first call. First includes lazy backend setup. Repeat is the median
of the next 15 calls, and p95 uses the nearest rank (the maximum of 15).
Each cell is the median of three processes with alternating build order.
Peak is the process RSS high-water mark. Retained is RSS after workload
scope exit, including allocator pages and runtime pools. The CSV also
reports RSS after init, first and repeated execution. RSS excludes any
device storage not charged to the process. Small deltas can reflect noise.

The test binaries use a private monotonic nanosecond clock and defer
backend trace printing until process exit. Release sizes exclude probes
and debug bundles. The after binary includes the attention kernels and
offline Metal shaders. Scalar masks to scalar. Vector denies GPU and SME2.
CPU denies GPU. The no_sme policy denies SME2. Auto allows all. The last
two policies force SME2 or GPU. Paths identify actual completed backends.
Metal includes host normalization and staging. Automatic attention stays
on CPU for these workloads. Time and RSS pairs read before → after.
"""


def load():
    results = defaultdict(list)
    sizes = defaultdict(set)
    with (HERE/"results/attention.csv").open() as f:
        for r in csv.DictReader(f):
            key = r["model"], int(r["positions"]), r["policy"], r["version"]
            results[key].append(r)
            sizes[r["version"]].add(int(r["binary_bytes"]))
    assert len(results) == 126
    assert all(len(v)==3 and {r["trial"] for r in v}=={"0","1","2"} for v in results.values())
    assert all(len(v)==1 for v in sizes.values())
    return results, [sizes[v].pop() for v in ("before","after")]


def line(model,n,policy,results):
    pair = [results[model,n,policy,v] for v in ("before","after")]
    def numbers(key):
        scale = 2**20 if key.endswith("rss") else 1e6
        return [median(int(r[key]) for r in group)/scale for group in pair]
    def show(key):
        digits = 1 if key.endswith("rss") else 3
        return " → ".join(f"{x:.{digits}f}" for x in numbers(key))
    paths = " → ".join("/".join(sorted({r["paths"] for r in g})) for g in pair)
    before,after = numbers("p50_ns")
    cells = [str(n),policy,paths,show("init_ns"),show("first_ns"),show("p50_ns"),
             f"{before/after:.2f}×",show("p95_ns"),show("peak_rss"),show("retained_rss")]
    return "| " + " | ".join(cells) + " |"


def render():
    results,(a,b) = load()
    lines = [HEADER,f"Release sizes are {a:,} → {b:,} bytes ({b-a:+,}, {b/a-1:+.1%})."]
    for model,dims in MODELS.items():
        lines += [f"\n## {model}\n",
                  "| Tokens | Policy | Paths | Init ms | First ms | Repeat ms | Speedup | p95 ms | Peak MiB | Retained MiB |",
                  "| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"]
        for n in (128,dims[4]//2,dims[4]):
            lines.extend(line(model,n,policy,results) for policy in POLICIES)
    lines += ["""
## Interpreting the comparison

For SmolLM2 and TinyMoE the baseline selector used scalar kernels for
narrow products, so the automatic ratios include a change of backend.
Compare forced SME2 to isolate that effect. Forced Metal includes staging,
a host round trip for normalization and two submissions for each pair of
query rows. Initialization includes synthetic data generation. The after
executable includes new CPU code and embedded shaders. Attention shares
the chain compilation flag, so programs using that family can also pay
for the extra code.

The [policy probe](attention_policy.py) compares all 16 completed paths
using environment masks and runtime configuration for each model at 128
positions. All 21 pairs matched. Separate chunk evals cover causal offsets,
odd tails and prefix equivalence on scalar, vector, SME2 and Metal.

## Full-context chunks

The [chunk sweep](results/attention-chunks.csv) exercises the native
contiguous path, ending each chunk at the maximum context. A separate
materialized causal score matrix provides an ordered reference. It shares
the shifted-exp routine with the kernel. The main benchmark above also
checks against Tinfold softmax. The table reports automatic selection,
with all forced backends in the CSV. Each result is the median of five
warm calls, each checked bitwise. Scratch counts caller score storage only,
excluding output, stack tiles, the validation oracle and Metal staging.
Throughput is query rows per second for one layer.

| Model | Rows | Backend | Score KiB | µs per chunk | Rows/s |
| --- | ---: | --- | ---: | ---: | ---: |"""]
    with (HERE/"results/attention-chunks.csv").open() as f:
        for r in csv.DictReader(f):
            if r["policy"] == "auto":
                lines.append(f'| {r["model"]} | {r["rows"]} | {r["backend"]} | '
                             f'{int(r["score_bytes"])//1024} | {r["median_us"]} | {r["rows_per_second"]} |')
    lines += ["""
## Strided views and explicit prefixes

The [public API run](results/attention-views.csv) uses padded input and
output views and three prefixes in the order N, N−2, N−1 at full capacity.
Every output of each call is compared to a materialized Tinfold reference.
Scratch here includes staging for atomic output, one score row per head
and the prefix table. The seven policies use the same instrumented release
compiler as the main comparison. Each row is a fresh process. Median time
covers 15 calls after first use.

| Model | Policy | Scratch bytes | First µs | Repeat µs | Rows/s |
| --- | --- | ---: | ---: | ---: | ---: |"""]
    with (HERE/"results/attention-views.csv").open() as f:
        for r in csv.DictReader(f):
            lines.append(f'| {r["model"]} | {r["policy"]} | {r["scratch_bytes"]} | '
                         f'{r["first_us"]} | {r["median_us"]} | {r["rows_per_second"]} |')
    lines += ["""
## Online softmax experiment

Separate scalar microbenchmark with random finite inputs, nine calls per
method, alternating order. Online rescales the running numerator and sum
whenever the maximum changes, then divides once. It removes the score
row but changes rounding. The public API keeps ordered softmax. Changed
counts compare output features, not tokens or routing decisions. Those
require a full decoder. See [raw results](results/attention-online.csv).

| Model | Positions | Ordered µs | Online µs | Changed features | Max absolute difference |
| --- | ---: | ---: | ---: | ---: | ---: |"""]
    with (HERE/"results/attention-online.csv").open() as f:
        for r in csv.DictReader(f):
            model = r["model"]
            lines.append(f'| {model} | {r["positions"]} | {r["ordered_us"]} | {r["online_us"]} | '
                         f'{r["changed"]}/{r["elements"]} | {r["max_abs_error"]} |')
    lines += ["""
## Reproduce

Use the same release compiler from main at 74c86579 for both versions
in build/tinfold. Run from the worktree root with the Metal toolchain.

```sh
mkdir -p build/attention-base
git archive 74c86579 lib | tar -x -C build/attention-base
python3 benchmarks/tensor/attention.py before
python3 benchmarks/tensor/attention.py after
python3 benchmarks/tensor/attention.py run
python3 benchmarks/tensor/attention_policy.py
cp build/attention.csv benchmarks/tensor/results/attention.csv
python3 benchmarks/tensor/attention_extra.py
python3 benchmarks/tensor/attention_report.py
```"""]
    (HERE/"ATTENTION.md").write_text("\n".join(lines)+"\n")


if __name__ == "__main__":
    render()
