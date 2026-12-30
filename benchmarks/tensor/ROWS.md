# Decoder rows and resident attention on Apple M5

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

Release bytes were loop 123,312 → batch 225,520. [Process data](results/rows-batch.csv)

### SmolLM2 · 1 token

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.004 → 0.004 | 8.333 → 17.125 | 7.542 → 2.292 | 1.8 → 5.8 | 1.8 → 5.8 |
| vector | 0.004 → 0.004 | 9.209 → 9.000 | 7.000 → 2.292 | 1.8 → 5.8 | 1.8 → 5.8 |
| cpu | 0.004 → 0.004 | 9.083 → 8.583 | 7.250 → 2.416 | 1.8 → 5.8 | 1.8 → 5.8 |
| no_sme | 0.004 → 0.004 | 9.708 → 9.083 | 7.875 → 2.416 | 1.8 → 5.8 | 1.8 → 5.8 |
| auto | 0.004 → 0.004 | 9.000 → 8.375 | 7.875 → 2.500 | 1.8 → 5.8 | 1.8 → 5.8 |
| sme2 | 0.004 → 0.004 | 8.834 → 8.625 | 7.834 → 2.583 | 1.8 → 5.8 | 1.8 → 5.8 |
| gpu | 0.004 → 0.004 | 8.959 → 31232.958 | 7.542 → 1704.083 | 1.8 → 13.5 | 1.8 → 13.5 |

### SmolLM2 · 128 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.182 → 0.187 | 977.042 → 311.500 | 969.500 → 304.250 | 4.0 → 8.0 | 4.0 → 8.0 |
| vector | 0.213 → 0.201 | 971.792 → 280.709 | 969.709 → 167.625 | 4.0 → 8.3 | 4.0 → 8.3 |
| cpu | 0.191 → 0.190 | 971.125 → 236.416 | 970.625 → 200.916 | 4.0 → 8.3 | 4.0 → 8.3 |
| no_sme | 0.199 → 0.199 | 971.167 → 300.625 | 970.667 → 188.375 | 4.0 → 8.4 | 4.0 → 8.4 |
| auto | 0.186 → 0.213 | 969.208 → 285.167 | 971.541 → 184.166 | 4.0 → 8.4 | 4.0 → 8.4 |
| sme2 | 0.218 → 0.224 | 977.167 → 258.500 | 972.000 → 163.833 | 4.0 → 8.3 | 4.0 → 8.3 |
| gpu | 0.190 → 0.188 | 940.959 → 33231.334 | 937.084 → 1457.709 | 4.0 → 18.0 | 4.0 → 18.0 |

### SmolLM2 · 8192 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 38.880 → 11.712 | 70670.708 → 28163.917 | 63693.041 → 20876.417 | 135.9 → 139.9 | 135.2 → 139.9 |
| vector | 19.338 → 15.925 | 76526.000 → 12284.125 | 102456.000 → 7527.667 | 135.9 → 140.3 | 135.1 → 140.3 |
| cpu | 14.193 → 15.427 | 118917.083 → 8022.041 | 107083.458 → 11122.833 | 135.9 → 140.4 | 135.2 → 140.4 |
| no_sme | 14.355 → 18.443 | 91912.542 → 12532.166 | 102092.000 → 9176.792 | 135.9 → 140.3 | 135.1 → 140.3 |
| auto | 21.074 → 17.181 | 108258.666 → 10017.500 | 86253.833 → 9190.417 | 136.0 → 140.4 | 135.2 → 140.4 |
| sme2 | 18.729 → 15.002 | 106926.500 → 8513.459 | 93262.000 → 6740.625 | 136.0 → 140.4 | 135.2 → 140.4 |
| gpu | 16.215 → 16.374 | 93773.541 → 138029.833 | 93329.625 → 27182.916 | 135.9 → 292.6 | 135.1 → 292.0 |

