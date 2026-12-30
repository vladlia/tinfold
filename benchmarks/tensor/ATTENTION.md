# Causal grouped attention on Apple M5

Measured on a 10-core Apple M5 running macOS 27.0.1. Thermal state was not recorded.
The [378 fresh processes](results/attention.csv) cover all seven tensor
policies. Each process allocates the full layer count at the tested capacity
and rotates through the caches for one token, one layer per call. The table
reports one layer, including the library call and synchronization. These
are synthetic FP32 attention results. They exclude projection, rotation,
cache append, loading a model and sampling tokens.

| Model | Layers | Query heads | KV heads | Width | Maximum positions | Full cache | Decode score scratch |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| SmolLM2 | 30 | 9 | 3 | 64 | 8,192 | 360 MiB | 288 KiB |
| TinyMoE | 10 | 8 | 4 | 48 | 1,024 | 15 MiB | 32 KiB |
| NanoWhale | 8 | 8 | 1 | 96 | 2,048 | 6 MiB | 64 KiB |

Before uses the library at 74c86579. Per KV head it transposes the small
query group, computes K × Qᵀ with a strided matrix view, applies ordered
shifted softmax and computes probabilities × V. Both versions preallocate
scratch and use the same position-major cache. NanoWhale shares K and V.
After calls grouped attention once. Before and after both validate every
output against ordered FP32 FMA and the standard exp approximation. All
layers have identical deterministic contents at different addresses.

Init includes allocation, synthetic cache and query initialization and
workspace setup. An untimed scalar reference reads the first layer before
the first call. First includes lazy backend setup. Repeat is the median
of the next 15 calls, and p95 uses the nearest rank (the maximum of 15).
Each cell is the median of three processes with alternating build order.
Peak is the process RSS high-water mark. Retained is RSS after workload
scope exit, including allocator pages and runtime pools. The CSV also
reports RSS after init, first and repeated execution. RSS excludes any
device storage not charged to the process. Small deltas can reflect noise.

The test binaries use a private monotonic nanosecond clock and defer
backend trace printing until process exit. Release sizes exclude probes
and debug bundles. The after binary includes the attention kernels and
offline Metal shaders. Scalar masks to scalar. Vector denies GPU and SME2.
CPU denies GPU. The no_sme policy denies SME2. Auto allows all. The last
two policies force SME2 or GPU. Paths identify actual completed backends.
Metal includes host normalization and staging. Automatic attention stays
on CPU for these workloads. Time and RSS pairs read before → after.

Release sizes are 159,344 → 192,128 bytes (+32,784, +20.6%).

## SmolLM2

