# Native tensor execution on M5 Max

[All process samples and individual dispatches](results/native.csv) · [Workloads](native.tin) · [Driver](native.py) · [Backend checks](verify.py)

Each timing reads **before → after** in milliseconds. Speedup is earlier repeated time divided by current repeated time. Values below 1 indicate slower execution. Backend arrows indicate a change between first and repeated execution. The seven configurations use test masks on one machine. They do not reproduce the memory bandwidth, cache sizes or timing of other chips.

## Findings

Automatic selection used direct SME2 for the 64³ packed product and decoded reuse on SME2 for 256³ and 512³. Repeated time fell by 53× and 57× on the two larger squares. On 512³ with SME2 masked, vector CPU completed the first product in 5.098 ms while Metal prepared. Repeated calls ran on the GPU at 1.853 ms. Forcing GPU immediately took 33.671 ms on the first call. CPU and GPU did not split one multiplication.

The fused 128³ product improved from 1.112 to 0.014 ms per repeated call. Scale, bias and ReLU alone changed from 0.346 to 0.339 ms, too little to claim a material improvement. Its median initialization and first call both increased. Scalar-only square products regressed against earlier portable loops that could use SIMD. Forcing GPU also slowed down the single-row and pointwise workloads.

For two resident products, automatic initialization fell from 30.978 to 0.076 ms by skipping unused Metal setup. Forced GPU batching improved repeated execution from 0.914 to 0.559 ms. Forced GPU first-call latency rose from 2.401 to 32.556 ms as device setup moved out of initialization. The combined startup measurements show no guaranteed cold GPU speedup. Use a GPU plan or warmup when the program knows that it will require GPU execution. Programmatic policy setup took a median 0.007 ms across 245 processes. It does not initialize a GPU by itself.

## Measurement

Five fresh processes per workload, policy and version, alternating the build order between trials. The before and after builds use release mode with test controls. The third build uses production release mode and the typed runtime controls, with equivalent backend tracing enabled. The earlier compiler, standard library and runtime were saved together before the changes. Both compile the same source except that two resident calls replace the new pair operation in the earlier build. The driver changes only the clock divisor in isolated runtime copies to record sub-millisecond samples. Test trace overhead is included. Startup excludes executable launch, shader build time and compiler time. The system driver cache was left intact.

Initialization and first call are medians across processes. Repeated execution is the median across processes of each process’s median for calls 12–16. The CSV retains all 16 calls to show transition costs. First call includes any lazy setup and cache population. Every GPU call waits for completion. Validation occurs outside timed intervals. These deterministic, exactly representable inputs test execution speed and correctness, not quantization error.

- Packed cases time RHS encoding and output allocation during initialization. The source FP32 matrices already exist. Products reuse that RHS and destination with a 16 × 32 × 64 scheduling hint. The 64³ case exercises direct SME2 decoding. The two larger squares exercise expansion and cached reuse. The row case exercises streaming FP8 on vector CPU.
- Fusion initialization allocates and fills inputs. Each execution includes allocating the fresh result. The two fused patterns have a native specialization. General fused regions still use the checked loop lowering.
- Resident initialization uploads two inputs and creates two zero outputs. Execution computes (A × B) × B and retains the intermediate. Readback is outside timing. Only the GPU path combines dispatches into one submission. Small matrices defer Metal binding, so forced GPU startup can shift from initialization to first call. Compare both costs together.
- Earlier packed and fused workloads ran portable compiled loops regardless of the mask. Earlier resident calls already honored the masks. A portable result under a forced policy is a workload baseline, not a measurement of that backend. Scalar policy selects scalar accumulation, and block decoding can use SIMD. The vector policy disables SME and GPU, CPU disables GPU, no_sme disables SME2, auto permits all, and sme2 and gpu force the named backend.

The standalone release build of [tensor_matmul.tin](../../examples/tensor_matmul.tin) grew from 141,152 to 174,400 bytes (+23.6%). Its embedded Metal library grew from 5,944 to 22,424 bytes. The native test verified that a program with only ordinary checked loops still omits Metal. The decode cache can retain up to 8,388,608 floats plus a packed snapshot on each side per thread, subject to vector capacity. Cache hits compare source contents on every call.

## Reproduce

From the worktree root after building the release compiler, supply a saved baseline directory containing the earlier tinfold executable and lib tree. Omit the before option for a current-only run. The runtime variant includes [the programmatic policies](native_policy.tin.inc).

