"""Render the two seven-policy sweeps. Run after sparse.py run and embedding."""
import csv
from pathlib import Path
from statistics import median

HERE = Path(__file__).parent
METRICS = ("init_ns","first_ns","repeat_ns","peak_rss","retained_rss")
UNITS = (1e6,1e3,1e3,2**20,2**20)


def render(name, labels):
    cases = {}
    sizes = {}
    with (HERE/"results"/(name+".csv")).open() as f:
        for row in csv.DictReader(f):
            key = tuple(row[k] for k in ("model","m","skew","policy"))
            label = row["version"]
            sizes[label] = int(row["binary_bytes"])
            cases.setdefault(key,{}).setdefault(label,[]).append(row)
    lines = [f"Release bytes for {labels[0]} → {labels[1]} were "
             f"{sizes[labels[0]]:,} → {sizes[labels[1]]:,}. [Process data](results/{name}.csv)"]
    for (model,m,skew,policy), results in cases.items():
        if policy == "scalar":
            route = "" if name == "embedding" or m == "1" else (" skewed" if skew=="1" else " balanced")
            lines.extend(["",f"### {model} · {m} token{'s' if m!='1' else ''}{route}","",
                          "| Policy | Path | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |",
                          "| --- | --- | ---: | ---: | ---: | ---: | ---: |"])
        assert all(len(results[label])==3 for label in labels)
        paths = ["/".join(sorted({row["path"] for row in results[label]})) for label in labels]
        cells = [policy, " → ".join(dict.fromkeys(paths))]
        for metric,unit in zip(METRICS,UNITS):
            values = [median(int(r[metric]) for r in results[label])/unit for label in labels]
            cells.append(" → ".join(f"{val:.3f}" if unit!=2**20 else f"{val:.1f}" for val in values))
        lines.append("| "+" | ".join(cells)+" |")
    return "\n".join(lines)


def dispatch():
    groups = {}
    with (HERE/"results/sparse-dispatch.csv").open() as f:
        for r in csv.DictReader(f):
            key = tuple(r[k] for k in ("m","k","n","experts","skew"))
            groups.setdefault(key,{}).setdefault(r["version"],{})[r["trial"]] = r
    lines = ["## Isolating the grouped dispatch change", "",
             "Both variants run the grouped API under automatic selection. The control",
             "disables only the short-bucket heuristic. Five paired runs alternate order.",
             "The two-expert cases give both experts exactly M rows. Wins count pairs",
             "with a lower median repeat time. [Raw trials](results/sparse-dispatch.csv)", "",
             "| M | K × N | Experts | Skew | Path | Repeat µs | Wins |",
             "| ---: | --- | ---: | --- | --- | ---: | ---: |"]
    for (m,k,n,e,skew),data in groups.items():
        paths, times = [], []
        for variant in ("control","after"):
            trials = data[variant]
            paths.append("/".join(sorted({r["path"] for r in trials.values()})))
            times.append([int(trials[str(i)]["repeat_ns"])/1000 for i in range(5)])
        a,b = times
        path = " → ".join(dict.fromkeys(paths))
        wins = sum(y<x for x,y in zip(a,b))
        lines.append(f"| {m} | {k} × {n} | {e} | {skew} | {path} | {median(a):.2f} → {median(b):.2f} | {wins}/5 |")
    return "\n".join(lines)