| Tokens | Policy | Paths | Init ms | First ms | Repeat ms | Speedup | p95 ms | Peak MiB | Retained MiB |
| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 128 | scalar | scalar → scalar | 3.206 → 3.200 | 0.145 → 0.107 | 0.125 → 0.080 | 1.56× | 0.173 → 0.124 | 11.4 → 11.4 | 11.4 → 11.4 |
| 128 | vector | scalar → vector | 2.824 → 4.025 | 0.189 → 0.068 | 0.130 → 0.051 | 2.55× | 0.192 → 0.111 | 11.5 → 11.4 | 11.5 → 11.4 |
| 128 | cpu | scalar → sme2 | 3.789 → 3.515 | 0.143 → 0.071 | 0.145 → 0.032 | 4.53× | 0.261 → 0.085 | 11.5 → 11.4 | 11.5 → 11.4 |
| 128 | no_sme | scalar → vector | 3.183 → 3.572 | 0.151 → 0.056 | 0.131 → 0.045 | 2.91× | 0.177 → 0.093 | 11.4 → 11.4 | 11.4 → 11.4 |
| 128 | auto | scalar → sme2 | 3.308 → 3.094 | 0.107 → 0.051 | 0.130 → 0.033 | 3.94× | 0.191 → 0.054 | 11.4 → 11.4 | 11.4 → 11.4 |
| 128 | sme2 | sme2 → sme2 | 3.181 → 3.179 | 0.029 → 0.040 | 0.027 → 0.019 | 1.42× | 0.084 → 0.047 | 11.4 → 11.5 | 11.4 → 11.5 |
| 128 | gpu | gpu → gpu | 3.419 → 3.784 | 58.497 → 40.857 | 2.668 → 0.818 | 3.26× | 2.808 → 0.916 | 19.3 → 19.4 | 19.3 → 19.4 |
| 4096 | scalar | scalar → scalar | 163.435 → 138.831 | 7.109 → 3.292 | 5.796 → 3.361 | 1.72× | 8.057 → 3.738 | 186.0 → 186.0 | 186.0 → 186.0 |
| 4096 | vector | scalar → vector | 134.385 → 127.698 | 5.733 → 0.710 | 5.980 → 0.730 | 8.19× | 6.657 → 1.871 | 186.0 → 186.2 | 186.0 → 186.2 |
| 4096 | cpu | scalar → sme2 | 91.145 → 118.364 | 5.498 → 0.465 | 5.158 → 0.473 | 10.90× | 6.998 → 0.658 | 186.0 → 186.2 | 186.0 → 186.2 |
| 4096 | no_sme | scalar → vector | 90.816 → 83.421 | 4.994 → 0.557 | 4.920 → 0.596 | 8.26× | 5.749 → 0.777 | 186.0 → 186.1 | 186.0 → 186.1 |
| 4096 | auto | scalar → sme2 | 93.736 → 129.588 | 5.721 → 0.687 | 6.075 → 0.499 | 12.17× | 8.251 → 0.786 | 186.0 → 186.2 | 186.0 → 186.2 |
| 4096 | sme2 | sme2 → sme2 | 123.925 → 152.630 | 0.939 → 0.733 | 1.295 → 0.705 | 1.84× | 1.717 → 1.553 | 186.0 → 186.2 | 186.0 → 186.2 |
| 4096 | gpu | gpu → gpu | 128.571 → 124.697 | 93.272 → 52.093 | 8.766 → 2.957 | 2.96× | 20.539 → 7.628 | 195.7 → 199.8 | 195.7 → 199.8 |
| 8192 | scalar | scalar → scalar | 220.857 → 254.412 | 12.547 → 6.947 | 12.172 → 7.063 | 1.72× | 13.653 → 9.493 | 366.1 → 366.1 | 365.2 → 366.1 |
| 8192 | vector | scalar → vector | 243.073 → 255.032 | 14.192 → 2.407 | 13.939 → 1.793 | 7.77× | 17.750 → 2.800 | 366.1 → 366.4 | 365.0 → 366.4 |
| 8192 | cpu | scalar → sme2 | 241.724 → 242.648 | 13.294 → 0.848 | 13.318 → 0.905 | 14.72× | 15.717 → 1.251 | 366.1 → 366.5 | 366.1 → 366.5 |
| 8192 | no_sme | scalar → vector | 204.056 → 248.399 | 13.462 → 1.300 | 16.367 → 1.753 | 9.34× | 23.660 → 2.713 | 366.1 → 366.4 | 365.0 → 366.4 |
| 8192 | auto | scalar → sme2 | 241.326 → 266.076 | 12.351 → 0.947 | 12.475 → 1.017 | 12.27× | 15.985 → 1.275 | 366.1 → 366.5 | 366.1 → 366.5 |
| 8192 | sme2 | sme2 → sme2 | 276.866 → 280.274 | 2.037 → 0.884 | 2.915 → 0.867 | 3.36× | 3.517 → 1.284 | 366.1 → 366.4 | 365.0 → 366.4 |
| 8192 | gpu | gpu → gpu | 164.938 → 272.608 | 80.343 → 62.914 | 17.825 → 6.210 | 2.87× | 20.165 → 10.519 | 377.8 → 386.0 | 377.7 → 386.0 |

## TinyMoE