### TinyMoE · 1 token

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.002 → 0.002 | 5.584 → 7.292 | 4.584 → 1.584 | 1.8 → 5.8 | 1.8 → 5.8 |
| vector | 0.003 → 0.002 | 10.750 → 8.250 | 5.000 → 1.584 | 1.8 → 5.8 | 1.8 → 5.8 |
| cpu | 0.002 → 0.003 | 5.459 → 7.959 | 4.625 → 1.625 | 1.8 → 5.8 | 1.8 → 5.8 |
| no_sme | 0.003 → 0.002 | 5.458 → 7.209 | 4.750 → 1.542 | 1.8 → 5.8 | 1.8 → 5.8 |
| auto | 0.002 → 0.002 | 5.667 → 13.500 | 4.792 → 1.625 | 1.8 → 5.8 | 1.8 → 5.8 |
| sme2 | 0.002 → 0.002 | 5.667 → 8.042 | 4.584 → 1.625 | 1.8 → 5.8 | 1.8 → 5.8 |
| gpu | 0.002 → 0.002 | 5.375 → 38216.500 | 4.667 → 2928.875 | 1.8 → 13.7 | 1.8 → 13.7 |

### TinyMoE · 128 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.150 → 0.167 | 790.500 → 342.208 | 928.958 → 211.458 | 3.0 → 7.0 | 3.0 → 7.0 |
| vector | 0.142 → 0.133 | 863.417 → 286.042 | 1056.416 → 166.583 | 3.0 → 7.4 | 3.0 → 7.4 |
| cpu | 0.182 → 0.177 | 963.750 → 269.166 | 1264.917 → 185.250 | 3.0 → 7.4 | 3.0 → 7.4 |
| no_sme | 0.108 → 0.173 | 851.917 → 311.250 | 850.333 → 192.042 | 3.0 → 7.4 | 3.0 → 7.4 |
| auto | 0.142 → 0.145 | 680.125 → 175.000 | 839.209 → 190.458 | 3.0 → 7.5 | 3.0 → 7.5 |
| sme2 | 0.240 → 0.179 | 765.333 → 223.417 | 860.208 → 159.833 | 3.0 → 7.4 | 3.0 → 7.4 |
| gpu | 0.101 → 0.148 | 819.375 → 38517.375 | 748.542 → 3341.916 | 3.0 → 16.0 | 3.0 → 16.0 |

### TinyMoE · 1024 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 1.006 → 0.999 | 6009.458 → 2170.792 | 6329.375 → 2013.792 | 11.1 → 15.0 | 11.1 → 15.0 |
| vector | 1.188 → 0.965 | 6294.167 → 706.125 | 6284.000 → 648.000 | 11.1 → 15.5 | 11.1 → 15.5 |
| cpu | 0.979 → 1.131 | 6472.916 → 746.500 | 6485.917 → 824.792 | 11.1 → 15.5 | 11.1 → 15.5 |
| no_sme | 1.069 → 0.902 | 7498.584 → 849.500 | 6371.875 → 664.542 | 11.1 → 15.5 | 11.1 → 15.5 |
| auto | 0.948 → 1.153 | 5569.292 → 960.750 | 5327.042 → 732.417 | 11.1 → 15.5 | 11.1 → 15.5 |
| sme2 | 1.173 → 1.099 | 7706.916 → 1167.667 | 7134.917 → 654.375 | 11.1 → 15.5 | 11.1 → 15.5 |
| gpu | 1.079 → 1.149 | 6423.958 → 41435.625 | 6321.167 → 4607.875 | 11.1 → 31.9 | 11.1 → 31.9 |

