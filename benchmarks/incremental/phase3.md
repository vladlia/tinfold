# Phase 3 test harnesses

The comparison uses release builds of Phase 0 at `e5daaf1` and the Phase 3 worktree on the same Apple M5 with four jobs. The order alternates each round. Each cell reports median end-to-end milliseconds for Phase 0 → Phase 3 and the percentage change. Each round starts with an empty private Tinfold cache, repeats unchanged, then appends a comment to one file. OS caches stay warm.

## Results

Cold mixed tests exceeded the 5% regression target at +7.4% across 16 rounds. The first six pairs showed +0.6% and the next ten showed +10.3%. Cold standalone checks of the eval runner and hello also exceeded the target, consistent with the [Phase 2 overhead measurements](phase2.md#cold-overhead). Both larger standalone check workloads still met the warm 70% reduction target.

| Workload | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| Comptime only, named | 373.99 → 25.65 (-93.1%) | 71.81 → 16.69 (-76.8%) | 251.56 → 20.21 (-92.0%) |
| Comptime only, unnamed | 444.35 → 34.91 (-92.1%) | 230.80 → 18.52 (-92.0%) | 295.83 → 25.88 (-91.3%) |
| Mixed, default | 617.27 → 662.68 (+7.4%) | 157.39 → 158.56 (+0.7%) | 316.53 → 309.61 (-2.2%) |
| Mixed, isolated | 659.83 → 674.41 (+2.2%) | 519.72 → 524.84 (+1.0%) | 524.28 → 519.22 (-1.0%) |
| Eval, 41 cases | 672.90 → 693.48 (+3.1%) | 131.86 → 89.47 (-32.1%) | 205.88 → 202.14 (-1.8%) |
| Check compiler | 722.54 → 720.73 (-0.3%) | 711.08 → 85.94 (-87.9%) | 727.66 → 739.23 (+1.6%) |
| Check eval runner | 76.29 → 87.97 (+15.3%) | 74.60 → 21.28 (-71.5%) | 74.21 → 80.71 (+8.8%) |
| Check hello | 17.01 → 25.60 (+50.5%) | 15.65 → 14.77 (-5.6%) | 16.85 → 21.59 (+28.1%) |
| Build hello | 244.57 → 237.45 (-2.9%) | 121.82 → 121.64 (-0.2%) | 118.12 → 119.33 (+1.0%) |

[Six rounds](phase3.csv) cover every workload. The table pools ten more rounds each for [mixed tests](phase3-test.csv), [isolated tests](phase3-test-isolate.csv) and [evals](phase3-eval.csv) because timing varied substantially in the initial run. This gives 16 pairs per state for those three workloads. Here are their first six rounds alone.

| Workload | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| Mixed, default | 611.98 → 615.51 (+0.6%) | 156.88 → 164.95 (+5.1%) | 309.55 → 309.63 (+0.0%) |
| Mixed, isolated | 651.23 → 735.86 (+13.0%) | 506.88 → 560.09 (+10.5%) | 529.81 → 518.57 (-2.1%) |
| Eval, 41 cases | 616.26 → 694.51 (+12.7%) | 121.34 → 85.44 (-29.6%) | 191.41 → 187.91 (-1.8%) |

The new comptime workloads run the same single test in a named package and with `--no-manifest`. The original Phase 0 measurements lacked separate comptime workloads, so both sides ran the extended benchmark. All 12 warm Phase 3 invocations hit across processes. All 24 cold or edited invocations performed full checks. Median internal hit time was 4 ms named and 5 ms unnamed. The focused tests also ran these cases with a nonexistent C compiler.

The mixed workload has five runtime tests and one comptime test across two files. The edit changes the second file. Every sample required five PASS lines. Runtime tests still execute live and the compiler still performs front-end work on runtime harnesses. Phase 4 covers early executable reuse.

Compiler size changed from 4,750,616 to 4,802,552 bytes (+1.09%). The test tool grew from 1,065,912 to 1,104,856 bytes (+3.65%). The highest median compiler self-check RSS was 147.12 → 149.46 MiB (+1.59%). Warm self-check RSS fell from 146.23 to 71.02 MiB. In the initial six rounds the named comptime command's reported cold RSS rose from 1.91 to 7.39 MiB. Median physical footprint was about 1.13 MiB on each side. These are OS time measurements, which do not establish peak simultaneous memory across the full test process tree.

## Verification

Both general differential modes passed all nine cases, including the previously silent early exit. All nine harness tests, 13 check-cache tests, six mode tests and seven targeted compiler evals passed. Seed and release builds, the seed-built compiler's self-check, diagnostics coverage and source lint passed. The comparison uses focused suites on macOS.

Run with a separate built Phase 0 tree.

```sh
python3 benchmarks/incremental/compare.py "$PHASE0" --phase 3 --output build/phase3.csv
for workload in test test-isolate eval; do
    python3 benchmarks/incremental/compare.py "$PHASE0" --phase 3 --only "$workload" --rounds 10 --output "build/phase3-$workload.csv"
done
python3 benchmarks/incremental/harness.py
python3 benchmarks/incremental/differential.py --fresh
python3 benchmarks/incremental/differential.py
python3 benchmarks/incremental/check_cache.py
python3 benchmarks/incremental/cache_modes.py
```