| Tokens | Policy | Paths | Init ms | First ms | Repeat ms | Speedup | p95 ms | Peak MiB | Retained MiB |
| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 128 | scalar | scalar → scalar | 0.854 → 1.009 | 0.058 → 0.034 | 0.075 → 0.035 | 2.14× | 0.103 → 0.082 | 7.7 → 7.6 | 7.7 → 7.6 |
| 128 | vector | scalar → vector | 0.776 → 0.768 | 0.078 → 0.020 | 0.066 → 0.015 | 4.40× | 0.102 → 0.034 | 7.7 → 7.6 | 7.7 → 7.6 |
| 128 | cpu | scalar → sme2 | 0.789 → 0.749 | 0.069 → 0.024 | 0.054 → 0.012 | 4.50× | 0.094 → 0.039 | 7.7 → 7.7 | 7.7 → 7.7 |
| 128 | no_sme | scalar → vector | 0.845 → 0.739 | 0.087 → 0.021 | 0.046 → 0.015 | 3.07× | 0.090 → 0.048 | 7.7 → 7.7 | 7.7 → 7.7 |
| 128 | auto | scalar → sme2 | 1.222 → 0.813 | 0.100 → 0.037 | 0.079 → 0.011 | 7.18× | 0.133 → 0.030 | 7.7 → 7.7 | 7.7 → 7.7 |
| 128 | sme2 | sme2 → sme2 | 0.784 → 0.767 | 0.021 → 0.026 | 0.015 → 0.012 | 1.25× | 0.033 → 0.031 | 7.7 → 7.7 | 7.7 → 7.7 |
| 128 | gpu | gpu → gpu | 1.202 → 0.682 | 48.524 → 29.760 | 2.861 → 0.747 | 3.83× | 3.866 → 0.818 | 15.6 → 15.5 | 15.6 → 15.5 |
| 512 | scalar | scalar → scalar | 3.235 → 4.295 | 0.376 → 0.144 | 0.334 → 0.219 | 1.53× | 0.453 → 0.296 | 13.3 → 13.3 | 13.3 → 13.3 |
| 512 | vector | scalar → vector | 3.262 → 2.864 | 0.355 → 0.126 | 0.352 → 0.072 | 4.89× | 0.446 → 0.116 | 13.3 → 13.5 | 13.3 → 13.5 |
| 512 | cpu | scalar → sme2 | 3.359 → 3.496 | 0.426 → 0.105 | 0.419 → 0.059 | 7.10× | 0.572 → 0.111 | 13.3 → 13.5 | 13.3 → 13.5 |
| 512 | no_sme | scalar → vector | 3.182 → 3.512 | 0.317 → 0.099 | 0.348 → 0.082 | 4.24× | 0.477 → 0.137 | 13.3 → 13.6 | 13.3 → 13.6 |
| 512 | auto | scalar → sme2 | 3.423 → 3.231 | 0.327 → 0.142 | 0.374 → 0.059 | 6.34× | 0.586 → 0.101 | 13.3 → 13.5 | 13.3 → 13.5 |
| 512 | sme2 | sme2 → sme2 | 3.619 → 3.467 | 0.068 → 0.098 | 0.072 → 0.056 | 1.29× | 0.097 → 0.084 | 13.3 → 13.6 | 13.3 → 13.6 |
| 512 | gpu | gpu → gpu | 2.998 → 3.190 | 39.401 → 35.864 | 2.441 → 1.175 | 2.08× | 5.782 → 1.274 | 21.1 → 21.7 | 21.1 → 21.7 |
| 1024 | scalar | scalar → scalar | 6.677 → 8.494 | 0.640 → 0.478 | 0.770 → 0.684 | 1.13× | 0.858 → 0.794 | 20.9 → 20.8 | 20.9 → 20.8 |
| 1024 | vector | scalar → vector | 7.170 → 6.728 | 0.687 → 0.167 | 0.766 → 0.144 | 5.32× | 0.872 → 0.181 | 20.8 → 21.1 | 20.8 → 21.1 |
| 1024 | cpu | scalar → sme2 | 7.325 → 6.774 | 0.670 → 0.237 | 0.756 → 0.106 | 7.13× | 0.839 → 0.147 | 20.9 → 21.1 | 20.9 → 21.1 |
| 1024 | no_sme | scalar → vector | 6.702 → 7.165 | 0.830 → 0.205 | 0.843 → 0.138 | 6.11× | 1.218 → 0.214 | 20.8 → 21.1 | 20.8 → 21.1 |
| 1024 | auto | scalar → sme2 | 7.163 → 7.032 | 0.766 → 0.208 | 0.801 → 0.127 | 6.31× | 0.954 → 0.167 | 20.9 → 21.1 | 20.9 → 21.1 |
| 1024 | sme2 | sme2 → sme2 | 7.362 → 7.261 | 0.187 → 0.190 | 0.141 → 0.116 | 1.22× | 0.240 → 0.166 | 20.9 → 21.1 | 20.9 → 21.1 |
| 1024 | gpu | gpu → gpu | 9.720 → 6.975 | 59.549 → 39.639 | 3.229 → 1.736 | 1.86× | 9.299 → 1.803 | 28.8 → 30.0 | 28.8 → 30.0 |

