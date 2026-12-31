# Phase 2 successful checks

A warm compiler self-check fell from 606 to 73 ms end to end. The eval runner fell from 70 to 20 ms. Both cleared the 70% warm target. Cold checks of the runner and hello exceeded the 5% regression budget. An edit still incurs a full check.

## Paired medians

Each cell gives Phase 0 → Phase 2 wall time in milliseconds and the percentage change. The two release builds alternated order over six rounds on the same Apple M5 with four jobs. The Phase 0 tree came from `e5daaf1`. Each side used its own sources and private cache. The edit appended a comment to the entry file. All 36 warm checks hit and all 72 cold and edited checks missed across the two commands.

| Workload | Cold | Warm | One edit |
|---|---:|---:|---:|
| Check compiler | 612.15 → 615.26 (+0.5%) | 606.15 → 72.93 (−88.0%) | 601.07 → 601.28 (+0.0%) |
| Check eval runner | 70.25 → 80.68 (+14.9%) | 70.24 → 19.54 (−72.2%) | 69.44 → 75.24 (+8.4%) |
| Check hello | 14.45 → 22.99 (+59.1%) | 14.17 → 11.98 (−15.5%) | 14.19 → 17.79 (+25.4%) |
| Batch compiler | 584.62 → 586.50 (+0.3%) | 574.86 → 63.05 (−89.0%) | 571.43 → 580.55 (+1.6%) |
| Batch eval runner | 62.34 → 70.53 (+13.1%) | 61.73 → 11.54 (−81.3%) | 62.40 → 64.64 (+3.6%) |
| Batch hello | 8.88 → 15.90 (+79.1%) | 8.50 → 4.31 (−49.3%) | 8.57 → 10.12 (+18.0%) |
| Build hello | 200.23 → 198.99 (−0.6%) | 97.43 → 96.20 (−1.3%) | 96.46 → 98.66 (+2.3%) |
| Test two files | 585.30 → 583.74 (−0.3%) | 128.16 → 131.23 (+2.4%) | 332.90 → 328.41 (−1.3%) |
| Eval 41 cases | 545.59 → 565.99 (+3.7%) | 104.13 → 71.19 (−31.6%) | 161.01 → 165.71 (+2.9%) |

[Standalone samples](phase2.csv) include process startup and the time wrapper. Internal warm medians from `--verbose` went from 595.5 to 66 ms for the compiler, 64 to 14 ms for the runner, and 8 to 7 ms for hello. The compiler and runner were below the 162.6 and 18.3 ms internal targets.

[Batch samples](phase2-batch.csv) measure from writing the request through receiving the entire response. One worker handles all three requests in a round. Startup through the OK handshake is recorded separately and went from 3.49 to 5.48 ms for the compiler workload. Phase 0 verbose timings accumulate across requests, so use the external request times for comparison.

Compiler size grew from 4,750,632 to 4,802,904 bytes (+1.10%). The highest median self-check RSS rose from 147.08 to 149.40 MiB (+1.58%). Warm self-check RSS fell from 146.21 to 70.14 MiB. The focused tests do not measure full-suite peak memory.

## Cold overhead

A [separate measurement](phase2-costs.csv) rotated four modes over 12 rounds on Phase 2 alone. The first refresh primed its directory and was excluded. Times are wall medians in milliseconds.

| Workload | Off | Read-only miss | Refresh in existing directory | Read-write in empty cache |
|---|---:|---:|---:|---:|
| Eval runner | 68.11 | 70.65 | 72.33 | 78.38 |
| Hello | 13.80 | 16.18 | 18.45 | 22.63 |

Hashing and probing together added about 2.4–2.5 ms. Publication added roughly another 2 ms in an existing directory. The largest difference came from creating directories and the first pruning timestamp. These estimates compare medians across modes. Direct filesystem operations for directory creation and atomic rename would avoid spawning tools. Batch workers already amortize executable hashing.

## Verification

Run the following from the Phase 2 worktree with a separate built Phase 0 tree.

```sh
python3 benchmarks/incremental/compare.py "$PHASE0" --output build/check.csv
python3 benchmarks/incremental/compare.py "$PHASE0" --batch --output build/batch.csv
python3 benchmarks/incremental/check_cache.py
python3 benchmarks/incremental/cache_modes.py
python3 benchmarks/incremental/differential.py --fresh
```

All 13 focused cache tests, six mode tests and seven targeted compiler evals passed. Diagnostics coverage, changed-source lint, the seed build and its self-check passed. The general differential suite matched reference behavior in all nine cases. Strict mode still fails the Phase 3 completion assertion because a runtime test can exit successfully before the next test runs. Baseline mode skips that case.

The proposal references a library directory collision diagnostic absent from this revision. A bare directory and a namespaced library can coexist. The regression test checks parity with fresh execution. Removing a transitive import permission, changing a locked tree under verification, removing the completion marker and introducing a prohibited symlink all produced fresh errors.
