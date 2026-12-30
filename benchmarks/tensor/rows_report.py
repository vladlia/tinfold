"""Render timings from rows.py. Transfer counts follow the encoder layouts."""
from collections import defaultdict
import csv
from pathlib import Path
from statistics import median

from rows import FUSION, attention

HERE = Path(__file__).parent
TEXT = """# Decoder rows and resident attention on Apple M5

Each table uses three fresh processes per case and alternates variant order.
Initialization covers allocation and input setup, including any upload.
First is the first synchronous call. Repeat is the median of the next
15 calls. Each cell takes the median across processes. Timings use a
private nanosecond clock with backend logging deferred to process exit.
Peak is the process RSS high-water mark. Retained is RSS after workload
scope exit, including allocator pages and runtime pools. Device storage
outside process RSS is excluded. Release sizes omit timing probes.

The measurements compare 86459597 with the implementation at 2eedd19a. Inputs use actual model dimensions
with synthetic values. No checkpoint, projection, sampling or tokenizer is
timed. Single-token measurements include scheduler noise. The results are
local to one machine.

At full prompt length automatic batching reduced the combined repeated
row time by 7.3× to 11.7× and raised peak RSS by about 4.4 MiB. For
one-token attention, resident Metal reduced repeated latency under a
forced GPU policy on all three models. Automatic SME2 remained faster.
SmolLM2 paid much of its first-use cost during resident initialization.
On TinyMoE at 1,024 tokens the two-pass single submission beat the fused
kernel, although both beat separate submissions. Fusion saves one
intermediate allocation and remains the only shipping GPU SwiGLU path.

## Prompt rows

Loop → batch. Both produce four independent output buffers. Each token
uses hidden-width RMSNorm and softmax, one head of split-half RoPE and
one FFN-width SwiGLU. The model widths (hidden, head, rotated, FFN) are
SmolLM2 (576, 64, 64, 1536), TinyMoE (384, 48, 48, 768) and NanoWhale
(320, 96, last 32, 640). The loop copies single-row scratch into outputs.
The batch reads strided views and writes each result directly. All four
final buffers are checked against the single-row APIs outside the timer.

The original loop is host code under every policy. CPU batch calls share
host arithmetic and parallelize independent rows above the size threshold.
The scalar policy disables this parallelism. The SME2 policy uses the host
row implementation. Matrix instructions apply to attention. Forced Metal
stages host views and waits once per operation. Automatic dispatch stays
on CPU. Large batches gained the most. Small batches pay validation and
runtime call overhead.
"""

ATTENTION = """## One-token attention at maximum context

Staged → resident. Both include the final host-visible result and compare
every feature to ordered scalar FP32 on every invocation. One layer is
reused throughout. The resident harness also retains its source cache for
the reference calculation. This intentionally counts both copies in RSS.
On SmolLM2 a large resident allocation can initialize Metal during setup
even when automatic attention runs on SME2.

Forced Metal previously staged Q and the whole visible cache on each call,
normalized on the host and waited twice. Resident Metal uses one submission
and one wait. The GPU computes normalization and publishes the staged result
only if the range checks pass. The table counts logical FP32 host transfer
bytes per call, including readback, excluding the initial upload and the
four-byte status word and in-place score normalization. Hardware memory
traffic is not measured.

| Model | Staged bytes | Resident bytes |
| --- | ---: | ---: |"""


def transfers():
    lines=[]
    for model,(_,heads,kv,w,n,shared) in attention.MODELS.items():
        output=4*heads*w
        lines.append(f"| {model} | {2*output+4*n*kv*w*(2-shared):,} | {output:,} |")
    return "\n".join(lines)