## NanoWhale

| Tokens | Policy | Paths | Init ms | First ms | Repeat ms | Speedup | p95 ms | Peak MiB | Retained MiB |
| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 128 | scalar | scalar → scalar | 0.158 → 0.189 | 0.149 → 0.081 | 0.126 → 0.070 | 1.80× | 0.166 → 0.113 | 6.2 → 6.2 | 6.2 → 6.2 |
| 128 | vector | vector → vector | 0.179 → 0.176 | 0.018 → 0.020 | 0.012 → 0.008 | 1.50× | 0.034 → 0.044 | 6.2 → 6.2 | 6.2 → 6.2 |
| 128 | cpu | vector → sme2 | 0.193 → 0.173 | 0.049 → 0.015 | 0.012 → 0.005 | 2.40× | 0.079 → 0.027 | 6.2 → 6.2 | 6.2 → 6.2 |
| 128 | no_sme | vector → vector | 0.219 → 0.158 | 0.019 → 0.032 | 0.020 → 0.014 | 1.43× | 0.053 → 0.056 | 6.2 → 6.2 | 6.2 → 6.2 |
| 128 | auto | vector → sme2 | 0.201 → 0.203 | 0.018 → 0.026 | 0.012 → 0.006 | 2.00× | 0.048 → 0.021 | 6.2 → 6.2 | 6.2 → 6.2 |
| 128 | sme2 | sme2 → sme2 | 0.227 → 0.196 | 0.032 → 0.034 | 0.010 → 0.006 | 1.67× | 0.029 → 0.031 | 6.2 → 6.2 | 6.2 → 6.2 |
| 128 | gpu | gpu → gpu | 0.172 → 0.259 | 43.638 → 49.282 | 0.714 → 1.162 | 0.61× | 0.762 → 1.233 | 13.9 → 13.9 | 13.9 → 13.9 |
| 1024 | scalar | scalar → scalar | 2.161 → 1.870 | 1.713 → 0.938 | 1.559 → 0.799 | 1.95× | 1.765 → 0.977 | 8.9 → 8.8 | 8.9 → 8.8 |
| 1024 | vector | vector → vector | 1.760 → 1.405 | 0.138 → 0.158 | 0.152 → 0.083 | 1.83× | 0.235 → 0.146 | 8.9 → 8.9 | 8.9 → 8.9 |
| 1024 | cpu | vector → sme2 | 1.543 → 2.239 | 0.143 → 0.102 | 0.129 → 0.067 | 1.93× | 0.244 → 0.138 | 8.9 → 8.9 | 8.9 → 8.9 |
| 1024 | no_sme | vector → vector | 2.517 → 1.899 | 0.139 → 0.232 | 0.175 → 0.101 | 1.73× | 0.249 → 0.210 | 8.9 → 8.9 | 8.9 → 8.9 |
| 1024 | auto | vector → sme2 | 2.181 → 1.781 | 0.208 → 0.054 | 0.194 → 0.046 | 4.22× | 0.388 → 0.096 | 9.0 → 8.9 | 9.0 → 8.9 |
| 1024 | sme2 | sme2 → sme2 | 2.319 → 1.980 | 0.116 → 0.093 | 0.105 → 0.076 | 1.38× | 0.188 → 0.187 | 9.0 → 8.9 | 9.0 → 8.9 |
| 1024 | gpu | gpu → gpu | 1.810 → 1.726 | 51.625 → 64.661 | 1.409 → 1.120 | 1.26× | 2.789 → 3.811 | 16.7 → 17.0 | 16.7 → 17.0 |
| 2048 | scalar | scalar → scalar | 2.744 → 2.876 | 3.306 → 1.439 | 3.188 → 1.307 | 2.44× | 3.947 → 1.453 | 12.0 → 11.9 | 12.0 → 11.9 |
| 2048 | vector | vector → vector | 3.691 → 3.956 | 0.266 → 0.185 | 0.381 → 0.221 | 1.72× | 0.514 → 0.351 | 12.0 → 11.9 | 12.0 → 11.9 |
| 2048 | cpu | vector → sme2 | 2.708 → 2.700 | 0.331 → 0.116 | 0.260 → 0.111 | 2.34× | 0.395 → 0.178 | 12.0 → 11.9 | 12.0 → 11.9 |
| 2048 | no_sme | vector → vector | 3.632 → 3.386 | 0.301 → 0.218 | 0.340 → 0.198 | 1.72× | 0.523 → 0.328 | 12.0 → 11.9 | 12.0 → 11.9 |
| 2048 | auto | vector → sme2 | 2.847 → 3.298 | 0.255 → 0.133 | 0.260 → 0.119 | 2.18× | 0.339 → 0.203 | 12.0 → 11.9 | 12.0 → 11.9 |
| 2048 | sme2 | sme2 → sme2 | 2.941 → 3.302 | 0.145 → 0.093 | 0.176 → 0.119 | 1.48× | 0.304 → 0.212 | 12.0 → 11.9 | 12.0 → 11.9 |
| 2048 | gpu | gpu → gpu | 3.120 → 3.823 | 49.876 → 54.773 | 2.077 → 1.807 | 1.15× | 2.477 → 6.988 | 19.7 → 20.4 | 19.7 → 20.4 |