```sh
python3 benchmarks/tensor/verify.py
python3 benchmarks/tensor/native.py --before build/six-before --after --runtime --trials 5 > build/native.csv
```

## FP8 RHS, 64³

| Policy | Earlier path | Current path | Init (ms) | First (ms) | Repeated (ms) | Repeated speedup |
|---|---|---|---:|---:|---:|---:|
| scalar | portable | scalar | 0.006 → 0.006 | 0.031 → 0.055 | 0.030 → 0.043 | 0.70× |
| vector | portable | vector | 0.006 → 0.006 | 0.031 → 0.021 | 0.031 → 0.008 | 3.88× |
| cpu | portable | sme2 | 0.006 → 0.006 | 0.031 → 0.016 | 0.031 → 0.005 | 6.20× |
| no_sme | portable | vector | 0.006 → 0.006 | 0.032 → 0.020 | 0.032 → 0.008 | 4.00× |
| auto | portable | sme2 | 0.006 → 0.006 | 0.033 → 0.015 | 0.032 → 0.005 | 6.40× |
| sme2 | portable | sme2 | 0.006 → 0.006 | 0.031 → 0.014 | 0.031 → 0.005 | 6.20× |
| gpu | portable | gpu | 0.006 → 0.006 | 0.031 → 32.998 | 0.030 → 0.337 | 0.09× |

## FP8 RHS, 256³

| Policy | Earlier path | Current path | Init (ms) | First (ms) | Repeated (ms) | Repeated speedup |
|---|---|---|---:|---:|---:|---:|
| scalar | portable | scalar | 0.080 → 0.080 | 2.172 → 2.839 | 2.097 → 3.199 | 0.66× |
| vector | portable | vector | 0.085 → 0.084 | 2.143 → 0.547 | 2.132 → 0.496 | 4.30× |
| cpu | portable | sme2 | 0.083 → 0.089 | 2.177 → 0.093 | 2.128 → 0.044 | 48.36× |
| no_sme | portable | vector | 0.086 → 0.085 | 2.143 → 0.548 | 2.601 → 0.504 | 5.16× |
| auto | portable | sme2 | 0.089 → 0.126 | 2.148 → 0.098 | 2.235 → 0.042 | 53.21× |
| sme2 | portable | sme2 | 0.087 → 0.083 | 2.215 → 0.089 | 2.128 → 0.044 | 48.36× |
| gpu | portable | gpu | 0.084 → 0.084 | 2.130 → 33.122 | 2.129 → 0.715 | 2.98× |

## FP8 RHS, 512³

| Policy | Earlier path | Current path | Init (ms) | First (ms) | Repeated (ms) | Repeated speedup |
|---|---|---|---:|---:|---:|---:|
| scalar | portable | scalar | 0.332 → 0.346 | 18.427 → 25.579 | 17.285 → 23.972 | 0.72× |
| vector | portable | vector | 0.337 → 0.340 | 17.643 → 4.529 | 17.397 → 4.101 | 4.24× |
| cpu | portable | sme2 | 0.327 → 0.341 | 16.782 → 0.507 | 17.493 → 0.290 | 60.32× |
| no_sme | portable | vector → gpu | 0.324 → 0.350 | 16.902 → 5.098 | 17.358 → 1.853 | 9.37× |
| auto | portable | sme2 | 0.338 → 0.339 | 17.085 → 0.493 | 17.332 → 0.305 | 56.83× |
| sme2 | portable | sme2 | 0.320 → 0.339 | 17.149 → 0.508 | 17.297 → 0.289 | 59.85× |
| gpu | portable | gpu | 0.330 → 0.345 | 16.638 → 33.671 | 17.860 → 0.764 | 23.38× |

## FP8 RHS, 1 × 1024 × 1024

| Policy | Earlier path | Current path | Init (ms) | First (ms) | Repeated (ms) | Repeated speedup |
|---|---|---|---:|---:|---:|---:|
| scalar | portable | scalar | 1.059 → 1.067 | 0.280 → 0.803 | 0.244 → 0.194 | 1.26× |
| vector | portable | vector | 1.078 → 1.041 | 0.302 → 0.188 | 0.245 → 0.175 | 1.40× |
| cpu | portable | vector | 1.072 → 1.078 | 0.259 → 0.195 | 0.245 → 0.190 | 1.29× |
| no_sme | portable | vector | 1.129 → 1.122 | 0.264 → 0.192 | 0.245 → 0.183 | 1.34× |
| auto | portable | vector | 1.066 → 1.067 | 0.308 → 0.194 | 0.244 → 0.182 | 1.34× |
| sme2 | portable | sme2 | 1.054 → 1.170 | 0.266 → 0.217 | 0.234 → 0.182 | 1.29× |
| gpu | portable | gpu | 1.021 → 1.042 | 0.272 → 36.494 | 0.252 → 1.247 | 0.20× |