### NanoWhale · 1 token

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.002 → 0.002 | 4.334 → 7.459 | 3.542 → 1.250 | 1.8 → 5.8 | 1.8 → 5.8 |
| vector | 0.001 → 0.002 | 4.625 → 6.458 | 3.583 → 1.250 | 1.8 → 5.8 | 1.8 → 5.8 |
| cpu | 0.002 → 0.002 | 4.625 → 7.166 | 3.625 → 1.250 | 1.8 → 5.8 | 1.8 → 5.8 |
| no_sme | 0.001 → 0.001 | 5.084 → 6.167 | 8.166 → 1.291 | 1.8 → 5.8 | 1.8 → 5.8 |
| auto | 0.001 → 0.002 | 4.250 → 5.833 | 3.542 → 1.291 | 1.8 → 5.8 | 1.8 → 5.8 |
| sme2 | 0.002 → 0.002 | 4.083 → 15.000 | 3.584 → 2.584 | 1.8 → 5.8 | 1.8 → 5.8 |
| gpu | 0.002 → 0.001 | 9.417 → 34446.958 | 3.584 → 1921.792 | 1.8 → 13.7 | 1.8 → 13.7 |

### NanoWhale · 128 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.097 → 0.095 | 540.333 → 160.416 | 588.792 → 162.875 | 2.8 → 6.9 | 2.8 → 6.9 |
| vector | 0.120 → 0.098 | 639.333 → 182.125 | 613.000 → 129.000 | 2.8 → 7.1 | 2.8 → 7.1 |
| cpu | 0.151 → 0.093 | 601.875 → 253.041 | 602.750 → 127.542 | 2.8 → 7.2 | 2.8 → 7.2 |
| no_sme | 0.081 → 0.108 | 584.833 → 206.334 | 579.584 → 121.750 | 2.8 → 7.1 | 2.8 → 7.1 |
| auto | 0.092 → 0.103 | 551.042 → 153.791 | 567.666 → 136.541 | 2.8 → 7.2 | 2.8 → 7.2 |
| sme2 | 0.115 → 0.097 | 678.958 → 165.625 | 621.416 → 138.917 | 2.8 → 7.3 | 2.8 → 7.3 |
| gpu | 0.129 → 0.092 | 496.709 → 32307.709 | 610.084 → 3012.875 | 2.8 → 15.6 | 2.8 → 15.6 |

### NanoWhale · 2048 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 1.946 → 1.853 | 11448.875 → 2944.167 | 11240.333 → 3624.125 | 17.7 → 21.6 | 17.7 → 21.6 |
| vector | 3.191 → 2.061 | 13405.583 → 1108.042 | 13445.417 → 1057.458 | 17.7 → 22.1 | 17.7 → 22.1 |
| cpu | 1.612 → 1.854 | 11762.458 → 1232.375 | 12084.000 → 1343.500 | 17.7 → 22.1 | 17.7 → 22.1 |
| no_sme | 1.815 → 2.023 | 11595.917 → 1275.208 | 10822.541 → 1109.708 | 17.7 → 22.1 | 17.7 → 22.1 |
| auto | 2.133 → 1.817 | 11648.041 → 1354.125 | 12886.709 → 1104.917 | 17.7 → 22.1 | 17.7 → 22.1 |
| sme2 | 1.823 → 1.737 | 11298.250 → 1209.584 | 11723.000 → 1105.333 | 17.7 → 22.1 | 17.7 → 22.1 |
| gpu | 2.172 → 1.402 | 12236.541 → 41636.583 | 12167.458 → 6131.167 | 17.7 → 44.7 | 17.7 → 44.6 |

## One-token attention at maximum context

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
| --- | ---: | ---: |
| SmolLM2 | 12,587,520 | 2,304 |
| TinyMoE | 1,575,936 | 1,536 |
| NanoWhale | 792,576 | 3,072 |

Release bytes were staged 192,112 → resident 258,992. [Process data](results/rows-attention.csv)

### SmolLM2 · 8192 positions

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 3.627 → 5.356 | 3092.875 → 4862.125 | 2686.875 → 2757.959 | 18.1 → 30.5 | 18.1 → 30.5 |
| vector | 3.505 → 4.802 | 544.250 → 893.042 | 427.459 → 431.375 | 18.3 → 30.7 | 18.3 → 30.7 |
| cpu | 3.559 → 4.538 | 372.083 → 595.625 | 303.792 → 309.625 | 18.3 → 30.7 | 18.3 → 30.7 |
| no_sme | 3.758 → 32.578 | 653.250 → 1053.750 | 453.375 → 706.625 | 18.3 → 37.3 | 18.3 → 25.0 |
| auto | 3.995 → 29.720 | 670.500 → 1006.209 | 459.667 → 336.584 | 18.3 → 37.3 | 18.3 → 25.0 |
| sme2 | 3.806 → 5.900 | 663.541 → 1155.500 | 320.792 → 332.708 | 18.3 → 30.7 | 18.3 → 30.7 |
| gpu | 3.875 → 28.863 | 37377.958 → 4473.375 | 4092.042 → 2330.750 | 38.0 → 38.2 | 38.0 → 37.9 |