FUSION_TEXT = """## Resident SwiGLU

Separate → together → fused under forced GPU. The private comparison
builds use two kernels for SiLU and multiplication. Separate submits
and waits twice. Together encodes both in a single submission and waits
once. Fused computes both in one kernel with one submission and one wait.
Each uses the same guarded publication pass. The fused path removes one
FP32 intermediate write and read, or eight logical bytes per element.
At maximum prompt length this saves 96 MiB, 6 MiB and 10 MiB per call
respectively. Each uses the same resident matrix for both inputs and
checks a single final download outside the timed loop. The CPU policies
all execute the same fused host function, so each is measured once per
trial. The split implementations exist only in private benchmark builds.
"""


def table(name):
    cases=defaultdict(lambda:defaultdict(list))
    sizes={}
    with (HERE/"results"/f"rows-{name}.csv").open() as f:
        for row in csv.DictReader(f):
            cases[row["model"],row["rows"],row["policy"]][row["version"]].append(row)
            sizes[row["version"]]=int(row["binary_bytes"])
    versions=FUSION if name=="fusion" else tuple(sizes)
    size=" → ".join(f"{v} {sizes[v]:,}" for v in versions)
    lines=[f"Release bytes were {size}. [Process data](results/rows-{name}.csv)"]
    for (model,m,policy),groups in cases.items():
        if policy=="scalar":
            unit="positions" if name=="attention" else ("token" if m=="1" else "tokens")
            lines.extend(["",f"### {model} · {m} {unit}","",
                          "| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |",
                          "| --- | ---: | ---: | ---: | ---: | ---: |"])
        cells=[policy]
        for key,scale in (("init_ns",1e6),("first_ns",1e3),("repeat_ns",1e3),
                          ("peak_rss",2**20),("retained_rss",2**20)):
            parts=[]
            for version in versions:
                if name=="fusion" and policy!="gpu" and version!="fused":
                    continue
                records=groups[version]
                assert len(records)==3
                metric=median(int(r[key]) for r in records)/scale
                parts.append(f"{metric:.1f}" if scale==2**20 else f"{metric:.3f}")
            cells.append(" → ".join(parts))
        lines.append("| "+" | ".join(cells)+" |")
    if name=="fusion":
        lines.extend(fusion_ranges(cases))
    return "\n".join(lines)


def fusion_ranges(cases):
    lines=["", "### Forced GPU repeat ranges", "",
           "Each cell spans the three process medians in µs. The ranges overlap",
           "for TinyMoE at 1,024 tokens. Fusion also had a higher median than",
           "one submission with two kernels for SmolLM2 at 128 tokens.",
           "The intermediate traffic savings hold across shapes, while latency varies.",
           "", "| Model | Tokens | Separate | Together | Fused |",
           "| --- | ---: | ---: | ---: | ---: |"]
    for (model,m,policy),groups in cases.items():
        if policy!="gpu":
            continue
        cells=[model,m]
        for version in FUSION:
            samples=[int(r["repeat_ns"])/1000 for r in groups[version]]
            cells.append(f"{min(samples):.1f}–{max(samples):.1f}")
        lines.append("| "+" | ".join(cells)+" |")
    return lines


REPRO = """## Reproduce

Run with the release compiler at build/tinfold and the offline Metal toolchain.
The policy checks use maximum context for attention and 128 rows for the
other operations. They compare backend traces and verify outputs under
environment masks and programmatic configuration. Binding traces include
the number of host row partitions scheduled for each call.

```sh
mkdir -p build/rows-base
git archive 86459597 lib | tar -x -C build/rows-base
for variant in loop batch staged resident separate together fused
do
    python3 benchmarks/tensor/rows.py "$variant"
done
for kind in batch attention fusion
do
    python3 benchmarks/tensor/rows.py run "$kind"
done
python3 benchmarks/tensor/rows_policy.py
python3 benchmarks/tensor/rows_report.py
```
"""

(HERE/"ROWS.md").write_text("\n\n".join([TEXT.rstrip(),table("batch"),ATTENTION+"\n"+transfers(),
    table("attention"),FUSION_TEXT.rstrip(),table("fusion"),REPRO]))
