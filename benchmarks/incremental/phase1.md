# Phase 1 cache controls

The [original baseline](README.md) was recorded on the same Apple M5. Wall times drifted during development, so this comparison uses a fresh build of the Phase 0 tree at `e5daaf1`. Both sides used release tools, four jobs and separate private caches. The order alternated each round. Each cell gives the Phase 0 and Phase 1 median wall times in milliseconds, then the change. Negative percentages mean less time.

| Workload | Cold | Warm | One edit |
|---|---:|---:|---:|
| Check compiler | 678.34 → 669.07 (−1.4%) | 654.00 → 659.14 (+0.8%) | 641.59 → 661.29 (+3.1%) |
| Check eval runner | 76.28 → 75.04 (−1.6%) | 73.52 → 79.43 (+8.0%) | 75.94 → 76.68 (+1.0%) |
| Check hello | 15.39 → 16.10 (+4.6%) | 15.52 → 17.10 (+10.2%) | 16.20 → 16.44 (+1.5%) |
| Build hello | 220.92 → 224.99 (+1.8%) | 111.46 → 114.05 (+2.3%) | 109.83 → 111.75 (+1.7%) |
| Test two files | 612.62 → 629.47 (+2.8%) | 132.04 → 150.11 (+13.7%) | 293.42 → 289.99 (−1.2%) |
| Eval 41 cases | 675.52 → 638.49 (−5.5%) | 127.72 → 83.44 (−34.7%) | 191.49 → 208.22 (+8.7%) |

All cold medians met the 5% regression ceiling across [six paired rounds](phase1.csv). Test times varied enough to warrant [16 more paired rounds](phase1-test.csv). Cold tests went from 628.91 to 625.61 ms (−0.5%), warm from 143.27 to 146.58 ms (+2.3%), and edited from 296.32 to 280.90 ms (−5.2%). No result above establishes a statistically significant change.

The eval runner avoids opening the group cache and rewriting results on a complete hit. All rounds reused 41 of 41 warm cases and 40 after the edit. Checking the runner now requires the compiler import root for shared settings. Successful check caching starts in Phase 2.

The compiler grew from 4,750,632 to 4,765,880 bytes (+0.32%). The highest median compiler self-check RSS rose from 147.14 to 147.31 MiB and physical footprint from 144.63 to 144.77 MiB. Test launcher RSS rose 4.31% and footprint remained 1.13 MiB. These focused runs do not establish peak memory across the full test process tree.

## Reproduce

Build both checkouts as described in the [baseline](README.md). Supply a checkout of the baseline with its own `std`, `runtime`, `libs`, tools and evals.

```sh
python3 benchmarks/incremental/compare.py /path/to/phase0
python3 benchmarks/incremental/compare.py /path/to/phase0 --only test --rounds 16 --output build/paired-test.csv
python3 benchmarks/incremental/cache_modes.py
python3 benchmarks/incremental/differential.py --fresh
```

Strict differential testing includes the known Phase 3 completion requirement. The current runner silently accepts an early exit with status zero, even with caching off. Both executions match but the completion assertion fails.
