"""Render the three-trial, per-shape projection results."""
import csv
from collections import defaultdict
from statistics import median
from math import ceil

from decode import HERE, SHAPES, POLICIES

HEADER = """# Decoder projections on Apple M5

Measured on macOS 27.0.1 with 10 logical CPUs. Thermal state was not recorded.
The [raw samples](results/projections.csv) cover 22 distinct K × N shapes,
two row counts, seven policies, two builds and three fresh processes per
combination. Each process computes an ordered FP32 FMA reference before timing and
checks every output of every call outside the timer. Synthetic weights match checkpoint
dimensions and storage (SmolLM2 BF16, TinyMoE and NanoWhale FP32).
These are isolated products. They exclude checkpoint I/O and decoder work.

The baseline packs [N,K] once with pack_lhs and borrows those blocks as
a [K,N] RHS. SmolLM2 previously needed a conversion.
The baseline here explicitly widens the BF16 source into a temporary FP32
matrix before packing. Its peak includes that temporary, which a custom
streaming loader could avoid. The new version packs BF16 words directly.
FP32 uses projection. Both use the short vector kernel when eligible in
the new build.
Both execute the same ordinary tensor product into caller-owned output.
The source matrix is materialized before timing. Init covers packing,
input generation and output allocation. First includes lazy dispatch and
backend setup. Repeat is the median of the last five of 16 calls.
The table takes medians over three processes with alternating build order.
Timers use the private monotonic nanosecond probe. Backend tracing is on
in both timed builds and can dominate tiny calls. Uninstrumented release
sizes exclude debug bundles. RSS is process-wide, includes source data,
and can retain allocator pages after scope exit. It excludes any device
memory that the OS does not count as resident. Peak is the process high
water mark. Raw samples also include RSS after init, first and repeat.

Reproduce on macOS with the Metal toolchain. Use a release compiler built
from fd007133 at build/tinfold. Both builds use this compiler.

```sh
mkdir -p build/decode-before
git archive fd007133 lib | tar -x -C build/decode-before
cp build/tinfold build/decode-before/
python3 benchmarks/tensor/decode.py before
python3 benchmarks/tensor/decode.py after
python3 benchmarks/tensor/decode.py 3
cp build/projections.csv benchmarks/tensor/results/projections.csv
python3 benchmarks/tensor/decode_report.py
```

The [single-thread FP32 layout sweep](results/layouts.csv) independently
compares direct checkpoint rows, depth-major groups and panel-major unroll
factors 1–4. Init includes allocation and rearrangement. Extra bytes exclude
the source and activations. Repeat is the median of nine calls after first
use. All outputs must match an ordered scalar FMA oracle bit for bit.
The sweep uses a single CPU thread and excludes runtime dispatch.
Vocabulary rows also include a greedy U4 variant that keeps only the best
score and token. Strict greater-than selects the earliest maximum for ties.
Each winner is checked against the materialized reference logits.

The [scheduler sweep](results/projection_sweep.csv) validates production
kernels bitwise against ordered scalar FP32 before collecting 11 samples.
It reports median and nearest-rank p95 including scheduling. A zero cap
uses auto. Positive caps force vector execution up to the number of jobs
allowed by the scheduler. Stripe jobs count subdivisions, not OS threads.
Logical GB/s counts the packed weights once and useful GFLOP/s counts
two operations per multiply-add. These are estimates, not hardware counters.
Layer projections include M = 1, 2, 4, 8, 16, 64, 128 and 256. Vocabulary
projections use one row. Run `python3 benchmarks/tensor/projection_sweep.py`
from the repository root to regenerate the CSV.

```sh
clang++ -O3 -std=c++17 benchmarks/tensor/layouts.cpp -o build/layouts
PYTHONPATH=benchmarks/tensor python3 -c 'from decode import SHAPES; [print(k,n) for shapes in SHAPES.values() for k,n in shapes]' | build/layouts >benchmarks/tensor/results/layouts.csv
```

All pairs read before → after. Speedup divides baseline repeat by new
repeat. Values near one vary with scheduling, thermal state and cache
state. Scalar, SME2 and GPU gained BF16 decoding. Their FP32 paths are unchanged.
Vector denies GPU and SME, CPU denies GPU, no_sme denies SME2, and
auto allows all detected capabilities. Mixed backend cells show first→last
routes for the baseline vs the new implementation across trials.
"""