## Scale, bias and ReLU, 1,048,576 elements

| Policy | Earlier path | Current path | Init (ms) | First (ms) | Repeated (ms) | Repeated speedup |
|---|---|---|---:|---:|---:|---:|
| scalar | portable | scalar | 0.852 → 0.749 | 0.597 → 0.400 | 0.322 → 0.323 | 1.00× |
| vector | portable | vector | 0.781 → 0.859 | 0.386 → 0.375 | 0.367 → 0.312 | 1.18× |
| cpu | portable | vector | 0.823 → 0.833 | 0.416 → 0.414 | 0.312 → 0.329 | 0.95× |
| no_sme | portable | vector | 0.720 → 0.824 | 0.400 → 0.398 | 0.340 → 0.333 | 1.02× |
| auto | portable | vector | 0.710 → 0.914 | 0.374 → 0.411 | 0.346 → 0.339 | 1.02× |
| sme2 | portable | sme2 | 0.864 → 0.892 | 0.383 → 0.515 | 0.327 → 0.362 | 0.90× |
| gpu | portable | gpu | 0.856 → 0.977 | 0.387 → 31.667 | 0.345 → 0.871 | 0.40× |

## FP32 product, bias and ReLU, 128³

| Policy | Earlier path | Current path | Init (ms) | First (ms) | Repeated (ms) | Repeated speedup |
|---|---|---|---:|---:|---:|---:|
| scalar | portable | scalar | 0.007 → 0.010 | 1.139 → 1.122 | 1.091 → 1.127 | 0.97× |
| vector | portable | vector | 0.008 → 0.010 | 1.132 → 0.071 | 1.134 → 0.058 | 19.55× |
| cpu | portable | sme2 | 0.007 → 0.009 | 1.129 → 0.022 | 1.099 → 0.011 | 99.91× |
| no_sme | portable | vector | 0.008 → 0.011 | 1.096 → 0.071 | 1.098 → 0.060 | 18.30× |
| auto | portable | sme2 | 0.007 → 0.010 | 1.098 → 0.022 | 1.112 → 0.014 | 79.43× |
| sme2 | portable | sme2 | 0.008 → 0.010 | 1.087 → 0.022 | 1.085 → 0.013 | 83.46× |
| gpu | portable | gpu | 0.008 → 0.011 | 1.075 → 36.616 | 1.076 → 0.551 | 1.95× |

## Two dependent resident products, 256³ each

| Policy | Earlier path | Current path | Init (ms) | First (ms) | Repeated (ms) | Repeated speedup |
|---|---|---|---:|---:|---:|---:|
| scalar | scalar | scalar | 0.087 → 0.077 | 22.746 → 20.389 | 20.255 → 22.796 | 0.89× |
| vector | vector | vector | 0.083 → 0.085 | 1.038 → 0.960 | 1.032 → 0.938 | 1.10× |
| cpu | sme2 | sme2 | 0.076 → 0.099 | 0.086 → 0.084 | 0.083 → 0.078 | 1.06× |
| no_sme | vector | vector | 30.036 → 0.077 | 0.991 → 0.993 | 0.981 → 0.959 | 1.02× |
| auto | sme2 | sme2 | 30.978 → 0.076 | 0.097 → 0.085 | 0.096 → 0.084 | 1.14× |
| sme2 | sme2 | sme2 | 0.077 → 0.113 | 0.086 → 0.087 | 0.082 → 0.078 | 1.05× |
| gpu | gpu | gpu | 26.781 → 0.080 | 2.401 → 32.556 | 0.914 → 0.559 | 1.64× |

## Production runtime configuration

These are the same workloads with policy selected by Tinfold code before initialization. Configure includes reading the policy name from an already loaded argument, applying the mask and first-use capability detection. It excludes trace printing for tensor execution. Initialization, first dispatch and repeated dispatch use the same timing boundaries as above. Configure is separate from initialization.

