# Automatic tensor residency on M5 Max

[Ordinary syntax](../../examples/tensor_automatic.tin) uses shared memory for eligible matrices. [Explicit residency](../../examples/tensor_resident.tin) retains a separate snapshot. See [runtime rules](../../docs/TENSOR-EXECUTION.md#automatic-shared-storage).

## Choosing storage

- Use ordinary comprehensions for CPU-visible results. With no preparation the first visible result took 42.22 ms at 1536 and 49.45 ms at 2048. Explicit storage took 51.00 and 59.31 ms including transfers.
- Use full warmup when setup can finish ahead of time. First automatic calls then took 5.65 and 11.03 ms, roughly 27% below the staged controls. Counting setup, waiting for full warmup was slower than starting immediately.
- Keep the explicit path for long runs with reusable inputs. With full preparation, repeated explicit calls took 4.20 and 9.20 ms, compared with 4.97 and 11.46 ms for automatic storage. Direct binding removes matrix copies but each call still rechecks mutable inputs. Against the same-run staged controls, automatic storage showed no consistent throughput gain. The earlier measurements below illustrate how much these timings can vary across runs.

## Method

Run from the worktree root on arm64 macOS with the Metal toolchain installed.

```sh
python3 benchmarks/tensor/storage.py > build/auto-storage.csv
python3 benchmarks/tensor/storage.py --startup > build/auto-startup.csv
```

The [policy sweep](results/auto-storage.csv) measures 297 fresh processes across 65, 512, 1024, 1536 and 2048 square FP32 products with bias and ReLU. Scalar-only stops at 1024. The [startup comparison](results/auto-startup.csv) rotates nine combinations in seven fresh processes each per size. Driver caches remained enabled. Each process checks both first and final outputs bit for bit against a CPU reference.

The native harness calls the same checked descriptor entry as a compiled comprehension. Staged uses ordinary unregistered memory to reproduce the previous copy path in the same executable. Automatic uses the page allocator for large matrices and stages the small bias. Mask 11 records direct left, right and output bindings (bits 1, 2 and 8). Explicit copies the inputs and bias once, creates an output and downloads the first result. Repeated explicit calls leave the result resident until a final untimed download. Automatic and staged outputs are CPU-visible after every call.

All figures are milliseconds. Alloc measures allocating and zeroing host storage separately. Ready measures preparation through completion, including submission. Upload includes explicit storage creation and any lazy device setup. First times one synchronous product. Visible measures elapsed time from the start of preparation through first CPU-visible result, including any readback and waits. It excludes host allocation, seeding, program startup, reference checks and teardown. Warm is the median of 11 repeated batches (three for scalar at 1024). The CSV also records preparation submission time. Each column below takes its own median, so totals may differ from the sum.

## Unrestricted GPU results

| Size | Prep | Storage | Alloc | Ready | Upload | First | Readback | Visible | Warm |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| 1536 | none | staged | 1.76 | 0.00 | 0.00 | 58.44 | 0.00 | 58.44 | 5.06 |
| 1536 | none | automatic | 1.56 | 0.00 | 0.00 | 42.22 | 0.00 | 42.22 | 5.38 |
| 1536 | none | explicit | 1.63 | 0.00 | 34.51 | 17.10 | 1.20 | 51.00 | 3.98 |
| 1536 | light | staged | 1.66 | 26.30 | 0.00 | 18.52 | 0.00 | 44.75 | 4.98 |
| 1536 | light | automatic | 1.68 | 28.79 | 0.00 | 15.73 | 0.00 | 44.72 | 4.91 |
| 1536 | light | explicit | 1.67 | 28.11 | 2.33 | 15.93 | 1.03 | 47.70 | 4.10 |
| 1536 | full | staged | 1.66 | 54.56 | 0.00 | 7.80 | 0.00 | 62.36 | 4.87 |
| 1536 | full | automatic | 1.66 | 60.34 | 0.00 | 5.65 | 0.00 | 66.03 | 4.97 |
| 1536 | full | explicit | 1.70 | 58.36 | 3.11 | 5.57 | 1.31 | 68.71 | 4.20 |
| 2048 | none | staged | 2.85 | 0.00 | 0.00 | 54.70 | 0.00 | 54.70 | 10.69 |
| 2048 | none | automatic | 3.01 | 0.00 | 0.00 | 49.45 | 0.00 | 49.45 | 10.09 |
| 2048 | none | explicit | 2.87 | 0.00 | 31.45 | 23.03 | 2.27 | 59.31 | 9.25 |
| 2048 | light | staged | 3.02 | 29.71 | 0.00 | 31.51 | 0.00 | 60.34 | 10.61 |
| 2048 | light | automatic | 2.84 | 29.12 | 0.00 | 24.79 | 0.00 | 53.97 | 10.73 |
| 2048 | light | explicit | 2.93 | 28.37 | 3.85 | 23.09 | 1.10 | 55.78 | 9.09 |
| 2048 | full | staged | 2.98 | 66.39 | 0.00 | 15.07 | 0.00 | 81.21 | 10.55 |
| 2048 | full | automatic | 2.84 | 56.59 | 0.00 | 11.03 | 0.00 | 67.21 | 11.46 |
| 2048 | full | explicit | 2.92 | 65.93 | 8.04 | 10.97 | 1.93 | 88.17 | 9.20 |

## Validation cost

The [first implementation](results/serial-startup.csv) validated every directly bound input before submitting the command. The final implementation submits first and scans read-only matrices while the GPU runs. Both wait for completion and recompute unsafe products on the CPU. These are separate runs and system load varies.

| Size | Prep | Serial first | Overlapped first | Serial warm | Overlapped warm |
|---|---|---:|---:|---:|---:|
| 1536 | none | 37.34 | 42.22 | 5.31 | 5.38 |
| 1536 | light | 16.19 | 15.73 | 5.44 | 4.91 |
| 1536 | full | 7.25 | 5.65 | 5.42 | 4.97 |
| 2048 | none | 56.39 | 49.45 | 10.36 | 10.09 |
| 2048 | light | 22.87 | 24.79 | 10.27 | 10.73 |
| 2048 | full | 13.21 | 11.03 | 11.13 | 11.46 |

## All capability policies at 512

Each cell shows **initialization / first call / warm**. Initialization combines readiness and explicit upload. Readback is separate in the raw data. Each cell is one process. Masks exercise different paths on the same machine. They do not simulate the speed of other hardware. CPU means GPU disabled, vector disables both GPU and SME, and no_sme permits GPU. Small explicit uploads can initialize Metal even when the product selects SME2.

| Policy | Backend | Storage | None | Light | Full |
|---|---|---|---|---|---|
| scalar | scalar | staged | 0.000 / 99.750 / 100.779 | 0.010 / 108.384 / 99.609 | 0.010 / 103.691 / 99.874 |
| scalar | scalar | automatic | 0.000 / 91.739 / 97.205 | 0.009 / 100.718 / 101.378 | 0.010 / 99.166 / 105.075 |
| scalar | scalar | explicit | 0.269 / 151.770 / 102.655 | 0.387 / 101.442 / 107.775 | 0.257 / 99.239 / 102.648 |
| vector | vector | staged | 0.000 / 4.302 / 4.432 | 0.012 / 4.504 / 4.703 | 0.011 / 4.458 / 4.553 |
| vector | vector | automatic | 0.000 / 4.430 / 4.629 | 0.007 / 4.357 / 4.444 | 0.007 / 4.337 / 4.573 |
| vector | vector | explicit | 0.244 / 4.437 / 4.511 | 0.391 / 4.417 / 4.439 | 0.267 / 4.329 / 4.557 |
| cpu | sme2 | staged | 0.000 / 0.376 / 0.334 | 0.010 / 0.358 / 0.333 | 0.006 / 0.327 / 0.309 |
| cpu | sme2 | automatic | 0.000 / 0.378 / 0.315 | 0.010 / 0.355 / 0.316 | 0.006 / 0.334 / 0.315 |
| cpu | sme2 | explicit | 0.265 / 0.338 / 0.329 | 0.249 / 0.345 / 0.319 | 0.243 / 0.324 / 0.315 |
| no_sme | gpu | staged | 0.000 / 52.153 / 1.219 | 33.191 / 2.852 / 1.270 | 44.130 / 8.067 / 1.280 |
| no_sme | gpu | automatic | 0.000 / 28.844 / 1.209 | 30.353 / 3.407 / 1.227 | 58.147 / 1.633 / 1.042 |
| no_sme | gpu | explicit | 27.738 / 2.388 / 1.209 | 56.129 / 21.559 / 1.212 | 53.151 / 3.183 / 1.200 |
| auto | sme2 | staged | 0.000 / 0.365 / 0.320 | 0.013 / 0.377 / 0.320 | 0.017 / 0.836 / 0.355 |
| auto | sme2 | automatic | 0.000 / 0.381 / 0.317 | 0.018 / 0.640 / 0.319 | 0.008 / 0.352 / 0.326 |
| auto | sme2 | explicit | 34.711 / 0.346 / 0.311 | 41.228 / 1.787 / 0.869 | 34.103 / 1.149 / 0.683 |
| sme2 | sme2 | staged | 0.000 / 2.191 / 0.432 | 0.014 / 0.368 / 0.989 | 0.014 / 0.369 / 0.320 |
| sme2 | sme2 | automatic | 0.000 / 1.436 / 0.762 | 0.013 / 0.391 / 0.317 | 0.012 / 0.574 / 0.306 |
| sme2 | sme2 | explicit | 13.109 / 1.719 / 1.020 | 0.397 / 0.511 / 0.335 | 0.246 / 0.324 / 0.310 |
| gpu | gpu | staged | 0.000 / 76.888 / 1.230 | 28.427 / 3.143 / 1.204 | 44.741 / 1.772 / 1.062 |
| gpu | gpu | automatic | 0.000 / 31.985 / 0.963 | 34.194 / 5.671 / 1.153 | 37.155 / 1.510 / 1.070 |
| gpu | gpu | explicit | 30.722 / 2.187 / 1.213 | 39.562 / 4.313 / 1.059 | 35.706 / 0.973 / 1.208 |

## Before and after

The [earlier binary](results/storage-startup.csv) also ran seven processes per configuration on this machine. For an estimate with less clock and load drift, compare the staged and automatic rows from the same run above. The table below uses the actual earlier host path as the baseline. A positive saving means less time per repeated call.

| Size | Prep | Before visible | After visible | Before warm | After warm | Warm saving |
|---|---|---:|---:|---:|---:|---:|
| 1536 | none | 56.89 | 42.22 | 6.05 | 5.38 | +11.1% |
| 1536 | light | 52.02 | 44.72 | 5.06 | 4.91 | +3.0% |
| 1536 | full | 74.04 | 66.03 | 6.10 | 4.97 | +18.5% |
| 2048 | none | 75.08 | 49.45 | 13.28 | 10.09 | +24.0% |
| 2048 | light | 68.80 | 53.97 | 11.91 | 10.73 | +9.9% |
| 2048 | full | 89.10 | 67.21 | 12.39 | 11.46 | +7.6% |
