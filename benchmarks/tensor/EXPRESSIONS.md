# Automatic batching of ordinary tensor expressions on Apple M5

[Compiler lowering](../../compiler/src/syntax/tensor_sequence.tin) · [Semantics](../../docs/TENSOR-EXECUTION.md#automatic-expression-batching) · [Raw trials](results/expressions.csv)

## What survived the comparison

Combining successive writes into one checked loop gave the clearest improvement. In automatic mode the four-expression vector loop fell from 0.270 to 0.105 ms, scale–bias–ReLU from 0.216 to 0.105 ms and matrix arithmetic from 0.046 to 0.017 ms. First-call latency also fell for all three. The change added 80 bytes to each standalone executable. Initialization, peak RSS and retained RSS were essentially unchanged.

For the matrix product the compiler leaves the multiplication alone and combines the two following passes. Automatic dispatch used SME2. Its repeat time fell from 0.307 to 0.296 ms and its first call changed from 0.325 to 0.327 ms. The vector-only repeat regressed about 5% in the seven-trial comparison. A [31-pair follow-up](results/expression-vector-check.csv) using the same binaries and alternating order went the other way, from 4.241 to 4.101 ms. The vector result is inconclusive. Forced GPU was flat. The GPU results varied across the two policies selecting it, so these samples do not establish a GPU kernel speedup.

Two additional automatic special cases were tested and removed. Routing the scale chain through native dispatch grew the original executable by 52,624 bytes and used about 4 MiB more RSS in automatic mode. Folding the bias and ReLU directly into the product grew that executable by 22,560 bytes. Neither showed a consistent repeat-time advantage over a checked loop across the tested policies. Explicit native fusion and resident GPU batching remain available. The tables below compare the original implementation with the simplified version only.

## How to read the tables

Each cell shows **before → after**. The [harness](expressions.py) builds four standalone optimized programs from identical Tinfold source on an Apple M5. The baseline compiler and library were saved immediately after resident batching and binary specialization, before expression batching. All programs use ordinary statements writing preallocated outputs. Each process checks every element after the measured calls.

- The two vector cases use 1,048,576 elements. Arithmetic multiplies by a scale, adds a bias, squares and then adds one and clamps. The second case applies ReLU after the bias.
- Both matrices are 512 × 512. The pointwise case adds column bias, squares and adds two. The product case multiplies two matrices, adds column bias and applies ReLU.
- **Init** includes input and output allocation, filling inputs and constructing views. **First** includes lazy backend initialization. **Repeat** is the median of calls 12–16. Each table entry is the median of seven fresh processes per version. Run order alternates each round. Timing includes completion and test backend tracing. Launch, compilation, result checks and memory probes are outside the timers. Driver caches remain intact.
- **Peak** is maximum process RSS through scope exit. **Retained** is current RSS after the workload returns. RSS includes frameworks and pages retained by the allocator. It does not measure all device memory. The [raw CSV](results/expressions.csv) also includes peak RSS through each timed phase. File sizes come from separate production builds without probes or test controls.
- **Scalar** allows scalar only, **vector** excludes SME2 and GPU, **cpu** excludes GPU, **no_sme** excludes SME2 and **auto** allows all. **sme2** and **gpu** force the named native backend. These settings apply only where a dispatch exists. **Loop** means ordinary LLVM-optimized CPU code, which can auto-vectorize regardless of mask. Only the product dispatches natively. Its path column describes the multiplication. The remaining bias and ReLU operations run on CPU. All measurements are from one machine.
- Executable size is fixed across policies. General arithmetic and matrix programs remain independent of Metal. The scale program also stays CPU-only. The product already linked Metal and retains the same 5,944-byte shader section. Each optimized program retains the original ordered fallback for failed checks and runtime opt-out.

## Reproduce

Save the previous release compiler and its matching library at `build/expr-before/tinfold` and `build/expr-before/lib`. From the worktree root run

```sh
python3 benchmarks/tensor/expressions.py --build before
python3 benchmarks/tensor/expressions.py --build after
python3 benchmarks/tensor/expressions.py --trials 7 > benchmarks/tensor/results/expressions.csv
python3 benchmarks/tensor/expression_report.py
```

## Production executables

| Program | Before bytes | After bytes | Change |
|---|---:|---:|---:|
| Four vector expressions | 105,448 | 105,528 | +80 (+0.08%) |
| Scale, bias and ReLU | 105,448 | 105,528 | +80 (+0.08%) |
| Three matrix expressions | 105,512 | 105,592 | +80 (+0.08%) |
| Matrix product, bias and ReLU | 141,576 | 141,624 | +48 (+0.03%) |

## Four vector expressions

| Policy | Path | Init ms | First ms | Repeat ms | Repeat speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | loop → loop | 1.168 → 1.108 | 0.363 → 0.140 | 0.273 → 0.106 | 2.58× | 13.81 → 13.80 | 13.81 → 13.80 |
| vector | loop → loop | 1.043 → 1.066 | 0.332 → 0.138 | 0.273 → 0.106 | 2.58× | 13.81 → 13.80 | 13.81 → 13.80 |
| cpu | loop → loop | 1.087 → 1.129 | 0.321 → 0.142 | 0.272 → 0.105 | 2.59× | 13.81 → 13.80 | 13.81 → 13.80 |
| no_sme | loop → loop | 1.177 → 1.094 | 0.353 → 0.133 | 0.271 → 0.103 | 2.63× | 13.81 → 13.80 | 13.81 → 13.80 |
| auto | loop → loop | 1.080 → 1.050 | 0.337 → 0.142 | 0.270 → 0.105 | 2.57× | 13.81 → 13.80 | 13.81 → 13.80 |
| sme2 | loop → loop | 1.091 → 1.083 | 0.319 → 0.145 | 0.269 → 0.106 | 2.54× | 13.81 → 13.80 | 13.81 → 13.80 |
| gpu | loop → loop | 1.216 → 1.233 | 0.363 → 0.141 | 0.271 → 0.106 | 2.56× | 13.81 → 13.80 | 13.81 → 13.80 |

| Policy | After init MiB | After first MiB | After repeat MiB |
|---|---:|---:|---:|
| scalar | 13.81 → 13.80 | 13.81 → 13.80 | 13.81 → 13.80 |
| vector | 13.81 → 13.80 | 13.81 → 13.80 | 13.81 → 13.80 |
| cpu | 13.81 → 13.80 | 13.81 → 13.80 | 13.81 → 13.80 |
| no_sme | 13.81 → 13.80 | 13.81 → 13.80 | 13.81 → 13.80 |
| auto | 13.81 → 13.80 | 13.81 → 13.80 | 13.81 → 13.80 |
| sme2 | 13.81 → 13.80 | 13.81 → 13.80 | 13.81 → 13.80 |
| gpu | 13.81 → 13.80 | 13.81 → 13.80 | 13.81 → 13.80 |

## Scale, bias and ReLU

| Policy | Path | Init ms | First ms | Repeat ms | Repeat speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | loop → loop | 1.213 → 1.133 | 0.274 → 0.178 | 0.212 → 0.105 | 2.02× | 13.81 → 13.81 | 13.81 → 13.81 |
| vector | loop → loop | 1.069 → 1.153 | 0.272 → 0.200 | 0.214 → 0.105 | 2.04× | 13.81 → 13.81 | 13.81 → 13.81 |
| cpu | loop → loop | 1.123 → 1.142 | 0.290 → 0.147 | 0.213 → 0.105 | 2.03× | 13.81 → 13.81 | 13.81 → 13.81 |
| no_sme | loop → loop | 1.128 → 1.161 | 0.266 → 0.144 | 0.212 → 0.105 | 2.02× | 13.81 → 13.81 | 13.81 → 13.81 |
| auto | loop → loop | 1.114 → 1.111 | 0.327 → 0.150 | 0.216 → 0.105 | 2.06× | 13.81 → 13.81 | 13.81 → 13.81 |
| sme2 | loop → loop | 1.086 → 1.030 | 0.277 → 0.144 | 0.215 → 0.104 | 2.07× | 13.81 → 13.81 | 13.81 → 13.81 |
| gpu | loop → loop | 1.113 → 1.103 | 0.290 → 0.138 | 0.213 → 0.106 | 2.01× | 13.81 → 13.81 | 13.81 → 13.81 |

| Policy | After init MiB | After first MiB | After repeat MiB |
|---|---:|---:|---:|
| scalar | 13.81 → 13.81 | 13.81 → 13.81 | 13.81 → 13.81 |
| vector | 13.81 → 13.81 | 13.81 → 13.81 | 13.81 → 13.81 |
| cpu | 13.81 → 13.81 | 13.81 → 13.81 | 13.81 → 13.81 |
| no_sme | 13.81 → 13.81 | 13.81 → 13.81 | 13.81 → 13.81 |
| auto | 13.81 → 13.81 | 13.81 → 13.81 | 13.81 → 13.81 |
| sme2 | 13.81 → 13.81 | 13.81 → 13.81 | 13.81 → 13.81 |
| gpu | 13.81 → 13.81 | 13.81 → 13.81 | 13.81 → 13.81 |

## Three matrix expressions

| Policy | Path | Init ms | First ms | Repeat ms | Repeat speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | loop → loop | 0.195 → 0.191 | 0.051 → 0.020 | 0.045 → 0.017 | 2.65× | 3.78 → 3.78 | 3.78 → 3.78 |
| vector | loop → loop | 0.163 → 0.162 | 0.051 → 0.022 | 0.046 → 0.018 | 2.56× | 3.78 → 3.78 | 3.78 → 3.78 |
| cpu | loop → loop | 0.170 → 0.172 | 0.049 → 0.022 | 0.045 → 0.017 | 2.65× | 3.78 → 3.78 | 3.78 → 3.78 |
| no_sme | loop → loop | 0.175 → 0.178 | 0.053 → 0.020 | 0.045 → 0.017 | 2.65× | 3.78 → 3.78 | 3.78 → 3.78 |
| auto | loop → loop | 0.167 → 0.175 | 0.050 → 0.022 | 0.046 → 0.017 | 2.71× | 3.78 → 3.78 | 3.78 → 3.78 |
| sme2 | loop → loop | 0.172 → 0.175 | 0.056 → 0.022 | 0.045 → 0.017 | 2.65× | 3.78 → 3.78 | 3.78 → 3.78 |
| gpu | loop → loop | 0.171 → 0.170 | 0.051 → 0.022 | 0.045 → 0.017 | 2.65× | 3.78 → 3.78 | 3.78 → 3.78 |

| Policy | After init MiB | After first MiB | After repeat MiB |
|---|---:|---:|---:|
| scalar | 3.77 → 3.77 | 3.77 → 3.77 | 3.77 → 3.77 |
| vector | 3.77 → 3.77 | 3.77 → 3.77 | 3.77 → 3.77 |
| cpu | 3.77 → 3.77 | 3.77 → 3.77 | 3.77 → 3.77 |
| no_sme | 3.77 → 3.77 | 3.77 → 3.77 | 3.77 → 3.77 |
| auto | 3.77 → 3.77 | 3.77 → 3.77 | 3.77 → 3.77 |
| sme2 | 3.77 → 3.77 | 3.77 → 3.77 | 3.77 → 3.77 |
| gpu | 3.77 → 3.77 | 3.77 → 3.77 | 3.77 → 3.77 |

## Matrix product, bias and ReLU

| Policy | Path | Init ms | First ms | Repeat ms | Repeat speedup | Peak MiB | Retained MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| scalar | scalar → scalar | 0.204 → 0.199 | 95.841 → 95.700 | 99.460 → 95.135 | 1.05× | 7.75 → 7.75 | 6.61 → 6.61 |
| vector | vector → vector | 0.199 → 0.181 | 4.617 → 4.267 | 4.152 → 4.383 | 0.95× | 7.77 → 7.77 | 7.77 → 7.77 |
| cpu | sme2 → sme2 | 0.199 → 0.186 | 0.335 → 0.320 | 0.308 → 0.295 | 1.04× | 7.77 → 7.77 | 7.77 → 7.77 |
| no_sme | gpu → gpu | 0.201 → 0.202 | 42.790 → 34.745 | 1.082 → 0.854 | 1.27× | 15.41 → 15.36 | 15.41 → 15.36 |
| auto | sme2 → sme2 | 0.168 → 0.170 | 0.325 → 0.327 | 0.307 → 0.296 | 1.04× | 7.77 → 7.77 | 7.77 → 7.77 |
| sme2 | sme2 → sme2 | 0.203 → 0.204 | 0.328 → 0.328 | 0.308 → 0.295 | 1.04× | 7.77 → 7.77 | 7.77 → 7.77 |
| gpu | gpu → gpu | 0.180 → 0.210 | 34.514 → 32.728 | 1.212 → 1.213 | 1.00× | 15.39 → 15.36 | 15.39 → 15.36 |

| Policy | After init MiB | After first MiB | After repeat MiB |
|---|---:|---:|---:|
| scalar | 7.75 → 7.75 | 7.75 → 7.75 | 6.47 → 6.47 |
| vector | 7.75 → 7.75 | 7.75 → 7.75 | 7.75 → 7.75 |
| cpu | 7.75 → 7.75 | 7.75 → 7.75 | 7.75 → 7.75 |
| no_sme | 7.75 → 7.75 | 15.30 → 15.25 | 15.41 → 15.36 |
| auto | 7.75 → 7.75 | 7.75 → 7.75 | 7.75 → 7.75 |
| sme2 | 7.75 → 7.75 | 7.75 → 7.75 | 7.75 → 7.75 |
| gpu | 7.75 → 7.75 | 15.25 → 15.23 | 15.39 → 15.34 |
