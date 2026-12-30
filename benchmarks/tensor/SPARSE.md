# Sparse tensor measurements on Apple M5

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

Release bytes for before → after were 192,880 → 192,864. [Process data](results/sparse.csv)

### TinyMoE · 1 token

| Policy | Path | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| scalar | scalar | 2.067 → 2.166 | 455.959 → 436.417 | 271.958 → 272.583 | 18.3 → 18.4 | 18.3 → 18.4 |
| vector | vector | 2.086 → 2.127 | 143.292 → 184.458 | 43.625 → 46.625 | 16.2 → 16.2 | 16.2 → 16.2 |
| cpu | vector → sme2 | 2.082 → 2.076 | 168.708 → 187.708 | 41.292 → 42.750 | 16.2 → 16.1 | 16.2 → 16.1 |
| no_sme | vector | 2.074 → 2.062 | 208.500 → 157.084 | 41.583 → 44.834 | 16.2 → 16.2 | 16.2 → 16.2 |
| auto | vector → sme2 | 2.243 → 2.068 | 164.125 → 126.958 | 41.875 → 36.625 | 16.2 → 16.1 | 16.2 → 16.1 |
| sme2 | sme2 | 2.056 → 2.077 | 131.625 → 151.125 | 44.541 → 36.709 | 16.0 → 16.1 | 16.0 → 16.1 |
| gpu | gpu | 2.111 → 2.083 | 27601.666 → 27835.500 | 896.500 → 792.167 | 23.7 → 23.7 | 23.7 → 23.7 |

### TinyMoE · 16 tokens balanced

| Policy | Path | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| scalar | scalar | 2.104 → 2.064 | 2461.583 → 2462.792 | 2220.708 → 2234.084 | 18.5 → 18.6 | 18.5 → 18.6 |
| vector | vector | 2.062 → 2.087 | 525.833 → 653.333 | 448.917 → 434.333 | 16.4 → 16.5 | 16.4 → 16.5 |
| cpu | vector → sme2 | 2.053 → 2.082 | 549.375 → 343.666 | 447.459 → 192.250 | 16.5 → 16.3 | 16.5 → 16.3 |
| no_sme | vector | 2.033 → 2.046 | 572.333 → 556.125 | 453.334 → 439.417 | 16.4 → 16.5 | 16.4 → 16.5 |
| auto | vector → sme2 | 2.028 → 2.028 | 572.917 → 323.916 | 455.417 → 165.625 | 16.4 → 16.3 | 16.4 → 16.3 |
| sme2 | sme2 | 2.040 → 2.038 | 400.166 → 313.458 | 199.291 → 169.667 | 16.3 → 16.3 | 16.3 → 16.3 |
| gpu | gpu | 2.031 → 2.079 | 28907.208 → 29697.042 | 2119.833 → 2056.666 | 23.9 → 24.0 | 23.9 → 24.0 |

### TinyMoE · 16 tokens skewed

| Policy | Path | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| scalar | scalar | 2.099 → 2.074 | 2051.583 → 2064.625 | 1875.959 → 1880.375 | 18.5 → 18.6 | 18.5 → 18.6 |
| vector | vector | 2.186 → 2.078 | 926.625 → 938.542 | 671.208 → 665.542 | 16.4 → 16.5 | 16.4 → 16.5 |
| cpu | vector → sme2 | 2.100 → 2.154 | 970.083 → 245.166 | 667.209 → 102.166 | 16.4 → 16.3 | 16.4 → 16.3 |
| no_sme | vector | 2.069 → 2.065 | 1050.417 → 932.209 | 702.542 → 671.542 | 16.4 → 16.5 | 16.4 → 16.5 |
| auto | vector → sme2 | 2.111 → 2.159 | 931.750 → 203.875 | 666.000 → 106.917 | 16.4 → 16.3 | 16.4 → 16.3 |
| sme2 | sme2 | 2.073 → 2.086 | 228.458 → 209.833 | 115.208 → 101.791 | 16.2 → 16.3 | 16.2 → 16.3 |
| gpu | gpu | 2.080 → 2.087 | 27316.334 → 26665.417 | 2274.791 → 1350.750 | 24.0 → 24.0 | 24.0 → 24.0 |

### NanoWhale · 1 token