def loading():
    lines = ["### Automatic policy during embedding initialization", "",
             "Setup includes optional expansion. Live RSS is sampled after the last lookup.", "",
             "| Tokens | Variant | Read ms | Decode ms | Pack ms | Setup ms | Live MiB |",
             "| ---: | --- | ---: | ---: | ---: | ---: | ---: |"]
    with (HERE/"results/embedding.csv").open() as f:
        rows = [r for r in csv.DictReader(f) if r["policy"]=="auto"]
    for m in ("1","16"):
        for version in ("copy","packed"):
            group = [r for r in rows if r["m"]==m and r["version"]==version]
            parts = ("read_ns","decode_ns","pack_ns")
            times = [median(int(r[key]) for r in group)/1e6 for key in parts]
            times.append(median(int(r["init_ns"])-sum(int(r[key]) for key in parts) for r in group)/1e6)
            live = median(int(r["repeat_rss"]) for r in group)/2**20
            cells = [m,version,*(f"{t:.3f}" for t in times),f"{live:.1f}"]
            lines.append("| "+" | ".join(cells)+" |")
    return "\n".join(lines)


intro = """# Sparse tensor measurements on Apple M5

The main comparisons show medians across three fresh release processes per variant.
The run alternates order across trials. First covers one invocation and
repeat takes the median of the next 15. The private runtime samples process
RSS after initialization, first use, repeats and workload scope exit. Peak
is the process high-water mark. Retained pages can include allocator pools.
The raw CSV reports live RSS after repeats separately from retained RSS.
The probe defers backend trace output until exit. Binary sizes exclude
probes. The inputs are synthetic. Tokenization, full checkpoint mapping,
first logits and end-to-end decoding require a decoder and are excluded.

## Routed projections

Individual calls → grouped API. Both measure top-two selection, bucketing,
gather, one FP32 projection per active expert and ordered weighted scatter
with weights 0.75 and 0.25. The individual path reuses a single scratch
matrix, the grouped path holds all contributions in disjoint row ranges.
Initialization creates and packs every weight. All outputs are checked
outside the timer. TinyMoE uses eight 384 × 768 projections and NanoWhale
uses four 320 × 640 projections. These are single routed projections.
The remaining MLP operations and shared expert are excluded. Balanced
routing visits each pair equally. Skew sends 14 tokens to the first pair
and two to the last pair. The one-token case uses only the first pair.

The grouped call schedules one bucket at a time with the same worker
budget as individual products. Each bucket stores directly into its own
output rows. Forced GPU still submits individual products. Automatic
selection favors SME2 for FP32 buckets below 16 rows with 256 or more input and
output features, at most 1,048,576 weights and either at least two rows
or at least 262,144 weights. This heuristic was tuned on the two routed
shapes and has not been validated on other processors.

The automatic 16-token gains mainly reflect the change from vector to
SME2. Compare the forced SME2 rows to isolate scheduling overhead. The
single-token NanoWhale case keeps the same path. Timings include
host scheduling noise. Small changes on the same backend are inconclusive.
"""
embedding = """## Tied SmolLM2 embedding

Retained FP32 copy → direct BF16 packed lookup. Both pack a 49,152 × 576
synthetic BF16 table. Init includes a file read, little-endian decoding,
packing, optional expansion and buffer setup. The OS may cache the file.
Raw bytes and decoded words contribute to RSS in both processes. The copy variant also expands all rows
to FP32 during initialization. Both keep the original BF16 words live for
bitwise verification. Lookup IDs vary between calls. Both are host indexing
operations under every policy. Avoiding the copy saves 108 MiB of storage.
The row-major copy gives faster lookups at the cost of the additional
initialization and memory.
"""
run = """## Reproduction

Use a release compiler from 148699ef at build/tinfold and run from the root
with the Metal toolchain. The policy check compares every dispatched backend
in the six routed cases with the corresponding programmatic setting.

```sh
mkdir -p build/sparse-base
git archive 148699ef lib | tar -x -C build/sparse-base
for variant in before after control copy packed run embedding policies boundaries
do
    python3 benchmarks/tensor/sparse.py "$variant"
done
python3 benchmarks/tensor/sparse_report.py
```
"""
(HERE/"SPARSE.md").write_text("\n\n".join([intro.rstrip(),render("sparse",("before","after")),
    dispatch(),embedding.rstrip(),render("embedding",("copy","packed")),loading(),run]))
