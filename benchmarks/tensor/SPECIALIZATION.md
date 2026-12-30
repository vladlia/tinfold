# Automatic resident batching and binary specialization on M5 Max

[Raw phase measurements](results/specialize.csv) · [Harness](specialize.py) · [Compiler selection](../../compiler/src/driver/kernels.tin) · [Runtime API](../../docs/TENSOR-EXECUTION.md#automatic-resident-batching)

## Findings

The largest automatic improvement was avoiding Metal setup for resident matrices that use SME2. For two 512³ products, initialization fell from 29.902 to 0.286 ms. First completion was 0.606 → 0.620 ms and repeated time was 0.555 → 0.549 ms. Peak RSS fell from 17.59 to 10.78 MiB. Retained RSS fell from 13.59 to 6.78 MiB. Automatic mode with matrix instructions available now defers binding through 1,048,576 elements. A later switch to GPU can bind those same pages.

Forced GPU repeated time for two 256³ products fell from 1.317 to 0.603 ms (2.18×). The 512³ gain was smaller, 0.963 to 0.891 ms (1.08×). With SME2 masked at 512³, automatic GPU batching improved repeats from 1.248 to 1.047 ms, while initialization rose from 35.606 to 37.823 ms. The default policy still chose SME2 at both sizes. The paired GPU path retains the intermediate and reduces submission and wait counts. It does not eliminate both kernels or the need to validate intermediate values.

Specializing the four release programs saved between 16 and 33,616 bytes. The packed program's shader section shrank 37.71% but executable alignment absorbed almost all the saving. Single-operation speedups were inconsistent. In automatic mode the pointwise chain went from 0.300 to 0.320 ms and the fused matrix case from 0.012 to 0.014 ms. These are small samples and device startup varies. The runtime changes, compiler changes and device setup policy are measured together.

## Measurement

Each cell reads **before → after**. The baseline is the version with configurable memory budgets, compiled before batching and operation selection. Both builds run the same Tinfold source. Each resident iteration uses two adjacent ordinary matmul calls. The intermediate remains observable after the pair. The other benchmarks each exercise a single family, so they isolate the effects of changing the linked implementation. The explicit pair API already existed in the baseline and is excluded from these measurements.

The driver builds four separate programs per version with release optimization. The executable size and Metal section size come from production builds without test controls or memory probes. The driver checks for each optional shader entry in the embedded library. All variants keep the common product shader. No per-machine ISA is forced into the binary. Changing a runtime mask leaves file size unchanged. Mach-O alignment can absorb a section reduction without freeing a whole page.

Timing and memory come from separate release builds with test masks, binding traces and a [probe](memory_probe.mm.inc) in private runtime copies. Each row covers five fresh processes per version. Build order alternates across trials. Times are medians across processes. Each process records initialization, first completion and the median of calls 12–16. The first call includes lazy device setup. Submission and completion are timed together. Test trace output is included and the batch emits one completion instead of two. Measurements exclude process launch, compilation and result checking. Driver caches were left intact.

- Packed initialization encodes the right operand to FP8 and allocates the destination. Ordinary source matrices already exist. The one-row input is 1 × 1024 × 1024.
- Pointwise initialization fills 1,048,576 inputs and offsets. The fused 128³ workload fills its matrix and bias. Each execution allocates its output.
- The resident programs upload two square matrices, allocate two outputs and compute (A × B) × B. Execution includes both multiplications. Readback and result validation occur outside the timers.
- Peak is process maximum RSS through scope exit. Retained is RSS after workload-owned values drop and before trimming. CSV fields also include post-trim RSS, live resident storage, staging and decoded bytes at each phase. Process RSS includes allocator and driver overhead but cannot capture all device memory. Small differences can reflect allocator and scheduling noise.
- Scalar allows scalar accumulation only. Vector denies SME and GPU. CPU denies GPU. The no_sme policy denies SME2. Auto allows all. The last two policies force SME2 or GPU. These are capability masks on one Mac, not estimates for other hardware.

## Reproduce

Save the old release compiler as build/special-before/tinfold alongside its lib directory. Build the current release compiler before running these commands from the worktree root.

```sh
python3 benchmarks/tensor/specialize.py --build before
python3 benchmarks/tensor/specialize.py --build after
python3 benchmarks/tensor/specialize.py > benchmarks/tensor/results/specialize.csv
python3 benchmarks/tensor/specialize_report.py > build/specialization-tables.md
```

## Release binary sizes

| Program | Executable bytes | Reduction | Metal bytes | Reduction |
|---|---:|---:|---:|---:|
| Packed FP8 | 175,880 → 175,864 | 0.01% | 22,424 → 13,968 | 37.71% |
| Pointwise | 175,192 → 158,088 | 9.76% | 22,424 → 10,220 | 54.42% |
| Fused FP32 matrix product | 175,256 → 141,640 | 19.18% | 22,424 → 5,944 | 73.49% |
| Resident pair | 175,752 → 159,224 | 9.40% | 22,424 → 10,152 | 54.73% |

## 64³ FP8

| Policy | Last path after | Init ms | First ms | Repeat ms | Speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | decoded | 0.103 → 0.017 | 0.070 → 0.196 | 0.043 → 0.043 | 1.00× | 5.88 → 5.86 | 5.88 → 5.86 |
| vector | decoded | 0.007 → 0.008 | 0.018 → 0.019 | 0.008 → 0.008 | 1.00× | 5.88 → 5.88 | 5.88 → 5.88 |
| cpu | packed-sme2 | 0.007 → 0.007 | 0.012 → 0.011 | 0.005 → 0.005 | 1.00× | 5.86 → 5.84 | 5.86 → 5.84 |
| no_sme | decoded | 0.007 → 0.007 | 0.019 → 0.018 | 0.008 → 0.008 | 1.00× | 5.89 → 5.86 | 5.89 → 5.86 |
| auto | packed-sme2 | 0.007 → 0.008 | 0.011 → 0.011 | 0.005 → 0.005 | 1.00× | 5.86 → 5.84 | 5.86 → 5.84 |
| sme2 | packed-sme2 | 0.007 → 0.008 | 0.012 → 0.011 | 0.005 → 0.005 | 1.00× | 5.86 → 5.84 | 5.86 → 5.84 |
| gpu | packed-metal | 0.007 → 0.007 | 29.436 → 27.103 | 0.547 → 0.336 | 1.63× | 13.52 → 13.52 | 13.52 → 13.52 |

## 256³ FP8

| Policy | Last path after | Init ms | First ms | Repeat ms | Speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | decoded | 0.081 → 0.110 | 2.822 → 2.772 | 2.777 → 2.768 | 1.00× | 7.00 → 7.00 | 7.00 → 7.00 |
| vector | decoded | 0.090 → 0.083 | 0.517 → 0.516 | 0.469 → 0.477 | 0.98× | 7.02 → 6.98 | 7.02 → 6.98 |
| cpu | decoded | 0.084 → 0.084 | 0.098 → 0.089 | 0.041 → 0.043 | 0.95× | 7.00 → 6.98 | 7.00 → 6.98 |
| no_sme | decoded | 0.088 → 0.082 | 0.517 → 0.521 | 0.470 → 0.469 | 1.00× | 7.02 → 7.00 | 7.02 → 7.00 |
| auto | decoded | 0.084 → 0.084 | 0.088 → 0.096 | 0.041 → 0.043 | 0.95× | 7.00 → 6.98 | 7.00 → 6.98 |
| sme2 | decoded | 0.082 → 0.084 | 0.086 → 0.088 | 0.041 → 0.040 | 1.02× | 7.02 → 6.98 | 7.02 → 6.98 |
| gpu | packed-metal | 0.084 → 0.084 | 36.730 → 33.063 | 0.714 → 0.721 | 0.99× | 14.61 → 14.55 | 14.61 → 14.55 |

## 512³ FP8

| Policy | Last path after | Init ms | First ms | Repeat ms | Speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | decoded | 0.339 → 0.372 | 24.175 → 24.964 | 25.429 → 23.953 | 1.06× | 10.38 → 10.36 | 10.38 → 10.36 |
| vector | decoded | 0.340 → 0.330 | 4.263 → 4.554 | 4.145 → 4.239 | 0.98× | 10.38 → 10.36 | 10.38 → 10.36 |
| cpu | decoded | 0.320 → 0.327 | 0.538 → 0.478 | 0.293 → 0.292 | 1.00× | 10.38 → 10.36 | 10.38 → 10.36 |
| no_sme | packed-metal | 0.337 → 0.346 | 4.491 → 4.544 | 1.688 → 0.771 | 2.19× | 18.02 → 18.00 | 18.02 → 18.00 |
| auto | decoded | 0.321 → 0.338 | 0.462 → 0.478 | 0.283 → 0.283 | 1.00× | 10.38 → 10.36 | 10.38 → 10.36 |
| sme2 | decoded | 0.313 → 0.336 | 0.466 → 0.462 | 0.290 → 0.280 | 1.04× | 10.38 → 10.36 | 10.38 → 10.36 |
| gpu | packed-metal | 0.323 → 0.328 | 32.310 → 30.464 | 0.777 → 0.974 | 0.80× | 17.75 → 17.75 | 17.75 → 17.75 |

## 1 × 1024 × 1024 FP8

| Policy | Last path after | Init ms | First ms | Repeat ms | Speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | decoded | 1.030 → 1.021 | 0.736 → 0.760 | 0.184 → 0.184 | 1.00× | 15.86 → 15.84 | 15.86 → 15.84 |
| vector | packed-vector | 1.018 → 1.039 | 0.186 → 0.185 | 0.175 → 0.174 | 1.01× | 10.83 → 10.81 | 10.83 → 10.81 |
| cpu | packed-vector | 1.126 → 1.021 | 0.185 → 0.183 | 0.175 → 0.174 | 1.01× | 10.83 → 10.81 | 10.83 → 10.81 |
| no_sme | packed-vector | 1.034 → 1.555 | 0.182 → 0.384 | 0.187 → 0.175 | 1.07× | 10.83 → 10.83 | 10.83 → 10.83 |
| auto | packed-vector | 1.021 → 1.065 | 0.183 → 0.202 | 0.174 → 0.175 | 0.99× | 10.83 → 10.83 | 10.83 → 10.83 |
| sme2 | packed-sme2 | 1.126 → 1.051 | 0.235 → 0.214 | 0.182 → 0.182 | 1.00× | 10.83 → 10.83 | 10.83 → 10.83 |
| gpu | packed-metal | 1.030 → 1.023 | 36.252 → 30.173 | 1.250 → 1.238 | 1.01× | 18.50 → 18.47 | 18.50 → 18.47 |

## Scale, bias and ReLU

| Policy | Last path after | Init ms | First ms | Repeat ms | Speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | scale-bias-relu | 0.794 → 0.914 | 0.434 → 0.498 | 0.335 → 0.340 | 0.99× | 17.80 → 17.81 | 13.78 → 13.80 |
| vector | scale-bias-relu | 0.748 → 0.689 | 0.424 → 0.408 | 0.309 → 0.332 | 0.93× | 17.81 → 17.81 | 13.80 → 13.80 |
| cpu | scale-bias-relu | 0.939 → 0.789 | 0.491 → 0.517 | 0.347 → 0.344 | 1.01× | 17.81 → 17.81 | 13.80 → 13.80 |
| no_sme | scale-bias-relu | 0.856 → 0.870 | 0.421 → 0.456 | 0.347 → 0.352 | 0.99× | 17.81 → 17.81 | 13.80 → 13.80 |
| auto | scale-bias-relu | 0.834 → 0.801 | 0.373 → 0.398 | 0.300 → 0.320 | 0.94× | 17.80 → 17.81 | 13.78 → 13.80 |
| sme2 | scale-bias-relu | 0.803 → 0.740 | 0.516 → 0.472 | 0.370 → 0.355 | 1.04× | 17.81 → 17.81 | 13.80 → 13.80 |
| gpu | scale-bias-relu | 0.791 → 0.831 | 45.609 → 32.335 | 0.940 → 0.884 | 1.06× | 25.44 → 25.41 | 21.42 → 21.39 |

## Fused FP32 matrix product

| Policy | Last path after | Init ms | First ms | Repeat ms | Speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | scalar | 0.019 → 0.019 | 1.111 → 1.034 | 1.086 → 1.050 | 1.03× | 5.94 → 5.89 | 5.86 → 5.81 |
| vector | vector | 0.009 → 0.008 | 0.066 → 0.070 | 0.059 → 0.064 | 0.92× | 5.94 → 5.88 | 5.86 → 5.80 |
| cpu | sme2 | 0.008 → 0.008 | 0.019 → 0.019 | 0.013 → 0.013 | 1.00× | 5.94 → 5.88 | 5.86 → 5.80 |
| no_sme | vector | 0.008 → 0.009 | 0.066 → 0.070 | 0.058 → 0.064 | 0.91× | 5.92 → 5.89 | 5.84 → 5.81 |
| auto | sme2 | 0.008 → 0.008 | 0.019 → 0.018 | 0.012 → 0.014 | 0.86× | 5.94 → 5.88 | 5.86 → 5.80 |
| sme2 | sme2 | 0.009 → 0.009 | 0.019 → 0.041 | 0.013 → 0.013 | 1.00× | 5.92 → 5.88 | 5.84 → 5.80 |
| gpu | gpu | 0.008 → 0.008 | 31.077 → 35.195 | 0.569 → 0.554 | 1.03× | 13.42 → 13.31 | 13.34 → 13.23 |

## Two 256³ products

| Policy | Last path after | Init ms | First ms | Repeat ms | Speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | scalar | 0.095 → 0.079 | 21.542 → 20.282 | 20.520 → 20.301 | 1.01× | 7.06 → 7.05 | 7.06 → 7.05 |
| vector | vector | 0.082 → 0.084 | 0.959 → 0.988 | 0.946 → 0.967 | 0.98× | 7.05 → 7.05 | 7.05 → 7.05 |
| cpu | sme2 | 0.104 → 0.074 | 0.082 → 0.082 | 0.077 → 0.078 | 0.99× | 7.05 → 7.05 | 7.05 → 7.05 |
| no_sme | vector | 0.075 → 0.078 | 0.948 → 1.022 | 1.048 → 1.014 | 1.03× | 7.02 → 7.02 | 6.02 → 6.02 |
| auto | sme2 | 0.077 → 0.079 | 0.082 → 0.085 | 0.082 → 0.083 | 0.99× | 7.02 → 7.02 | 6.02 → 6.02 |
| sme2 | sme2 | 0.079 → 0.086 | 0.081 → 0.088 | 0.077 → 0.082 | 0.94× | 7.05 → 7.05 | 7.05 → 7.05 |
| gpu | automatic-batch | 0.112 → 0.077 | 32.978 → 28.881 | 1.317 → 0.603 | 2.18× | 14.62 → 14.59 | 13.62 → 13.59 |

## Two 512³ products

| Policy | Last path after | Init ms | First ms | Repeat ms | Speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | scalar | 0.338 → 0.356 | 196.947 → 193.870 | 225.857 → 209.510 | 1.08× | 10.77 → 10.78 | 9.75 → 9.73 |
| vector | vector | 0.302 → 0.334 | 8.606 → 8.582 | 9.571 → 8.743 | 1.09× | 10.80 → 10.80 | 10.80 → 10.80 |
| cpu | sme2 | 0.313 → 0.334 | 0.639 → 0.651 | 0.582 → 0.567 | 1.03× | 10.80 → 10.80 | 10.80 → 10.80 |
| no_sme | automatic-batch | 35.606 → 37.823 | 4.515 → 4.191 | 1.248 → 1.047 | 1.19× | 18.39 → 18.36 | 18.39 → 18.36 |
| auto | sme2 | 29.902 → 0.286 | 0.606 → 0.620 | 0.555 → 0.549 | 1.01× | 17.59 → 10.78 | 13.59 → 6.78 |
| sme2 | sme2 | 0.319 → 0.299 | 0.628 → 0.616 | 0.547 → 0.557 | 0.98× | 10.80 → 10.80 | 10.80 → 10.80 |
| gpu | automatic-batch | 34.798 → 27.270 | 4.831 → 3.024 | 0.963 → 0.891 | 1.08× | 18.36 → 18.30 | 18.36 → 18.30 |