| Workload | Policy | Path | Configure (ms) | Init (ms) | First (ms) | Repeated (ms) |
|---|---|---|---:|---:|---:|---:|
| small | scalar | scalar | 0.006 | 0.008 | 0.075 | 0.043 |
| small | vector | vector | 0.007 | 0.008 | 0.015 | 0.008 |
| small | cpu | sme2 | 0.006 | 0.007 | 0.008 | 0.004 |
| small | no_sme | vector | 0.006 | 0.006 | 0.014 | 0.009 |
| small | auto | sme2 | 0.006 | 0.007 | 0.008 | 0.005 |
| small | sme2 | sme2 | 0.006 | 0.007 | 0.007 | 0.005 |
| small | gpu | gpu | 0.007 | 0.007 | 29.818 | 0.358 |
| square | scalar | scalar | 0.007 | 0.088 | 3.040 | 2.998 |
| square | vector | vector | 0.007 | 0.084 | 0.547 | 0.499 |
| square | cpu | sme2 | 0.008 | 0.088 | 0.087 | 0.044 |
| square | no_sme | vector | 0.008 | 0.088 | 0.547 | 0.518 |
| square | auto | sme2 | 0.008 | 0.084 | 0.088 | 0.045 |
| square | sme2 | sme2 | 0.008 | 0.083 | 0.084 | 0.043 |
| square | gpu | gpu | 0.007 | 0.081 | 31.349 | 0.522 |
| large | scalar | scalar | 0.008 | 0.342 | 23.261 | 23.294 |
| large | vector | vector | 0.008 | 0.339 | 4.358 | 4.284 |
| large | cpu | sme2 | 0.008 | 0.342 | 0.470 | 0.293 |
| large | no_sme | vector → gpu, vector | 0.008 | 0.331 | 5.709 | 1.854 |
| large | auto | sme2 | 0.007 | 0.329 | 0.472 | 0.291 |
| large | sme2 | sme2 | 0.006 | 0.328 | 0.473 | 0.291 |
| large | gpu | gpu | 0.007 | 0.333 | 34.114 | 1.005 |
| row | scalar | scalar | 0.007 | 1.087 | 0.795 | 0.193 |
| row | vector | vector | 0.007 | 1.057 | 0.186 | 0.182 |
| row | cpu | vector | 0.007 | 1.127 | 0.191 | 0.183 |
| row | no_sme | vector | 0.007 | 1.033 | 0.179 | 0.174 |
| row | auto | vector | 0.006 | 1.038 | 0.179 | 0.183 |
| row | sme2 | sme2 | 0.006 | 1.101 | 0.204 | 0.184 |
| row | gpu | gpu | 0.006 | 1.045 | 38.422 | 0.646 |
| fusion | scalar | scalar | 0.007 | 0.766 | 0.411 | 0.302 |
| fusion | vector | vector | 0.007 | 0.814 | 0.396 | 0.327 |
| fusion | cpu | vector | 0.007 | 0.822 | 0.390 | 0.321 |
| fusion | no_sme | vector | 0.007 | 0.880 | 0.413 | 0.337 |
| fusion | auto | vector | 0.007 | 0.712 | 0.446 | 0.362 |
| fusion | sme2 | sme2 | 0.007 | 0.834 | 0.580 | 0.338 |
| fusion | gpu | gpu | 0.010 | 1.375 | 55.598 | 0.882 |
| epilogue | scalar | scalar | 0.007 | 0.008 | 1.065 | 1.038 |
| epilogue | vector | vector | 0.007 | 0.008 | 0.069 | 0.064 |
| epilogue | cpu | sme2 | 0.007 | 0.008 | 0.018 | 0.012 |
| epilogue | no_sme | vector | 0.007 | 0.008 | 0.071 | 0.065 |
| epilogue | auto | sme2 | 0.007 | 0.026 | 0.036 | 0.011 |
| epilogue | sme2 | sme2 | 0.007 | 0.007 | 0.017 | 0.012 |
| epilogue | gpu | gpu | 0.007 | 0.008 | 42.807 | 0.543 |
| pair | scalar | scalar | 0.007 | 0.085 | 20.629 | 21.687 |
| pair | vector | vector | 0.008 | 0.072 | 0.959 | 0.997 |
| pair | cpu | sme2 | 0.007 | 0.088 | 0.091 | 0.087 |
| pair | no_sme | vector | 0.007 | 0.104 | 1.011 | 0.957 |
| pair | auto | sme2 | 0.007 | 0.073 | 0.086 | 0.083 |
| pair | sme2 | sme2 | 0.006 | 0.078 | 0.088 | 0.078 |
| pair | gpu | gpu | 0.007 | 0.101 | 33.725 | 0.806 |
