# Optional scan benchmarks

Run from the repository root on macOS after `scripts/selfhost.sh`.

```sh
python3 benchmarks/optional/run.py
python3 benchmarks/optional/run.py /path/to/baseline/tinfold
```

Set `TINFOLD` to override `build/release2/tinfold` or `RUNS` to change the seven measured runs. Each executable gets one warm-up. With a baseline, the runner alternates which executable runs first. Timings include allocation, filling, eight scans, checksum verification and teardown. RSS is peak resident memory for the whole process.

- `flags.tin` counts true values in 2²⁵ optional booleans. Every fourth element is absent. Only indices congruent to 1 modulo 4 are true. The expected total is 8 × 2²³.
- `custom.tin` sums 2²⁴ indices stored in `OptU32[0]`. Every fourth element is absent. The expected total is eight times the sum of all indices minus the sum of the multiples of four.

The runner inspects the new compiler's optimized LLVM IR under `build/optional/`. The boolean loop should load several bytes per instruction and feed the masked low bits into a vector sum. The ID loop should branch on the zero comparison directly. A different LLVM version can choose an equivalent instruction sequence. Inspect the saved IR if a check fails.

## Apple M5 comparison

Against `f96bb145`, seven alternating runs of this harness gave the following medians. Both versions used release builds with default safety checks. These measurements include setup and teardown.

| Program | Baseline CPU | Optimized CPU | Baseline peak RSS | Optimized peak RSS |
| --- | ---: | ---: | ---: | ---: |
| Optional bool | 121.31 ms | 40.78 ms | 33.73 MiB | 33.73 MiB |
| Sentinel ID | 97.53 ms | 65.97 ms | 65.72 MiB | 65.73 MiB |

CPU time fell by 66% and 32% respectively. The ID workload covers an inlined conversion. Results can vary with the compiler toolchain and machine load.
