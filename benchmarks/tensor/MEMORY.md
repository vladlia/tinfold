# Tensor performance and memory on M5 Max

[Raw process samples](results/memory.csv) · [Runtime controls](../../docs/TENSOR-EXECUTION.md#runtime-memory-budgets) · [Harness](memory.py)

## What changed

The default budget preserved automatic 512³ FP8 throughput within 1% of baseline. The 384 KiB budget kept 70% less decoded storage, reduced peak RSS from 10.36 to 9.50 MiB and increased repeated time from 0.287 to 0.314 ms. It also reduced first use from 0.473 to 0.358 ms. This configuration decodes 192 columns at a time. At 256³ the same budget fits the full 320 KiB cache, matching the baseline 0.045 ms repeated time.

With zero decoded bytes the same 512³ operation reached 9.11 MiB peak RSS and took 1.560 ms per repeat. The vector-only path took 12.743 ms versus 4.245 ms before. When SME2 was masked and GPU was available, automatic dispatch started on CPU and switched to Metal. That made the tight budget expensive on first use (14.272 ms versus 5.340 ms) but repeated execution stayed close to 1.05 ms. Forced GPU startup varied substantially across fresh processes. The sweep does not establish an advantage for smaller staging limits on those workloads.

The resident pair held exactly 1 MiB while live and released it on scope exit. Trimming released all three tracked pools in all 441 post-change processes. Process RSS often stayed unchanged. These limits control runtime payload and reuse, not the process working set. The staging and resident limits were selected to keep every policy runnable. Separate boundary tests cover oversubscription. A 512³ GPU plan reserved 3,147,776 staging bytes. Reducing the staging cap to 1 KiB evicted that reservation, allowed automatic CPU selection and rejected strict GPU reservation. A live resident allocation prevents shrinking the cap below its size.

## Method

Each row shows medians from three fresh processes. The 588 processes cover seven workloads, seven capability policies and four builds or budget settings. The baseline is the saved implementation immediately before tensor memory budgets, including the existing native kernels, dispatch and batching. All builds use release optimization and test tracing. The driver rotates profile order between trials. These masks exercise one Mac, so results cannot predict performance on a different chip.

| Profile | Decoded per thread | Shared Metal staging | Shared resident owners |
|---|---:|---:|---:|
| Before | 8M logical elements per side plus snapshots | No explicit byte cap | No explicit byte cap |
| Default | 128 MiB | Maximum usize | Maximum usize |
| Medium | 384 KiB | 4 MiB | 2 MiB |
| Tight | 0 | 2 MiB | 1 MiB |

**Timing.** Initialization covers FP8 encoding plus output allocation, fusion input allocation and fill, or resident upload and output allocation. It excludes launch, policy setup and setting the budget. First use includes any lazy device or cache setup. Repeat is the per-process median of calls 12–16. The benchmark validates outputs outside the timers. GPU execution is synchronous. See [workload source](native.tin). Scalar selects scalar accumulation. Vector disables GPU and SME, CPU disables GPU, no_sme disables SME2, auto permits all, and sme2 and gpu force one backend. Final kernel describes the last call. The CSV also records the first and last backend.

**Memory.** A [private probe](memory_probe.mm.inc) captures process RSS and the OS high-water mark in bytes, plus decoded vector capacities, Metal scratch lengths and live resident payload. Samples follow initialization, first dispatch, call 16, workload scope exit and trim. The probe runs outside timed intervals. Peak is the process high-water mark through scope exit, including launch and inputs. Retained is RSS after scope exit. Trimmed is RSS immediately after trim. Pool is the retained sum of the three tracked payloads before trim. All new runs check limits and zero retained pool bytes after trimming. Each sample is a point in time. The OS and allocator can retain freed pages. RSS does not measure all driver memory. A small RSS difference alone is weak evidence for an allocation change.

## Reproduction

Keep the previous release compiler and lib tree together in build/budget-before and build the current release compiler first. Run from the worktree root.

```sh
python3 benchmarks/tensor/memory.py --before build/budget-before --trials 3 > benchmarks/tensor/results/memory.csv
python3 benchmarks/tensor/memory_report.py > build/memory-tables.md
```

## 64³ FP8

| Policy | Budget | Final kernel | Init ms | First ms | Repeat ms | Peak MiB | Retained MiB | Trimmed MiB | Pool KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| scalar | before | decoded | 0.009 | 0.056 | 0.044 | 5.88 | 5.88 | — | 20.00 |
| scalar | default | decoded | 0.009 | 0.059 | 0.043 | 5.88 | 5.88 | 5.88 | 20.00 |
| scalar | medium | decoded | 0.008 | 0.054 | 0.048 | 5.88 | 5.88 | 5.88 | 20.00 |
| scalar | tight | stream-scalar | 0.008 | 0.090 | 0.091 | 5.86 | 5.86 | 5.86 | 0.00 |
| vector | before | decoded | 0.008 | 0.020 | 0.008 | 5.88 | 5.88 | — | 20.00 |
| vector | default | decoded | 0.009 | 0.019 | 0.009 | 5.89 | 5.89 | 5.89 | 20.00 |
| vector | medium | decoded | 0.007 | 0.018 | 0.009 | 5.88 | 5.88 | 5.88 | 20.00 |
| vector | tight | packed-vector | 0.008 | 0.032 | 0.026 | 5.86 | 5.86 | 5.86 | 0.00 |
| cpu | before | packed-sme2 | 0.008 | 0.012 | 0.005 | 5.84 | 5.84 | — | 0.00 |
| cpu | default | packed-sme2 | 0.007 | 0.012 | 0.005 | 5.86 | 5.86 | 5.86 | 0.00 |
| cpu | medium | packed-sme2 | 0.008 | 0.012 | 0.005 | 5.86 | 5.86 | 5.86 | 0.00 |
| cpu | tight | packed-sme2 | 0.007 | 0.012 | 0.005 | 5.86 | 5.86 | 5.86 | 0.00 |
| no_sme | before | decoded | 0.008 | 0.020 | 0.009 | 5.86 | 5.86 | — | 20.00 |
| no_sme | default | decoded | 0.008 | 0.018 | 0.009 | 5.89 | 5.89 | 5.89 | 20.00 |
| no_sme | medium | decoded | 0.007 | 0.018 | 0.009 | 5.88 | 5.88 | 5.88 | 20.00 |
| no_sme | tight | packed-vector | 0.008 | 0.031 | 0.027 | 5.86 | 5.86 | 5.86 | 0.00 |
| auto | before | packed-sme2 | 0.008 | 0.011 | 0.005 | 5.84 | 5.84 | — | 0.00 |
| auto | default | packed-sme2 | 0.008 | 0.012 | 0.005 | 5.86 | 5.86 | 5.86 | 0.00 |
| auto | medium | packed-sme2 | 0.007 | 0.011 | 0.005 | 5.86 | 5.86 | 5.86 | 0.00 |
| auto | tight | packed-sme2 | 0.008 | 0.011 | 0.005 | 5.86 | 5.86 | 5.86 | 0.00 |
| sme2 | before | packed-sme2 | 0.008 | 0.013 | 0.005 | 5.84 | 5.84 | — | 0.00 |
| sme2 | default | packed-sme2 | 0.008 | 0.013 | 0.005 | 5.84 | 5.84 | 5.84 | 0.00 |
| sme2 | medium | packed-sme2 | 0.007 | 0.011 | 0.005 | 5.86 | 5.86 | 5.86 | 0.00 |
| sme2 | tight | packed-sme2 | 0.008 | 0.012 | 0.005 | 5.86 | 5.86 | 5.86 | 0.00 |
| gpu | before | packed-metal | 0.009 | 29.136 | 0.352 | 13.44 | 13.44 | — | 36.00 |
| gpu | default | packed-metal | 0.008 | 34.021 | 0.352 | 13.41 | 13.41 | 13.41 | 36.00 |
| gpu | medium | packed-metal | 0.007 | 33.921 | 0.546 | 13.39 | 13.39 | 13.39 | 36.00 |
| gpu | tight | packed-metal | 0.008 | 31.754 | 0.453 | 13.44 | 13.44 | 13.44 | 36.00 |

## 256³ FP8

| Policy | Budget | Final kernel | Init ms | First ms | Repeat ms | Peak MiB | Retained MiB | Trimmed MiB | Pool KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| scalar | before | decoded | 0.086 | 2.933 | 3.000 | 6.98 | 6.98 | — | 320.00 |
| scalar | default | decoded | 0.085 | 3.079 | 3.220 | 7.00 | 7.00 | 7.02 | 320.00 |
| scalar | medium | decoded | 0.087 | 2.967 | 3.156 | 7.00 | 7.00 | 7.02 | 320.00 |
| scalar | tight | stream-scalar | 0.095 | 6.005 | 6.000 | 6.67 | 6.67 | 6.67 | 0.00 |
| vector | before | decoded | 0.092 | 0.608 | 0.541 | 6.98 | 6.98 | — | 320.00 |
| vector | default | decoded | 0.098 | 0.983 | 1.012 | 7.00 | 7.00 | 7.02 | 320.00 |
| vector | medium | decoded | 0.124 | 0.776 | 0.755 | 7.00 | 7.00 | 7.02 | 320.00 |
| vector | tight | packed-vector | 0.085 | 1.495 | 1.607 | 6.67 | 6.67 | 6.67 | 0.00 |
| cpu | before | decoded | 0.137 | 0.100 | 0.044 | 7.00 | 7.00 | — | 320.00 |
| cpu | default | decoded | 0.090 | 0.144 | 0.042 | 7.00 | 7.00 | 7.02 | 320.00 |
| cpu | medium | decoded | 0.089 | 0.092 | 0.042 | 7.00 | 7.00 | 7.02 | 320.00 |
| cpu | tight | packed-sme2 | 0.085 | 0.204 | 0.199 | 6.67 | 6.67 | 6.67 | 0.00 |
| no_sme | before | decoded | 0.086 | 0.578 | 0.735 | 7.00 | 7.00 | — | 320.00 |
| no_sme | default | decoded | 0.161 | 1.428 | 0.518 | 7.05 | 7.05 | 7.05 | 320.00 |
| no_sme | medium | decoded | 0.239 | 1.690 | 0.509 | 7.02 | 7.02 | 7.03 | 320.00 |
| no_sme | tight | packed-vector | 0.085 | 1.689 | 2.454 | 6.69 | 6.69 | 6.69 | 0.00 |
| auto | before | decoded | 0.089 | 0.135 | 0.045 | 7.00 | 7.00 | — | 320.00 |
| auto | default | decoded | 0.086 | 0.091 | 0.045 | 7.00 | 7.00 | 7.02 | 320.00 |
| auto | medium | decoded | 0.093 | 0.097 | 0.045 | 7.00 | 7.00 | 7.02 | 320.00 |
| auto | tight | packed-sme2 | 0.082 | 0.224 | 0.241 | 6.67 | 6.67 | 6.67 | 0.00 |
| sme2 | before | decoded | 0.087 | 0.160 | 0.151 | 7.00 | 7.00 | — | 320.00 |
| sme2 | default | decoded | 0.086 | 0.093 | 0.045 | 7.00 | 7.00 | 7.02 | 320.00 |
| sme2 | medium | decoded | 0.117 | 0.155 | 0.144 | 7.00 | 7.00 | 7.02 | 320.00 |
| sme2 | tight | packed-sme2 | 0.130 | 0.206 | 0.313 | 6.66 | 6.66 | 6.66 | 0.00 |
| gpu | before | packed-metal | 0.084 | 36.993 | 0.523 | 14.52 | 14.52 | — | 256.00 |
| gpu | default | packed-metal | 0.113 | 35.527 | 0.524 | 14.50 | 14.50 | 14.50 | 256.00 |
| gpu | medium | packed-metal | 0.085 | 34.100 | 0.430 | 14.53 | 14.53 | 14.53 | 256.00 |
| gpu | tight | packed-metal | 0.084 | 37.799 | 0.505 | 14.52 | 14.52 | 14.52 | 256.00 |

## 512³ FP8

| Policy | Budget | Final kernel | Init ms | First ms | Repeat ms | Peak MiB | Retained MiB | Trimmed MiB | Pool KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| scalar | before | decoded | 0.372 | 35.841 | 26.749 | 10.41 | 10.41 | — | 1280.00 |
| scalar | default | decoded | 0.355 | 24.151 | 25.094 | 10.38 | 10.38 | 10.39 | 1280.00 |
| scalar | medium | window | 0.359 | 22.989 | 23.333 | 9.50 | 9.50 | 9.50 | 384.00 |
| scalar | tight | stream-scalar | 0.338 | 46.728 | 51.064 | 9.11 | 9.11 | 9.11 | 0.00 |
| vector | before | decoded | 0.351 | 4.549 | 4.245 | 10.36 | 10.36 | — | 1280.00 |
| vector | default | decoded | 0.337 | 4.538 | 4.366 | 10.38 | 10.38 | 10.39 | 1280.00 |
| vector | medium | window | 0.344 | 4.542 | 4.439 | 9.50 | 9.50 | 9.50 | 384.00 |
| vector | tight | packed-vector | 0.343 | 12.304 | 12.743 | 9.11 | 9.11 | 9.11 | 0.00 |
| cpu | before | decoded | 0.339 | 0.499 | 0.312 | 10.38 | 10.38 | — | 1280.00 |
| cpu | default | decoded | 0.356 | 0.468 | 0.292 | 10.39 | 10.39 | 10.39 | 1280.00 |
| cpu | medium | window | 0.335 | 0.374 | 0.328 | 9.50 | 9.50 | 9.50 | 384.00 |
| cpu | tight | packed-sme2 | 0.328 | 1.563 | 1.637 | 9.11 | 9.11 | 9.11 | 0.00 |
| no_sme | before | packed-metal | 0.352 | 5.340 | 1.050 | 17.97 | 17.97 | — | 1280.00 |
| no_sme | default | packed-metal | 0.326 | 4.497 | 1.181 | 18.00 | 18.00 | 18.00 | 1280.00 |
| no_sme | medium | packed-metal | 0.330 | 4.361 | 1.077 | 17.03 | 17.03 | 17.03 | 384.00 |
| no_sme | tight | packed-metal | 0.333 | 14.272 | 1.063 | 16.77 | 16.77 | 16.77 | 0.00 |
| auto | before | decoded | 0.334 | 0.473 | 0.287 | 10.36 | 10.36 | — | 1280.00 |
| auto | default | decoded | 0.338 | 0.478 | 0.288 | 10.38 | 10.38 | 10.39 | 1280.00 |
| auto | medium | window | 0.321 | 0.358 | 0.314 | 9.50 | 9.50 | 9.50 | 384.00 |
| auto | tight | packed-sme2 | 0.349 | 1.757 | 1.560 | 9.11 | 9.11 | 9.11 | 0.00 |
| sme2 | before | decoded | 0.327 | 0.438 | 0.298 | 10.36 | 10.36 | — | 1280.00 |
| sme2 | default | decoded | 0.321 | 0.428 | 0.277 | 10.38 | 10.38 | 10.39 | 1280.00 |
| sme2 | medium | window | 0.321 | 0.346 | 0.324 | 9.50 | 9.50 | 9.50 | 384.00 |
| sme2 | tight | packed-sme2 | 0.304 | 1.499 | 1.565 | 9.11 | 9.11 | 9.11 | 0.00 |
| gpu | before | packed-metal | 0.329 | 31.047 | 1.098 | 17.62 | 17.62 | — | 1024.00 |
| gpu | default | packed-metal | 0.344 | 31.662 | 1.200 | 17.66 | 17.66 | 17.66 | 1024.00 |
| gpu | medium | packed-metal | 0.313 | 36.238 | 1.165 | 17.70 | 17.70 | 17.70 | 1024.00 |
| gpu | tight | packed-metal | 0.315 | 28.481 | 0.569 | 17.69 | 17.69 | 17.69 | 1024.00 |

## 1 × 1024 × 1024 FP8

| Policy | Budget | Final kernel | Init ms | First ms | Repeat ms | Peak MiB | Retained MiB | Trimmed MiB | Pool KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| scalar | before | decoded | 1.101 | 0.809 | 0.200 | 15.84 | 15.84 | — | 5120.00 |
| scalar | default | decoded | 1.133 | 0.755 | 0.202 | 15.86 | 15.86 | 15.86 | 5120.00 |
| scalar | medium | stream-scalar | 1.129 | 0.336 | 0.352 | 10.83 | 10.83 | 10.83 | 0.00 |
| scalar | tight | stream-scalar | 1.085 | 0.339 | 0.351 | 10.83 | 10.83 | 10.83 | 0.00 |
| vector | before | packed-vector | 1.036 | 0.184 | 0.182 | 10.81 | 10.81 | — | 0.00 |
| vector | default | packed-vector | 1.051 | 0.187 | 0.183 | 10.83 | 10.83 | 10.83 | 0.00 |
| vector | medium | packed-vector | 1.125 | 0.194 | 0.183 | 10.83 | 10.83 | 10.83 | 0.00 |
| vector | tight | packed-vector | 1.130 | 0.205 | 0.183 | 10.83 | 10.83 | 10.83 | 0.00 |
| cpu | before | packed-vector | 1.090 | 0.190 | 0.187 | 10.81 | 10.81 | — | 0.00 |
| cpu | default | packed-vector | 1.058 | 0.190 | 0.183 | 10.83 | 10.83 | 10.83 | 0.00 |
| cpu | medium | packed-vector | 1.076 | 0.191 | 0.188 | 10.83 | 10.83 | 10.83 | 0.00 |
| cpu | tight | packed-vector | 1.065 | 0.191 | 0.183 | 10.83 | 10.83 | 10.83 | 0.00 |
| no_sme | before | packed-vector | 1.083 | 0.190 | 0.183 | 10.83 | 10.83 | — | 0.00 |
| no_sme | default | packed-vector | 1.070 | 0.191 | 0.182 | 10.83 | 10.83 | 10.83 | 0.00 |
| no_sme | medium | packed-vector | 1.074 | 0.190 | 0.184 | 10.83 | 10.83 | 10.83 | 0.00 |
| no_sme | tight | packed-vector | 1.058 | 0.189 | 0.183 | 10.83 | 10.83 | 10.83 | 0.00 |
| auto | before | packed-vector | 1.058 | 0.195 | 0.190 | 10.81 | 10.81 | — | 0.00 |
| auto | default | packed-vector | 1.013 | 0.180 | 0.190 | 10.83 | 10.83 | 10.83 | 0.00 |
| auto | medium | packed-vector | 1.078 | 0.191 | 0.183 | 10.83 | 10.83 | 10.83 | 0.00 |
| auto | tight | packed-vector | 1.042 | 0.183 | 0.179 | 10.83 | 10.83 | 10.83 | 0.00 |
| sme2 | before | packed-sme2 | 1.068 | 0.197 | 0.182 | 10.81 | 10.81 | — | 0.00 |
| sme2 | default | packed-sme2 | 1.041 | 0.193 | 0.180 | 10.83 | 10.83 | 10.83 | 0.00 |
| sme2 | medium | packed-sme2 | 1.040 | 0.190 | 0.188 | 10.83 | 10.83 | 10.83 | 0.00 |
| sme2 | tight | packed-sme2 | 1.087 | 0.201 | 0.180 | 10.83 | 10.83 | 10.83 | 0.00 |
| gpu | before | packed-metal | 1.024 | 32.667 | 1.138 | 18.34 | 18.34 | — | 8.00 |
| gpu | default | packed-metal | 1.113 | 36.889 | 1.039 | 18.44 | 18.44 | 18.44 | 8.00 |
| gpu | medium | packed-metal | 1.075 | 34.988 | 1.245 | 18.38 | 18.38 | 18.38 | 8.00 |
| gpu | tight | packed-metal | 1.058 | 33.184 | 0.775 | 18.42 | 18.42 | 18.42 | 8.00 |

## Scale, bias and ReLU

| Policy | Budget | Final kernel | Init ms | First ms | Repeat ms | Peak MiB | Retained MiB | Trimmed MiB | Pool KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| scalar | before | scale-bias-relu | 0.847 | 0.409 | 0.375 | 17.83 | 13.83 | — | 0.00 |
| scalar | default | scale-bias-relu | 0.753 | 0.419 | 0.312 | 17.84 | 13.84 | 13.84 | 0.00 |
| scalar | medium | scale-bias-relu | 0.833 | 0.408 | 0.346 | 17.84 | 13.84 | 13.84 | 0.00 |
| scalar | tight | scale-bias-relu | 0.884 | 0.399 | 0.325 | 17.84 | 13.84 | 13.84 | 0.00 |
| vector | before | scale-bias-relu | 0.909 | 0.485 | 0.332 | 17.83 | 13.83 | — | 0.00 |
| vector | default | scale-bias-relu | 0.707 | 0.394 | 0.361 | 17.83 | 13.83 | 13.83 | 0.00 |
| vector | medium | scale-bias-relu | 0.845 | 0.428 | 0.320 | 17.84 | 13.84 | 13.84 | 0.00 |
| vector | tight | scale-bias-relu | 0.913 | 0.484 | 0.338 | 17.83 | 13.83 | 13.83 | 0.00 |
| cpu | before | scale-bias-relu | 0.763 | 0.431 | 0.330 | 17.83 | 13.83 | — | 0.00 |
| cpu | default | scale-bias-relu | 0.875 | 0.447 | 0.317 | 17.83 | 13.83 | 13.83 | 0.00 |
| cpu | medium | scale-bias-relu | 0.735 | 0.404 | 0.323 | 17.84 | 13.84 | 13.84 | 0.00 |
| cpu | tight | scale-bias-relu | 0.844 | 0.403 | 0.321 | 17.84 | 13.84 | 13.84 | 0.00 |
| no_sme | before | scale-bias-relu | 0.680 | 0.391 | 0.328 | 17.83 | 13.83 | — | 0.00 |
| no_sme | default | scale-bias-relu | 0.701 | 0.358 | 0.341 | 17.84 | 13.84 | 13.84 | 0.00 |
| no_sme | medium | scale-bias-relu | 0.831 | 0.390 | 0.307 | 17.84 | 13.84 | 13.84 | 0.00 |
| no_sme | tight | scale-bias-relu | 0.755 | 0.459 | 0.323 | 17.84 | 13.84 | 13.84 | 0.00 |
| auto | before | scale-bias-relu | 1.089 | 0.432 | 0.343 | 17.83 | 13.83 | — | 0.00 |
| auto | default | scale-bias-relu | 0.690 | 0.396 | 0.317 | 17.84 | 13.84 | 13.84 | 0.00 |
| auto | medium | scale-bias-relu | 0.684 | 0.368 | 0.318 | 17.81 | 13.81 | 13.81 | 0.00 |
| auto | tight | scale-bias-relu | 0.861 | 0.404 | 0.324 | 17.84 | 13.84 | 13.84 | 0.00 |
| sme2 | before | scale-bias-relu | 0.714 | 0.502 | 0.359 | 17.83 | 13.83 | — | 0.00 |
| sme2 | default | scale-bias-relu | 0.735 | 0.479 | 0.392 | 17.83 | 13.83 | 13.83 | 0.00 |
| sme2 | medium | scale-bias-relu | 0.709 | 0.422 | 0.334 | 17.84 | 13.84 | 13.84 | 0.00 |
| sme2 | tight | scale-bias-relu | 0.841 | 0.483 | 0.363 | 17.84 | 13.84 | 13.84 | 0.00 |
| gpu | before | scale-bias-relu | 0.867 | 27.018 | 0.710 | 25.33 | 21.33 | — | 0.00 |
| gpu | default | scale-bias-relu | 0.692 | 33.043 | 0.768 | 25.39 | 21.39 | 21.39 | 0.00 |
| gpu | medium | scale-bias-relu | 0.758 | 34.695 | 0.885 | 25.36 | 21.36 | 21.36 | 0.00 |
| gpu | tight | scale-bias-relu | 0.711 | 33.181 | 0.762 | 25.39 | 21.38 | 21.38 | 0.00 |

## 128³ fused FP32 product

| Policy | Budget | Final kernel | Init ms | First ms | Repeat ms | Peak MiB | Retained MiB | Trimmed MiB | Pool KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| scalar | before | scalar | 0.011 | 1.094 | 1.035 | 5.95 | 5.88 | — | 0.00 |
| scalar | default | scalar | 0.010 | 1.094 | 1.092 | 5.95 | 5.88 | 5.88 | 0.00 |
| scalar | medium | scalar | 0.009 | 1.111 | 1.086 | 5.95 | 5.88 | 5.88 | 0.00 |
| scalar | tight | scalar | 0.008 | 1.060 | 1.046 | 5.95 | 5.88 | 5.88 | 0.00 |
| vector | before | vector | 0.011 | 0.074 | 0.067 | 5.95 | 5.88 | — | 0.00 |
| vector | default | vector | 0.010 | 0.069 | 0.061 | 5.95 | 5.88 | 5.88 | 0.00 |
| vector | medium | vector | 0.008 | 0.067 | 0.058 | 5.95 | 5.88 | 5.88 | 0.00 |
| vector | tight | vector | 0.009 | 0.067 | 0.060 | 5.95 | 5.88 | 5.88 | 0.00 |
| cpu | before | sme2 | 0.011 | 0.020 | 0.014 | 5.94 | 5.86 | — | 0.00 |
| cpu | default | sme2 | 0.010 | 0.020 | 0.013 | 5.95 | 5.88 | 5.88 | 0.00 |
| cpu | medium | sme2 | 0.008 | 0.019 | 0.012 | 5.97 | 5.89 | 5.89 | 0.00 |
| cpu | tight | sme2 | 0.008 | 0.019 | 0.014 | 5.95 | 5.88 | 5.88 | 0.00 |
| no_sme | before | vector | 0.012 | 0.079 | 0.068 | 5.95 | 5.88 | — | 0.00 |
| no_sme | default | vector | 0.010 | 0.068 | 0.060 | 5.95 | 5.88 | 5.88 | 0.00 |
| no_sme | medium | vector | 0.007 | 0.071 | 0.063 | 5.97 | 5.89 | 5.89 | 0.00 |
| no_sme | tight | vector | 0.008 | 0.069 | 0.062 | 5.97 | 5.89 | 5.89 | 0.00 |
| auto | before | sme2 | 0.012 | 0.020 | 0.013 | 5.95 | 5.88 | — | 0.00 |
| auto | default | sme2 | 0.010 | 0.020 | 0.014 | 5.95 | 5.88 | 5.88 | 0.00 |
| auto | medium | sme2 | 0.008 | 0.020 | 0.013 | 5.95 | 5.88 | 5.88 | 0.00 |
| auto | tight | sme2 | 0.008 | 0.020 | 0.014 | 5.95 | 5.88 | 5.88 | 0.00 |
| sme2 | before | sme2 | 0.011 | 0.020 | 0.013 | 5.95 | 5.88 | — | 0.00 |
| sme2 | default | sme2 | 0.010 | 0.021 | 0.014 | 5.95 | 5.88 | 5.88 | 0.00 |
| sme2 | medium | sme2 | 0.008 | 0.020 | 0.014 | 5.95 | 5.88 | 5.88 | 0.00 |
| sme2 | tight | sme2 | 0.008 | 0.019 | 0.013 | 5.95 | 5.88 | 5.88 | 0.00 |
| gpu | before | gpu | 0.010 | 31.654 | 0.556 | 13.42 | 13.34 | — | 0.50 |
| gpu | default | gpu | 0.009 | 27.787 | 0.551 | 13.42 | 13.34 | 13.34 | 0.50 |
| gpu | medium | gpu | 0.008 | 26.462 | 0.527 | 13.45 | 13.38 | 13.38 | 0.50 |
| gpu | tight | gpu | 0.008 | 30.331 | 0.551 | 13.44 | 13.36 | 13.36 | 0.50 |

## Two resident 256³ products

| Policy | Budget | Final kernel | Init ms | First ms | Repeat ms | Peak MiB | Retained MiB | Trimmed MiB | Pool KiB |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| scalar | before | scalar | 0.090 | 21.237 | 21.175 | 7.08 | 7.08 | — | 0.00 |
| scalar | default | scalar | 0.092 | 21.385 | 21.965 | 7.09 | 7.09 | 7.09 | 0.00 |
| scalar | medium | scalar | 0.086 | 21.816 | 21.520 | 7.09 | 7.09 | 7.09 | 0.00 |
| scalar | tight | scalar | 0.098 | 21.370 | 21.714 | 7.09 | 7.09 | 7.09 | 0.00 |
| vector | before | vector | 0.092 | 0.997 | 1.018 | 7.08 | 7.08 | — | 0.00 |
| vector | default | vector | 0.103 | 0.991 | 1.020 | 7.09 | 7.09 | 7.09 | 0.00 |
| vector | medium | vector | 0.084 | 1.008 | 0.989 | 7.09 | 7.09 | 7.09 | 0.00 |
| vector | tight | vector | 0.082 | 0.937 | 1.017 | 7.09 | 7.09 | 7.09 | 0.00 |
| cpu | before | sme2 | 0.066 | 0.085 | 0.083 | 7.08 | 7.08 | — | 0.00 |
| cpu | default | sme2 | 0.075 | 0.086 | 0.083 | 7.09 | 7.09 | 7.09 | 0.00 |
| cpu | medium | sme2 | 0.068 | 0.086 | 0.081 | 7.09 | 7.09 | 7.09 | 0.00 |
| cpu | tight | sme2 | 0.064 | 0.080 | 0.083 | 7.09 | 7.09 | 7.09 | 0.00 |
| no_sme | before | vector | 0.075 | 0.980 | 1.030 | 7.05 | 6.05 | — | 0.00 |
| no_sme | default | vector | 0.077 | 0.991 | 1.018 | 7.06 | 6.06 | 6.06 | 0.00 |
| no_sme | medium | vector | 0.112 | 1.015 | 0.981 | 7.08 | 6.08 | 6.08 | 0.00 |
| no_sme | tight | vector | 0.079 | 0.953 | 1.027 | 7.08 | 6.08 | 6.08 | 0.00 |
| auto | before | sme2 | 0.077 | 0.092 | 0.091 | 7.06 | 6.06 | — | 0.00 |
| auto | default | sme2 | 0.113 | 0.089 | 0.084 | 7.06 | 6.06 | 6.06 | 0.00 |
| auto | medium | sme2 | 0.093 | 0.091 | 0.086 | 7.06 | 6.06 | 6.06 | 0.00 |
| auto | tight | sme2 | 0.092 | 0.088 | 0.086 | 7.08 | 6.08 | 6.08 | 0.00 |
| sme2 | before | sme2 | 0.083 | 0.088 | 0.086 | 7.08 | 7.08 | — | 0.00 |
| sme2 | default | sme2 | 0.075 | 0.088 | 0.086 | 7.09 | 7.09 | 7.09 | 0.00 |
| sme2 | medium | sme2 | 0.074 | 0.089 | 0.086 | 7.09 | 7.09 | 7.09 | 0.00 |
| sme2 | tight | sme2 | 0.071 | 0.083 | 0.083 | 7.09 | 7.09 | 7.09 | 0.00 |
| gpu | before | resident-batch | 0.087 | 32.322 | 0.805 | 14.56 | 13.56 | — | 0.00 |
| gpu | default | resident-batch | 0.073 | 33.560 | 0.795 | 14.69 | 13.69 | 13.69 | 0.00 |
| gpu | medium | resident-batch | 0.080 | 32.649 | 0.394 | 14.59 | 13.59 | 13.59 | 0.00 |
| gpu | tight | resident-batch | 0.070 | 25.050 | 0.594 | 14.62 | 13.62 | 13.62 | 0.00 |