| Policy | Path | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| scalar | scalar | 0.743 → 0.719 | 290.625 → 290.875 | 184.291 → 183.209 | 11.4 → 11.4 | 11.4 → 11.4 |
| vector | vector | 0.720 → 0.721 | 42.500 → 43.083 | 32.542 → 32.750 | 9.8 → 9.8 | 9.8 → 9.8 |
| cpu | vector | 0.706 → 0.719 | 40.292 → 43.291 | 32.625 → 32.666 | 9.8 → 9.8 | 9.8 → 9.8 |
| no_sme | vector | 0.704 → 0.711 | 42.542 → 43.167 | 32.583 → 32.625 | 9.8 → 9.8 | 9.8 → 9.8 |
| auto | vector | 0.690 → 0.724 | 42.000 → 41.625 | 32.667 → 32.833 | 9.8 → 9.8 | 9.8 → 9.8 |
| sme2 | sme2 | 0.697 → 0.701 | 42.917 → 44.291 | 30.000 → 29.625 | 9.8 → 9.8 | 9.8 → 9.8 |
| gpu | gpu | 0.728 → 0.728 | 32049.208 → 25192.417 | 1007.959 → 1008.833 | 17.4 → 17.4 | 17.4 → 17.4 |

### NanoWhale · 16 tokens balanced

| Policy | Path | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| scalar | scalar | 0.757 → 0.747 | 1422.750 → 1441.250 | 1318.000 → 1315.042 | 11.5 → 11.6 | 11.5 → 11.6 |
| vector | vector | 0.758 → 0.790 | 499.042 → 515.416 | 451.042 → 452.334 | 9.9 → 10.0 | 9.9 → 10.0 |
| cpu | vector → sme2 | 0.751 → 0.731 | 498.125 → 113.208 | 450.917 → 84.625 | 10.0 → 10.0 | 10.0 → 10.0 |
| no_sme | vector | 0.771 → 0.765 | 493.917 → 493.958 | 450.458 → 452.292 | 9.9 → 10.0 | 9.9 → 10.0 |
| auto | vector → sme2 | 0.742 → 0.747 | 494.875 → 110.541 | 451.042 → 72.917 | 9.9 → 10.0 | 9.9 → 10.0 |
| sme2 | sme2 | 0.734 → 0.748 | 111.667 → 114.708 | 83.000 → 84.334 | 9.9 → 10.0 | 9.9 → 10.0 |
| gpu | gpu | 0.747 → 0.746 | 26603.042 → 27480.208 | 2117.250 → 1164.167 | 17.5 → 17.6 | 17.5 → 17.6 |

### NanoWhale · 16 tokens skewed

| Policy | Path | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| scalar | scalar | 0.727 → 0.766 | 1413.583 → 1416.958 | 1298.291 → 1299.000 | 11.5 → 11.6 | 11.5 → 11.6 |
| vector | vector | 0.723 → 0.735 | 551.708 → 563.416 | 502.375 → 502.875 | 9.9 → 10.0 | 9.9 → 10.0 |
| cpu | vector → sme2 | 0.737 → 0.709 | 549.250 → 100.917 | 506.750 → 78.333 | 9.9 → 10.0 | 9.9 → 10.0 |
| no_sme | vector | 0.721 → 0.748 | 534.875 → 568.166 | 500.083 → 513.250 | 10.0 → 10.0 | 10.0 → 10.0 |
| auto | vector → sme2 | 0.753 → 0.745 | 560.000 → 107.750 | 503.125 → 87.459 | 9.9 → 10.0 | 9.9 → 10.0 |
| sme2 | sme2 | 0.716 → 0.736 | 105.125 → 103.417 | 84.542 → 86.625 | 9.9 → 10.0 | 9.9 → 10.0 |
| gpu | gpu | 0.792 → 0.750 | 30621.041 → 32545.084 | 1142.750 → 2108.042 | 17.7 → 17.7 | 17.7 → 17.7 |

## Isolating the grouped dispatch change

Both variants run the grouped API under automatic selection. The control
disables only the short-bucket heuristic. Five paired runs alternate order.
The two-expert cases give both experts exactly M rows. Wins count pairs
with a lower median repeat time. [Raw trials](results/sparse-dispatch.csv)

| M | K × N | Experts | Skew | Path | Repeat µs | Wins |
| ---: | --- | ---: | --- | --- | ---: | ---: |
| 1 | 384 × 768 | 8 | 0 | vector → sme2 | 70.54 → 36.75 | 5/5 |
| 16 | 384 × 768 | 8 | 0 | vector → sme2 | 740.71 → 183.83 | 5/5 |
| 16 | 384 × 768 | 8 | 1 | vector → sme2 | 686.54 → 116.83 | 5/5 |
| 1 | 320 × 640 | 4 | 0 | vector | 32.88 → 32.92 | 2/5 |
| 16 | 320 × 640 | 4 | 0 | vector → sme2 | 450.58 → 83.62 | 5/5 |
| 16 | 320 × 640 | 4 | 1 | vector → sme2 | 506.83 → 73.17 | 5/5 |
| 2 | 255 × 512 | 2 | 0 | vector | 53.42 → 57.67 | 3/5 |
| 2 | 256 × 512 | 2 | 0 | vector → sme2 | 65.08 → 21.12 | 5/5 |
| 2 | 512 × 255 | 2 | 0 | vector | 50.96 → 53.00 | 2/5 |
| 2 | 512 × 256 | 2 | 0 | vector → sme2 | 56.58 → 21.00 | 5/5 |
| 1 | 511 × 512 | 2 | 0 | vector | 39.83 → 40.04 | 1/5 |
| 1 | 512 × 512 | 2 | 0 | vector → sme2 | 36.83 → 33.12 | 4/5 |
| 2 | 1024 × 1024 | 2 | 0 | vector → sme2 | 234.71 → 174.29 | 4/5 |
| 2 | 1024 × 1025 | 2 | 0 | vector | 458.25 → 447.29 | 2/5 |
| 15 | 320 × 640 | 2 | 0 | vector → sme2 | 432.46 → 49.62 | 5/5 |
| 16 | 320 × 640 | 2 | 0 | sme2 | 56.50 → 56.92 | 2/5 |