def layout_summary():
    by_shape = defaultdict(list)
    with (HERE/"results/layouts.csv").open() as f:
        for r in csv.DictReader(f):
            if r["layout"] != "greedy":
                by_shape[int(r["k"]),int(r["n"])].append(r)
    assert set(by_shape) == {shape for shapes in SHAPES.values() for shape in shapes}
    lines = ["", "## Single-thread layout comparison", "",
             "Times are µs. Break-even divides packing time by the per-call saving",
             "over direct checkpoint access, rounded up. A dash means no saving.",
             "This isolated sweep compares layout effects without multicore jobs.",
             "", "| K × N | Direct | Depth | Panel U1 | U2 | U3 | U4 | Fastest | Break-even calls |",
             "| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | ---: |"]
    for (k,n), rows in by_shape.items():
        assert [r["layout"] for r in rows] == ["checkpoint", "depth"] + ["panel"]*4
        times = [float(r["repeat_us"]) for r in rows]
        best = times.index(min(times))
        name = ["direct", "depth", "U1", "U2", "U3", "U4"][best]
        saving = times[0]-times[best]
        calls = str(ceil(float(rows[best]["init_us"])/saving)) if saving > 0 else "—"
        cells = [f"{k} × {n}", *(f"{v:.2f}" for v in times), name, calls]
        lines.append("| " + " | ".join(cells) + " |")
    return lines


def product_row(k, n, policy, pair):
    assert all({r["trial"] for r in rows} == {"0","1","2"} for rows in pair)
    paths = {r[path] for rows in pair for r in rows for path in ("first_path","last_path")}
    def route(r):
        first,last = r["first_path"],r["last_path"]
        return first if first == last else first+"→"+last
    path = paths.pop() if len(paths) == 1 else " vs ".join(
        ", ".join(sorted({route(r) for r in rows})) for rows in pair)
    def values(field):
        scale = 1024**2 if field.endswith("rss") else 1000
        return [median(int(r[field]) for r in rows)/scale for rows in pair]
    def show(field):
        return " → ".join(f"{x:.1f}" for x in values(field))
    old,new = values("repeat_ns")
    ratio = f"{old/new:.2f}×" if new else "—"
    cells = [f"{k} × {n}",policy,path,show("init_ns"),show("first_ns"),
             show("repeat_ns"),ratio,show("peak_rss"),show("retained_rss")]
    return "| " + " | ".join(cells) + " |"


def load_results():
    data = defaultdict(list)
    sizes = defaultdict(set)
    with (HERE/"results/projections.csv").open() as f:
        for r in csv.DictReader(f):
            data[(r["model"],int(r["m"]),int(r["k"]),int(r["n"]),r["policy"],r["version"])].append(r)
            sizes[r["model"],r["version"]].add(int(r["binary_bytes"]))
    assert len(data) == 616 and all(len(v) == 3 for v in data.values())
    assert all(len(v) == 1 for v in sizes.values())
    return data, sizes


def render():
    data, sizes = load_results()
    lines = [HEADER, "## Release executable sizes", ""]
    for model in SHAPES:
        a,b = (sizes[model,v].pop() for v in ("before","after"))
        lines.append(f"- {model} {a:,} → {b:,} bytes ({b-a:+,}, {b/a-1:+.1%})")
    for model, shapes in SHAPES.items():
        for m in (1,4):
            lines += [f"\n## {model}, M = {m}\n",
                      "| K × N | Policy | Backend | Init µs | First µs | Repeat µs | Speedup | Peak MiB | Retained MiB |",
                      "| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |"]
            for k,n in shapes:
                for policy in POLICIES:
                    pair = [data[model,m,k,n,policy,v] for v in ("before","after")]
                    lines.append(product_row(k, n, policy, pair))
    lines.extend(layout_summary())
    (HERE/"DECODE.md").write_text("\n".join(lines)+"\n")


if __name__ == "__main__":
    render()
