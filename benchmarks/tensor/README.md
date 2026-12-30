# Tensor performance and verification

See [paged KV measurements](KV-MEMORY.md) for quantized Qwen memory, throughput and parity checks.

See [decoder rows and resident attention](ROWS.md) for prompt batches, GPU residency and SwiGLU fusion.

See [sparse execution](SPARSE.md) for routed projections and tied embedding lookup.

See [grouped attention](ATTENTION.md) for causal attention at short, half and full context across all seven policies.

See [decoder projections](DECODE.md) for one- and four-row products at three models’ actual dimensions.

See [automatic batching and specialized binaries](SPECIALIZATION.md) for release sizes and execution costs across all policies.

See [memory budgets and execution costs](MEMORY.md) for process peaks, retained memory, cache eviction and the runtime budget comparison.

See [programmatic dispatch](../../docs/TENSOR-EXECUTION.md#programmatic-backend-selection) for runtime masks and strict plans. See [native tensor timings](NATIVE.md) for the current packed, fused and resident paths across all seven policies.

See [packed precision, blocking, fusion and row kernels](PHASES.md) for Phase 2 and 3 performance, allocation checks and numerical tests.

See [automatic, staged and explicit storage](RESIDENCY.md) for the current comparison and reproduction commands.

Run from the worktree root on arm64 macOS with an Xcode toolchain that supports SME2 and Metal.

```sh
python3 benchmarks/tensor/verify.py build/release2/tinfold
python3 benchmarks/tensor/run.py > build/tensor.csv
```

See [resident storage and warmup](#resident-storage-and-warmup) for the latest measurements and [preparation and plan costs](#preparation-and-plan-costs) for the three execution modes. The earlier kernel and size measurements below predate preparation support.

## What the expression costs

The [Tinfold example](../../examples/tensor_matmul.tin) computes a product with a column bias and ReLU directly into its destination. With automatic residency, the release build produced **141,152 bytes** and a direct call to the same checked library entry produced **141,136 bytes**. The preceding explicit-residency build of the comprehension was 123,616 bytes, a difference of 17,536 bytes including alignment and metadata. Each had one call to `tf_tensor_product` with matching instructions around the call. The current embedded library is 5,944 bytes. Executable sizes include alignment, metadata and signing. The library is shared across product sizes and epilogues.

[verify.py](verify.py) reproduces this comparison and checks that the production binary omits the test environment names and Metal source-loading selector. It also runs forced paths, exercises automatic selection on a 512 × 512 identity product, checks invalid masks and verifies fallback for a nonzero subnormal result. An unavailable forced backend exits 2. Only the test build reads these variables.

In an earlier size experiment before resident storage I relinked identical Tinfold and runtime objects with CPU kernels alone and then with the Metal path included. The CPU build used a temporary stub for GPU execution with the GPU capability disabled. Both ran the example. The executable grew from 104,824 to 122,280 bytes (+17,456 bytes, 16.7%). Its mapped text segment grew by one 16 KiB page. This measures the whole GPU implementation, including host API bindings and alignment. The ordinary elementwise example linked only libSystem. The fused binary contained both vector FMA and streaming matrix outer-product instructions.

The comparison isolates the cost of the syntax for this expression. Both versions still validate shapes, strides and overlap, select a backend and execute it. The benchmark below measures the native selector and kernel after layout preflight. It excludes the Tinfold caller, result allocation, process launch and reference computation. General elementwise expressions still use checked loops.

## Shader build comparison

[Historical measurements](results/shader-comparison.csv) compare the original runtime source build (`tbench`) with the first embedded version (`staticbench`) on the same M5 Max. Both used the earlier shader. Seven fresh processes per configuration ran in alternating order. Each value below is the median across processes. Driver caches were left intact. First use includes device setup, pipeline creation, copies and one fused product. Warm measurements include submission, copies and synchronization.

| Square dimension | Source first, ms | Embedded first, ms | Source warm, ms | Embedded warm, ms |
|---:|---:|---:|---:|---:|
| 128 | 48.36 | 61.83 | 0.72 | 0.73 |
| 512 | 80.02 | 79.57 | 2.24 | 2.72 |
| 1024 | 50.02 | 52.59 | 7.75 | 10.36 |

Embedding grew the original native benchmark from 71,832 to 72,040 bytes. At 1024 the median peak RSS changed from 43,548,672 to 43,450,368 bytes. The data show no consistent startup improvement. Warm medians were slower in this sample. The timing spread and shared system load limit attribution. The reason to embed is to remove runtime source compilation and its failure modes. Metal still creates a device pipeline on demand. The historical source compiler path is absent from the current code.

## Current kernel sweep

[run.py](run.py) builds [bench.mm](bench.mm) with the runtime and embedded shader, using test masks without per-call logging. Each row runs in a new process with deterministic FP32 inputs. The first call is timed separately. The median and nearest-rank p95 come from 11 warm batches, so p95 is the maximum batch time. Each batch averages 1 to 500 calls depending on size. Every output bit is compared with ordered scalar FMA through 20 million terms and the baseline SIMD path for larger products. Above 1024 the sweep skips the two slowest policies.

| Policy | Capability change |
|---|---|
| scalar | Allow only scalar |
| vector | Disable GPU and matrix instructions |
| cpu | Disable GPU |
| no_sme | Disable matrix instructions |
| auto | Allow all usable implementations |
| sme2, gpu | Force a backend or report unavailable |

A mask simulates missing capabilities on one host. It cannot reproduce the memory bandwidth, cache sizes or power limits of another machine. Decisions use the [current thresholds](../../docs/TENSOR-EXECUTION.md#current-implementation).

### M5 Max observations

The [104-row sweep](results/m5-max.csv) ran after the parallel compiler evals stopped. Every configuration matched its reference. The table shows FP32 product plus bias and ReLU in milliseconds. CPU-only means GPU disabled. At these dimensions the CPU path selected SME2.

| Dimension | CPU first | Auto first | CPU warm | GPU forced warm | Auto warm | Auto backend |
|---:|---:|---:|---:|---:|---:|---|
| 512 | 0.37 | 0.35 | 0.315 | 1.224 | 0.306 | SME2 |
| 1024 | 2.55 | 2.67 | 2.313 | 3.400 | 2.300 | SME2 |
| 1536 | 11.43 | 81.16 | 10.667 | 5.141 | 7.325 | GPU |
| 2048 | 56.34 | 52.39 | 57.830 | 10.357 | 10.474 | GPU |

At 1024 the scalar-only median was 1,136.60 ms, baseline SIMD took 38.88 ms and disabling SME2 alone selected the GPU at 2.81 ms. At 2048 automatic execution was 5.52× as fast as CPU-only on repeated fused products. At 1536 the first call took about 70 ms longer on the GPU, with a 3.34 ms saving per warm call. For this sample it took roughly 22 products to break even. The selector has no advance knowledge of reuse.

Forced and automatic rows use separate processes. When they select the same kernel, differences include clock and load variability. The cold figure is the first call in that process, with no attempt to clear driver caches. This sweep establishes a crossover on this host for these shapes. A production policy still needs measurements of rectangular cases and startup-sensitive workloads.

## Preparation and plan costs

Run from the worktree root with the same toolchain as above.

```sh
python3 benchmarks/tensor/modes.py > build/modes.csv
python3 benchmarks/tensor/modes.py --startup > build/startup.csv
```

The [policy sweep](results/modes.csv) contains 256 fresh processes, with plain and fused products and all seven capability policies. The sweep covers 65×71×83 and square dimensions 512, 1024, 1536 and 2048. Scalar-only runs stop at 512. [Startup samples](results/startup.csv) repeat the unrestricted fused cases seven times in rotating mode order. All first and final outputs passed a bitwise comparison with the same references as the kernel sweep.

The native harness times the checked descriptor entry shared by Tinfold and the runtime. It excludes input generation, Tinfold workload construction and result allocation. Test masks are enabled with logging suppressed. The first measurement includes any on-demand setup. A single untimed call after readiness primes the steady-state backend, followed by 11 timed batches. Each warm cell below is a median of per-process medians. The driver cache was left intact.

- **Submit** measures caller time in preparation or plan construction. Automatic does no separate setup.
- **Ready** measures elapsed time from setup start until the worker finishes reservation or synchronous setup returns. Immediate execution can contend with the worker for the same buffer lock. For automatic execution the setup cost is included in the first call.
- **First** measures execution after submit, or after reservation in the ready case. The ready case deliberately waits in the harness to model sufficient lead time.
- **Total** measures elapsed time to the first result including setup and any wait. Readiness can occur later if the CPU finishes before the GPU is ready. Each column is summarized independently.

### Unrestricted fused products on M5 Max

All times are milliseconds. Each row summarizes seven processes.

| Dimension | Mode | First → warm | Submit | Ready | First | Total | Warm |
|---:|---|---|---:|---:|---:|---:|---:|
| 1024 | Automatic | sme2 → sme2 | — | — | 2.723 | 2.723 | 2.353 |
| 1024 | Prepared, immediate | sme2 → sme2 | 0.005 | 0.005 | 2.503 | 2.508 | 2.328 |
| 1024 | Prepared, ready | sme2 → sme2 | 0.006 | 0.006 | 2.588 | 2.597 | 2.336 |
| 1024 | Explicit plan | sme2 → sme2 | 0.006 | 0.006 | 2.568 | 2.575 | 2.303 |
| 1536 | Automatic | gpu → gpu | — | — | 42.301 | 42.301 | 4.841 |
| 1536 | Prepared, immediate | sme2 → gpu | 0.036 | 24.826 | 9.267 | 9.315 | 4.833 |
| 1536 | Prepared, ready | gpu → gpu | 0.034 | 23.664 | 17.532 | 41.201 | 4.832 |
| 1536 | Explicit plan | gpu → gpu | 26.084 | 26.084 | 19.183 | 44.033 | 4.877 |
| 2048 | Automatic | gpu → gpu | — | — | 52.071 | 52.071 | 10.411 |
| 2048 | Prepared, immediate | gpu → gpu | 0.043 | 49.715 | 49.665 | 49.717 | 10.571 |
| 2048 | Prepared, ready | gpu → gpu | 0.039 | 24.897 | 25.803 | 50.745 | 10.303 |
| 2048 | Explicit plan | gpu → gpu | 23.858 | 23.858 | 27.995 | 51.379 | 10.427 |

**Interpretation.** At 1536, starting immediately after the hint produced a first result on SME2 in 9.315 ms including submission, about 4.5× faster than 42.301 ms for automatic GPU setup. All seven prepared runs switched to the GPU for steady-state work. At 2048, even an immediate prepared call used the GPU. Starting setup while loading data can hide about 25 ms there. Waiting solely for setup offers little benefit. Explicit plans provided predictable placement of the setup cost without a consistent warm throughput advantage.

**Static input.** An arm64 release build containing only the 2048 bound, the two operation names from the [example](../../examples/tensor_plans.tin) and the preparation call produced 122,120 bytes with and without explicit `comptime`. Both emitted the same immediate bound and operation flags at the native call. The invalid rank fixture demonstrates the benefit of checking constant inputs during compilation.

### All policies at 512, fused

Each cell shows setup submission / first execution / warm median in milliseconds, from one fresh process. For the prepared column execution starts immediately. These are individual observations, so small differences should not be interpreted as dispatch overhead.

| Policy | Automatic | Prepared | Explicit plan |
|---|---|---|---|
| scalar | 0.000 / 91.350 / 101.409 | 0.008 / 98.404 / 99.330 | 0.007 / 99.346 / 93.630 |
| vector | 0.000 / 3.608 / 3.505 | 0.003 / 3.562 / 3.665 | 0.003 / 3.638 / 3.894 |
| cpu | 0.000 / 0.327 / 0.303 | 0.005 / 0.307 / 0.291 | 0.004 / 0.307 / 0.291 |
| no_sme | 0.000 / 30.843 / 1.035 | 0.019 / 4.148 / 1.110 | 21.520 / 2.268 / 0.504 |
| auto | 0.000 / 0.319 / 0.275 | 0.003 / 0.291 / 0.277 | 0.005 / 0.298 / 0.276 |
| sme2 | 0.000 / 0.292 / 0.276 | 0.004 / 0.290 / 0.276 | 0.002 / 0.288 / 0.276 |
| gpu | 0.000 / 24.846 / 1.069 | 0.019 / 24.523 / 0.801 | 21.216 / 2.685 / 1.114 |

## Resident storage and warmup

Use the [resident example](../../examples/tensor_resident.tin) and [API notes](../../docs/TENSOR-EXECUTION.md#resident-fp32-matrices) to choose a storage mode. The following historical results predate automatic shared storage.

The [198-case sweep](results/storage.csv) measures square FP32 multiplication with bias and ordered ReLU at 65, 512, 1024, 1536 and 2048, using the seven policies above. Scalar-only stops at 1024. [84 startup trials](results/storage-startup.csv) rotate the six configurations in fresh processes on the unrestricted M5 Max. No driver caches were cleared. These runs used the native checked descriptor ABI. Input generation, reference calculation, Tinfold caller code, release and process startup are excluded. The first and final outputs matched the ordered reference bit for bit. Each resident case released all handles.

**Reading the timings.** Submit is the time the preparation call takes to return. Ready is elapsed time since submission began until the worker finishes, including submit. The harness waits before uploading to isolate these costs. Resident upload includes allocation, staging two inputs and bias, and creating a zero output. Without preparation, device setup can appear here. First measures a synchronous product including completion. Host calls include staging and result copies. Resident calls bind existing buffers. Readback is the separate first download. Total measures start to the first CPU-visible result, including all setup and waits. Warm measures repeated calls reusing inputs and output, with one final download outside the timer. The warm median uses 11 batches, or 3 for scalar at 1024. Columns are independent medians in milliseconds. A dash means no separate step.

### Unrestricted M5 Max, seven processes per row

| Size | Warmup | Storage | Submit | Ready | Upload | First | Readback | Total | Warm |
|---:|---|---|---:|---:|---:|---:|---:|---:|---:|
| 1536 | none | host | — | — | — | 56.894 | — | 56.894 | 6.055 |
| 1536 | none | resident | — | — | 43.867 | 17.976 | 1.351 | 63.737 | 4.658 |
| 1536 | light | host | 0.053 | 31.986 | — | 20.626 | — | 52.017 | 5.062 |
| 1536 | light | resident | 0.048 | 29.397 | 2.427 | 16.274 | 0.600 | 49.798 | 4.354 |
| 1536 | full | host | 0.050 | 63.977 | — | 8.112 | — | 74.040 | 6.098 |
| 1536 | full | resident | 0.061 | 68.950 | 2.957 | 5.626 | 1.055 | 79.942 | 4.281 |
| 2048 | none | host | — | — | — | 75.080 | — | 75.080 | 13.282 |
| 2048 | none | resident | — | — | 46.304 | 28.696 | 2.033 | 80.938 | 10.428 |
| 2048 | light | host | 0.069 | 38.005 | — | 31.257 | — | 68.802 | 11.913 |
| 2048 | light | resident | 0.060 | 43.116 | 5.203 | 26.606 | 3.075 | 92.986 | 10.814 |
| 2048 | full | host | 0.070 | 70.412 | — | 17.950 | — | 89.099 | 12.392 |
| 2048 | full | resident | 0.057 | 69.144 | 6.396 | 12.869 | 2.355 | 89.218 | 10.716 |

### Capability masks at 512

Each cell reports **initialization / first call / warm** in milliseconds from one process. Initialization combines readiness and any upload. Readback is excluded from this compact table and included in the raw totals. Policies simulate missing features on one machine. Different process load and clocks can dominate short measurements.

| Policy | Storage | None | Light | Full |
|---|---|---|---|---|
| scalar | host | 0.000 / 218.726 / 96.043 | 0.004 / 96.364 / 105.853 | 0.011 / 110.527 / 98.057 |
| scalar | resident | 0.222 / 93.565 / 103.404 | 0.276 / 113.591 / 111.202 | 0.261 / 95.192 / 94.786 |
| vector | host | 0.000 / 4.018 / 4.026 | 0.006 / 4.219 / 4.152 | 0.005 / 4.169 / 4.224 |
| vector | resident | 0.264 / 4.116 / 4.217 | 0.244 / 4.017 / 4.179 | 0.220 / 4.213 / 4.016 |
| cpu | host | 0.000 / 0.311 / 0.286 | 0.005 / 0.289 / 0.283 | 0.005 / 0.314 / 0.278 |
| cpu | resident | 0.214 / 0.291 / 0.280 | 0.238 / 0.296 / 0.281 | 0.234 / 0.302 / 0.283 |
| no_sme | host | 0.000 / 33.985 / 0.670 | 29.963 / 2.216 / 0.786 | 36.605 / 0.798 / 0.977 |
| no_sme | resident | 28.884 / 2.309 / 0.696 | 33.113 / 2.385 / 0.694 | 32.770 / 0.866 / 0.752 |
| auto | host | 0.000 / 0.359 / 0.301 | 0.007 / 0.368 / 0.295 | 0.006 / 0.314 / 0.282 |
| auto | resident | 28.490 / 0.318 / 0.296 | 29.383 / 0.312 / 0.278 | 25.969 / 0.293 / 0.284 |
| sme2 | host | 0.000 / 0.334 / 0.285 | 0.004 / 0.292 / 0.278 | 0.006 / 0.316 / 0.276 |
| sme2 | resident | 0.224 / 0.301 / 0.282 | 0.211 / 0.294 / 0.278 | 0.208 / 0.293 / 0.283 |
| gpu | host | 0.000 / 28.038 / 0.847 | 27.800 / 2.388 / 0.775 | 40.702 / 1.086 / 0.811 |
| gpu | resident | 40.659 / 2.260 / 0.827 | 29.466 / 2.190 / 0.746 | 39.026 / 0.695 / 0.680 |

**Choosing a mode.** At 1536, full warmup with resident buffers brought the median first execution down from 16.27 ms with light preparation to 5.63 ms. The seven full-warmup runs ranged from 4.34 to 10.06 ms. The corresponding warm median was 4.28 ms. At 2048 the median first execution fell from 26.61 to 12.87 ms. Full warmup takes time and energy. Use it when initialization can happen in advance of a latency-sensitive burst. It offered little consistent benefit once both paths were warm.

For the 1536 case, waiting for all setup and downloading the first result took 79.94 ms with full preparation versus 49.80 ms with light preparation. Small CPU products can also incur unnecessary cost from explicit residency. At 512 the unrestricted resident upload initialized Metal even though SME2 executed the product. Prefer ordinary views when the inputs and consumer are on the CPU. Residency is most useful when inputs are reused or intermediate values stay on the device. These measurements cover repeats of the same product. A chain may additionally scan an intermediate for FP32 eligibility before reuse.


## Metal GEMM

Run the [standalone comparison](gemm_bench.mm) from the repository root with
the Xcode Metal toolchain. It uses the same embedded shaders as inference.

```sh
PYTHONPATH=benchmarks/tensor python3 -c 'from run import build; build("gemm_bench")'
build/gemm_bench
```

The harness compares the baseline and tiled entry points directly for
FP32 with bias and ReLU and for resident BF16 with range checking. Each
ordered pair uses identical inputs and must agree bitwise. Eligible BF16
cases also exercise the SIMD matrix kernel. Its maximum absolute error is
reported separately, with a limit of 1e-4 times (1 + absolute reference).
The harness rotates order, discards one round and reports median GPU
microseconds per dispatch over five rounds. Each sample batches 2–12 equal products. Operand bytes count
logical input loads before caching, excluding bias, outputs and threadgroup
traffic. See [end-to-end measurements](../../examples/llm/PERFORMANCE.md#cooperative-metal-gemm).