## Tied SmolLM2 embedding

Retained FP32 copy → direct BF16 packed lookup. Both pack a 49,152 × 576
synthetic BF16 table. Init includes a file read, little-endian decoding,
packing, optional expansion and buffer setup. The OS may cache the file.
Raw bytes and decoded words contribute to RSS in both processes. The copy variant also expands all rows
to FP32 during initialization. Both keep the original BF16 words live for
bitwise verification. Lookup IDs vary between calls. Both are host indexing
operations under every policy. Avoiding the copy saves 108 MiB of storage.
The row-major copy gives faster lookups at the cost of the additional
initialization and memory.

Release bytes for copy → packed were 106,288 → 106,240. [Process data](results/embedding.csv)

### SmolLM2 · 1 token

| Policy | Path | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| scalar | host | 128.455 → 58.828 | 0.750 → 6.250 | 0.542 → 3.542 | 271.9 → 163.8 | 271.9 → 163.8 |
| vector | host | 78.576 → 54.891 | 0.959 → 6.167 | 0.542 → 3.708 | 271.8 → 163.8 | 271.8 → 163.8 |
| cpu | host | 80.023 → 53.430 | 0.959 → 6.625 | 0.542 → 3.667 | 271.8 → 163.8 | 271.8 → 163.8 |
| no_sme | host | 71.741 → 58.320 | 0.667 → 33.708 | 0.625 → 3.458 | 271.9 → 163.8 | 271.9 → 163.8 |
| auto | host | 87.204 → 57.060 | 0.667 → 5.959 | 0.625 → 3.459 | 271.9 → 163.8 | 271.9 → 163.8 |
| sme2 | host | 87.550 → 51.519 | 0.583 → 6.333 | 0.583 → 3.458 | 271.8 → 163.8 | 271.8 → 163.8 |
| gpu | host | 67.899 → 51.051 | 0.625 → 6.500 | 0.542 → 3.583 | 271.9 → 163.8 | 271.9 → 163.8 |

### SmolLM2 · 16 tokens

| Policy | Path | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| scalar | host | 88.697 → 49.869 | 8.833 → 58.083 | 7.542 → 42.667 | 271.9 → 163.9 | 271.9 → 163.9 |
| vector | host | 91.690 → 51.531 | 9.500 → 59.542 | 7.708 → 41.709 | 271.9 → 163.9 | 271.9 → 163.9 |
| cpu | host | 88.730 → 53.862 | 10.292 → 64.083 | 7.708 → 47.209 | 271.9 → 163.9 | 271.9 → 163.9 |
| no_sme | host | 87.549 → 54.591 | 10.084 → 59.292 | 8.834 → 44.000 | 271.9 → 163.9 | 271.9 → 163.9 |
| auto | host | 89.399 → 56.825 | 9.750 → 141.166 | 8.084 → 44.584 | 271.9 → 163.9 | 271.9 → 163.9 |
| sme2 | host | 96.715 → 53.798 | 9.625 → 76.042 | 7.792 → 44.125 | 271.9 → 163.9 | 271.9 → 163.9 |
| gpu | host | 86.764 → 56.666 | 10.708 → 58.500 | 9.125 → 41.583 | 271.9 → 163.9 | 271.9 → 163.9 |

### Automatic policy during embedding initialization

Setup includes optional expansion. Live RSS is sampled after the last lookup.

| Tokens | Variant | Read ms | Decode ms | Pack ms | Setup ms | Live MiB |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | copy | 5.508 | 14.746 | 38.302 | 27.800 | 271.9 |
| 1 | packed | 5.590 | 11.500 | 40.119 | 0.013 | 163.8 |
| 16 | copy | 5.735 | 16.034 | 39.625 | 27.797 | 271.9 |
| 16 | packed | 5.589 | 11.253 | 39.842 | 0.024 | 163.9 |

## Reproduction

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