### TinyMoE · 1024 positions

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.488 → 0.634 | 231.292 → 240.000 | 220.083 → 219.667 | 7.3 → 9.0 | 7.3 → 9.0 |
| vector | 0.498 → 0.625 | 102.000 → 203.292 | 58.625 → 69.000 | 7.5 → 9.1 | 7.5 → 9.1 |
| cpu | 0.466 → 0.596 | 92.667 → 124.791 | 54.667 → 57.625 | 7.5 → 9.1 | 7.5 → 9.1 |
| no_sme | 0.475 → 0.608 | 93.875 → 112.042 | 60.333 → 66.375 | 7.5 → 9.1 | 7.5 → 7.6 |
| auto | 0.448 → 0.639 | 77.875 → 81.916 | 46.542 → 47.125 | 7.5 → 9.1 | 7.5 → 7.6 |
| sme2 | 0.447 → 0.621 | 78.792 → 134.084 | 46.042 → 57.291 | 7.5 → 9.1 | 7.5 → 9.1 |
| gpu | 0.464 → 0.576 | 34413.500 → 26279.792 | 1764.416 → 1083.125 | 16.5 → 16.7 | 16.5 → 15.1 |

### NanoWhale · 2048 positions

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.238 → 0.310 | 867.917 → 934.459 | 858.875 → 928.792 | 6.6 → 7.6 | 6.6 → 7.6 |
| vector | 0.259 → 0.329 | 126.500 → 121.291 | 113.250 → 113.833 | 6.6 → 7.6 | 6.6 → 7.6 |
| cpu | 0.232 → 0.331 | 83.666 → 89.334 | 69.583 → 74.542 | 6.6 → 7.6 | 6.6 → 7.6 |
| no_sme | 0.231 → 0.324 | 125.875 → 127.709 | 113.541 → 113.667 | 6.6 → 7.5 | 6.6 → 6.7 |
| auto | 0.241 → 0.329 | 81.375 → 85.875 | 70.834 → 74.459 | 6.6 → 7.5 | 6.6 → 6.7 |
| sme2 | 0.256 → 0.326 | 89.916 → 98.750 | 72.083 → 76.000 | 6.6 → 7.6 | 6.6 → 7.6 |
| gpu | 0.238 → 0.315 | 35048.375 → 26870.375 | 3663.958 → 1723.250 | 15.0 → 15.3 | 15.0 → 14.4 |

## Resident SwiGLU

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

Release bytes were separate 258,992 → together 258,992 → fused 258,976. [Process data](results/rows-fusion.csv)

### SmolLM2 · 1 token

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.012 | 3.417 | 1.042 | 5.8 | 5.8 |
| vector | 0.012 | 3.208 | 1.042 | 5.8 | 5.8 |
| cpu | 0.012 | 3.333 | 1.083 | 5.8 | 5.8 |
| no_sme | 0.013 | 3.500 | 1.042 | 5.8 | 5.8 |
| auto | 0.014 | 3.334 | 1.042 | 5.8 | 5.8 |
| sme2 | 0.011 | 3.417 | 1.042 | 5.8 | 5.8 |
| gpu | 0.015 → 0.016 → 0.013 | 32395.958 → 25879.666 → 25773.833 | 943.416 → 497.875 → 476.958 | 13.5 → 13.6 → 13.5 | 13.5 → 13.6 → 13.4 |

