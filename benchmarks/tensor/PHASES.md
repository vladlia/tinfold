# Packed products and fusion on M5 Max

These historical measurements precede native packed execution. See [the before/after measurements](NATIVE.md) for the current kernels.

Use [ordinary FP32 dispatch](../../docs/TENSOR-EXECUTION.md#current-implementation) for square products on this machine. Use the [packed API](../../examples/tensor_packed.tin) when storage or repeated single-row inference matters and the chosen quantization is acceptable. Use [explicit fusion](../../examples/tensor_fusion.tin) for a chain whose intermediate arrays have no other consumers.

## Method

From the worktree root with the release compiler built, run

```sh
python3 benchmarks/tensor/phases.py > build/phases.csv
python3 benchmarks/tensor/check_exp.py
```

The [compiled Tinfold harness](phases.tin) times batches with the monotonic millisecond clock. Each number is the median of seven fresh process batch means, in microseconds per operation. [Raw results](results/phases.csv) include counts and checksums. Millisecond quantization affects short batches. This is an unrestricted run with compiler defaults and `--release`. The data consists of ones for an exact representable reference. These timings do not estimate model accuracy. No automatic conversion to reduced precision occurs.

## Matrix products

| M × K × N | Encode RHS to FP8 | Reuse FP8 | Scratch FP32 | Automatic FP32 |
|---|---:|---:|---:|---:|
| 64 × 64 × 64 | 4.15 | 42.97 | 62.50 | 0.79 |
| 127 × 129 × 131 | 18.75 | 400 | 550 | 6.25 |
| 1 × 1024 × 1024 | 1,152 | 250 | 875 | 1,125 |
| 256 × 256 × 256 | 78.13 | 2,750 | 4,000 | 35.16 |

Encoding includes temporary arena lifetime and sampling a packed byte. Reuse excludes encoding. The two explicit paths use 16 × 32 output tiles and depth panels of 64. Scratch includes allocating, refilling and releasing the right panel (8,192 bytes per product). Ordinary dispatch uses the existing native selector. It can choose SME2 on these square sizes. Packed execution currently uses checked CPU loops. The release assembly includes vector FMA in the inlined product code.

In the single-row case, the right matrix shrinks from 4 MiB to 1 MiB. Adding the measured encoding cost to one use yields approximately 1,402 µs against 1,125 µs for ordinary FP32. Two uses amortize packing on this workload. For 256², repeated FP8 execution takes about 78 times as long as ordinary FP32. A reduced storage footprint alone is insufficient reason to switch execution automatically.

## Fusion and row kernels

| Operation | Materialized | Fused or row kernel | Speedup |
|---|---:|---:|---:|
| Scale, add, ReLU on 1,048,576 values | 920 | 260 | 3.54× |
| Softmax on 1024 × 1024 | 4,250 | 3,875 | 1.10× |

The pointwise chain uses one fresh output instead of three arrays, saving 8 MiB of intermediate storage per iteration. The [allocation fixture](../../evals/mainline/tensor/fusion_alloc.tin) verifies a single output allocation with failure injection enabled. Softmax uses the output itself for its exponential pass. Its batch times overlap the materialized range, so the modest median improvement needs further sampling. [Normalization tests](../../evals/mainline/tensor/normalize.tin) compare the ordered passes with separate tensor expressions. The FP32 exponential sweep observed at most one ULP across 197,633 samples.