## Interpreting the comparison

For SmolLM2 and TinyMoE the baseline selector used scalar kernels for
narrow products, so the automatic ratios include a change of backend.
Compare forced SME2 to isolate that effect. Forced Metal includes staging,
a host round trip for normalization and two submissions for each pair of
query rows. Initialization includes synthetic data generation. The after
executable includes new CPU code and embedded shaders. Attention shares
the chain compilation flag, so programs using that family can also pay
for the extra code.

The [policy probe](attention_policy.py) compares all 16 completed paths
using environment masks and runtime configuration for each model at 128
positions. All 21 pairs matched. Separate chunk evals cover causal offsets,
odd tails and prefix equivalence on scalar, vector, SME2 and Metal.

## Full-context chunks

The [chunk sweep](results/attention-chunks.csv) exercises the native
contiguous path, ending each chunk at the maximum context. A separate
materialized causal score matrix provides an ordered reference. It shares
the shifted-exp routine with the kernel. The main benchmark above also
checks against Tinfold softmax. The table reports automatic selection,
with all forced backends in the CSV. Each result is the median of five
warm calls, each checked bitwise. Scratch counts caller score storage only,
excluding output, stack tiles, the validation oracle and Metal staging.
Throughput is query rows per second for one layer.

| Model | Rows | Backend | Score KiB | µs per chunk | Rows/s |
| --- | ---: | --- | ---: | ---: | ---: |
| SmolLM2 | 1 | sme2 | 288 | 480.792 | 2079.90 |
| SmolLM2 | 3 | sme2 | 576 | 1305.583 | 2297.82 |
| SmolLM2 | 16 | sme2 | 576 | 4667.750 | 3427.78 |
| TinyMoE | 1 | sme2 | 32 | 55.417 | 18045.00 |
| TinyMoE | 3 | sme2 | 64 | 119.916 | 25017.51 |
| TinyMoE | 16 | sme2 | 64 | 560.542 | 28543.80 |
| NanoWhale | 1 | sme2 | 64 | 89.000 | 11235.96 |
| NanoWhale | 3 | sme2 | 128 | 260.666 | 11508.98 |
| NanoWhale | 16 | sme2 | 128 | 1417.791 | 11285.16 |

## Strided views and explicit prefixes

The [public API run](results/attention-views.csv) uses padded input and
output views and three prefixes in the order N, N−2, N−1 at full capacity.
Every output of each call is compared to a materialized Tinfold reference.
Scratch here includes staging for atomic output, one score row per head
and the prefix table. The seven policies use the same instrumented release
compiler as the main comparison. Each row is a fresh process. Median time
covers 15 calls after first use.