### SmolLM2 · 128 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.273 | 131.458 | 128.417 | 8.9 | 8.9 |
| vector | 0.249 | 107.666 | 68.500 | 9.1 | 9.1 |
| cpu | 0.279 | 108.583 | 68.833 | 9.1 | 9.1 |
| no_sme | 0.270 | 106.042 | 66.000 | 9.0 | 7.5 |
| auto | 0.264 | 100.125 | 67.709 | 9.0 | 7.5 |
| sme2 | 0.281 | 97.250 | 69.500 | 9.1 | 9.1 |
| gpu | 0.246 → 0.274 → 0.261 | 28190.584 → 30031.541 → 27253.375 | 1287.500 → 591.667 → 774.541 | 16.5 → 16.6 → 16.5 | 15.0 → 15.1 → 15.0 |

### SmolLM2 · 8192 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 28.012 | 15223.583 | 8950.500 | 197.9 | 197.9 |
| vector | 15.832 | 2451.875 | 2147.166 | 198.1 | 198.1 |
| cpu | 16.600 | 2924.709 | 2541.417 | 198.1 | 198.1 |
| no_sme | 44.800 | 2911.959 | 2655.625 | 204.7 | 108.7 |
| auto | 41.966 | 3265.459 | 3020.250 | 204.8 | 108.8 |
| sme2 | 17.388 | 3852.625 | 2790.000 | 198.1 | 198.1 |
| gpu | 42.809 → 44.097 → 42.519 | 57067.292 → 12666.833 → 11159.000 | 5894.333 → 5825.917 → 4415.417 | 205.6 → 205.6 → 205.4 | 205.6 → 205.6 → 205.4 |

### TinyMoE · 1 token

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.011 | 3.250 | 0.583 | 5.8 | 5.8 |
| vector | 0.010 | 2.667 | 0.583 | 5.8 | 5.8 |
| cpu | 0.010 | 2.625 | 0.583 | 5.8 | 5.8 |
| no_sme | 0.013 | 2.917 | 0.583 | 5.8 | 5.8 |
| auto | 0.011 | 2.459 | 0.583 | 5.8 | 5.8 |
| sme2 | 0.010 | 2.416 | 0.583 | 5.8 | 5.8 |
| gpu | 0.011 → 0.012 → 0.011 | 27415.625 → 25051.291 → 25634.792 | 866.708 → 439.875 → 439.459 | 13.5 → 13.5 → 13.4 | 13.5 → 13.5 → 13.4 |

### TinyMoE · 128 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.127 | 68.875 | 64.208 | 7.4 | 7.4 |
| vector | 0.114 | 71.667 | 56.625 | 7.6 | 7.6 |
| cpu | 0.122 | 67.333 | 40.125 | 7.6 | 7.6 |
| no_sme | 0.135 | 78.875 | 49.666 | 7.6 | 6.8 |
| auto | 0.120 | 74.125 | 47.875 | 7.6 | 6.8 |
| sme2 | 0.123 | 72.166 | 64.291 | 7.6 | 7.6 |
| gpu | 0.117 → 0.129 → 0.128 | 26252.417 → 25809.708 → 25043.000 | 903.500 → 475.167 → 469.375 | 15.0 → 15.1 → 15.0 | 14.3 → 14.3 → 14.2 |

### TinyMoE · 1024 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.998 | 527.834 | 519.167 | 17.9 | 17.9 |
| vector | 1.028 | 293.917 | 177.542 | 18.1 | 18.1 |
| cpu | 0.965 | 244.792 | 193.084 | 18.1 | 18.1 |
| no_sme | 26.878 | 240.042 | 188.042 | 24.7 | 18.7 |
| auto | 0.961 | 244.750 | 179.416 | 18.1 | 12.1 |
| sme2 | 0.953 | 210.792 | 156.917 | 18.1 | 18.1 |
| gpu | 25.931 → 26.496 → 25.506 | 3744.667 → 2065.000 → 4021.166 | 1480.250 → 808.208 → 1016.250 | 25.5 → 25.6 → 25.5 | 25.5 → 25.6 → 25.5 |