| Model | Policy | Scratch bytes | First µs | Repeat µs | Rows/s |
| --- | --- | ---: | ---: | ---: | ---: |
| SmolLM2 | scalar | 301848 | 24787.0 | 13401.0 | 223.86 |
| SmolLM2 | vector | 301848 | 3093.0 | 2946.0 | 1018.33 |
| SmolLM2 | cpu | 301848 | 2180.0 | 2356.0 | 1273.34 |
| SmolLM2 | no_sme | 301848 | 3896.0 | 3743.0 | 801.5 |
| SmolLM2 | auto | 301848 | 1986.0 | 1680.0 | 1785.71 |
| SmolLM2 | sme2 | 301848 | 1924.0 | 1813.0 | 1654.72 |
| SmolLM2 | gpu | 301848 | 80335.0 | 12059.0 | 248.78 |
| TinyMoE | scalar | 37400 | 1455.0 | 1458.0 | 2057.61 |
| TinyMoE | vector | 37400 | 514.0 | 363.0 | 8264.46 |
| TinyMoE | cpu | 37400 | 650.0 | 277.0 | 10830.32 |
| TinyMoE | no_sme | 37400 | 547.0 | 372.0 | 8064.52 |
| TinyMoE | auto | 37400 | 328.0 | 316.0 | 9493.67 |
| TinyMoE | sme2 | 37400 | 303.0 | 295.0 | 10169.49 |
| TinyMoE | gpu | 37400 | 54146.0 | 2776.0 | 1080.69 |
| NanoWhale | scalar | 74776 | 4465.0 | 4732.0 | 633.98 |
| NanoWhale | vector | 74776 | 513.0 | 531.0 | 5649.72 |
| NanoWhale | cpu | 74776 | 380.0 | 342.0 | 8771.93 |
| NanoWhale | no_sme | 74776 | 604.0 | 539.0 | 5565.86 |
| NanoWhale | auto | 74776 | 406.0 | 315.0 | 9523.81 |
| NanoWhale | sme2 | 74776 | 311.0 | 344.0 | 8720.93 |
| NanoWhale | gpu | 74776 | 54272.0 | 5433.0 | 552.18 |

## Online softmax experiment

Separate scalar microbenchmark with random finite inputs, nine calls per
method, alternating order. Online rescales the running numerator and sum
whenever the maximum changes, then divides once. It removes the score
row but changes rounding. The public API keeps ordered softmax. Changed
counts compare output features, not tokens or routing decisions. Those
require a full decoder. See [raw results](results/attention-online.csv).

| Model | Positions | Ordered µs | Online µs | Changed features | Max absolute difference |
| --- | ---: | ---: | ---: | ---: | ---: |
| SmolLM2 | 128 | 38.792 | 36.042 | 532/576 | 4.09781933e-08 |
| SmolLM2 | 4096 | 1402.334 | 1239.666 | 566/576 | 3.44589353e-08 |
| SmolLM2 | 8192 | 2906.792 | 2588.333 | 571/576 | 4.79631126e-08 |
| TinyMoE | 128 | 24.750 | 22.750 | 354/384 | 3.35276127e-08 |
| TinyMoE | 512 | 101.625 | 93.625 | 371/384 | 4.47034836e-08 |
| TinyMoE | 1024 | 214.709 | 194.666 | 369/384 | 3.53902578e-08 |
| NanoWhale | 128 | 55.750 | 55.167 | 689/768 | 2.98023224e-08 |
| NanoWhale | 1024 | 446.542 | 440.416 | 735/768 | 3.91155481e-08 |
| NanoWhale | 2048 | 892.292 | 880.500 | 753/768 | 3.7252903e-08 |

## Reproduce

Use the same release compiler from main at 74c86579 for both versions
in build/tinfold. Run from the worktree root with the Metal toolchain.

```sh
mkdir -p build/attention-base
git archive 74c86579 lib | tar -x -C build/attention-base
python3 benchmarks/tensor/attention.py before
python3 benchmarks/tensor/attention.py after
python3 benchmarks/tensor/attention.py run
python3 benchmarks/tensor/attention_policy.py
cp build/attention.csv benchmarks/tensor/results/attention.csv
python3 benchmarks/tensor/attention_extra.py
python3 benchmarks/tensor/attention_report.py
```