### NanoWhale · 1 token

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.011 | 2.708 | 0.459 | 5.8 | 5.8 |
| vector | 0.009 | 2.250 | 0.459 | 5.8 | 5.8 |
| cpu | 0.009 | 2.375 | 0.500 | 5.8 | 5.8 |
| no_sme | 0.011 | 2.250 | 0.459 | 5.8 | 5.8 |
| auto | 0.010 | 2.500 | 0.458 | 5.8 | 5.8 |
| sme2 | 0.009 | 2.292 | 0.458 | 5.8 | 5.8 |
| gpu | 0.012 → 0.012 → 0.013 | 27358.250 → 25141.458 → 25388.875 | 967.542 → 496.750 → 493.292 | 13.6 → 13.5 → 13.5 | 13.5 → 13.5 → 13.5 |

### NanoWhale · 128 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 0.116 | 56.292 | 53.584 | 7.1 | 7.1 |
| vector | 0.116 | 83.750 | 48.708 | 7.3 | 7.3 |
| cpu | 0.130 | 78.250 | 44.708 | 7.4 | 7.4 |
| no_sme | 0.101 | 68.958 | 38.667 | 7.3 | 6.7 |
| auto | 0.110 | 67.000 | 51.750 | 7.4 | 6.8 |
| sme2 | 0.097 | 63.209 | 39.000 | 7.4 | 7.4 |
| gpu | 0.139 → 0.148 → 0.101 | 27743.333 → 31969.083 → 26300.167 | 909.708 → 461.375 → 601.166 | 14.8 → 14.8 → 14.7 | 14.2 → 14.2 → 14.1 |

### NanoWhale · 2048 tokens

| Policy | Init ms | First µs | Repeat µs | Peak MiB | Retained MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| scalar | 1.624 | 875.167 | 891.667 | 25.9 | 25.9 |
| vector | 1.731 | 336.750 | 236.583 | 26.1 | 26.1 |
| cpu | 1.564 | 485.708 | 319.708 | 26.1 | 26.1 |
| no_sme | 26.107 | 343.042 | 306.750 | 32.7 | 22.7 |
| auto | 26.832 | 340.417 | 281.500 | 32.7 | 22.7 |
| sme2 | 1.678 | 295.542 | 258.375 | 26.1 | 26.1 |
| gpu | 25.661 → 28.890 → 27.639 | 4933.000 → 5469.583 → 2524.500 | 2493.792 → 1109.333 → 999.541 | 33.5 → 33.6 → 33.5 | 33.5 → 33.6 → 33.5 |

### Forced GPU repeat ranges

Each cell spans the three process medians in µs. The ranges overlap
for TinyMoE at 1,024 tokens. Fusion also had a higher median than
one submission with two kernels for SmolLM2 at 128 tokens.
The intermediate traffic savings hold across shapes, while latency varies.

| Model | Tokens | Separate | Together | Fused |
| --- | ---: | ---: | ---: | ---: |
| SmolLM2 | 1 | 565.9–972.0 | 295.7–498.0 | 287.9–494.5 |
| SmolLM2 | 128 | 1287.5–1289.1 | 517.0–797.7 | 771.4–775.6 |
| SmolLM2 | 8192 | 5709.8–6187.1 | 5525.5–6088.6 | 4291.0–4442.3 |
| TinyMoE | 1 | 865.6–867.0 | 438.2–441.1 | 433.7–440.1 |
| TinyMoE | 128 | 868.1–909.7 | 473.2–480.2 | 468.7–470.6 |
| TinyMoE | 1024 | 1199.5–1731.5 | 767.4–1492.6 | 719.0–1365.5 |
| NanoWhale | 1 | 884.5–1000.3 | 294.9–496.8 | 286.7–493.7 |
| NanoWhale | 128 | 909.5–1105.0 | 421.8–620.9 | 404.9–606.1 |
| NanoWhale | 2048 | 1864.5–2554.8 | 692.5–2237.2 | 612.6–1187.0 |

## Reproduce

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
