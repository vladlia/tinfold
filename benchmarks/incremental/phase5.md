# Phase 5 shared eval runner

Library evals improved in all three states. Warm gate evals improved by 34.8%, but the gate took 82.8 ms longer after editing one case. The gate reused 40 of 41 results in every edit sample. The library workload ran all four cases every time.

## Paired timings

[Raw samples](phase5.csv) cover six rounds on one Apple M5 running macOS. Each cell shows median external milliseconds for Phase 0 (`e5daaf1`) → Phase 5 and the relative change. Both release toolchains used four jobs. The first checkout alternates each round. The comparison includes changes from all five phases.

| Workload | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| Library eval, 4 cases | 1296.47 → 772.97 (-40.4%) | 366.65 → 244.63 (-33.3%) | 395.48 → 344.18 (-13.0%) |
| Gate eval, 41 cases | 687.96 → 709.78 (+3.2%) | 153.59 → 100.18 (-34.8%) | 244.77 → 327.53 (+33.8%) |
| Mixed tests | 713.55 → 611.30 (-14.3%) | 181.74 → 110.22 (-39.4%) | 385.08 → 338.16 (-12.2%) |
| Mixed tests, isolated | 725.85 → 622.34 (-14.3%) | 560.64 → 148.10 (-73.6%) | 525.85 → 346.73 (-34.1%) |
| Check runner | 75.01 → 90.51 (+20.7%) | 74.10 → 22.32 (-69.9%) | 76.09 → 81.70 (+7.4%) |
| Check compiler | 648.82 → 684.17 (+5.4%) | 653.15 → 77.18 (-88.2%) | 653.48 → 658.37 (+0.7%) |
| Check hello | 15.54 → 28.32 (+82.3%) | 14.78 → 15.37 (+4.0%) | 15.07 → 23.04 (+52.9%) |
| Build hello | 264.14 → 250.37 (-5.2%) | 123.97 → 120.47 (-2.8%) | 121.70 → 117.80 (-3.2%) |
| Run hello | 356.39 → 375.49 (+5.4%) | 71.18 → 87.92 (+23.5%) | 68.62 → 103.81 (+51.3%) |
| Run scale | 556.53 → 557.60 (+0.2%) | 101.59 → 80.66 (-20.6%) | 103.05 → 127.84 (+24.0%) |
| Comptime, named | 493.57 → 37.61 (-92.4%) | 93.12 → 21.29 (-77.1%) | 295.78 → 30.97 (-89.5%) |
| Comptime, unnamed | 408.73 → 38.39 (-90.6%) | 247.17 → 21.18 (-91.4%) | 261.76 → 30.78 (-88.2%) |

Each round starts with a private empty Tinfold cache, repeats unchanged, then appends a comment to one file. The OS file cache stays warm. The edit measures source invalidation and can leave generated objects identical. The mixed test suite edits the second of two files and requires five PASS lines each time. The native workloads recorded all 48 expected early executable hits.

The new library workload runs four independent `.expect` cases via `tinfold eval`. Each toolchain gets a private installation for this workload because Phase 0 starts captured child processes with an empty environment. The benchmark checks that the default runtime cache inside that installation was populated. The table and CSV replace the initial invalid library run with six isolated pairs. The gate workload uses `tinfold-evals --reuse` on adler32 and bits. Each cold, warm and edited invocation passed all 41 cases and reused 0, 41 and 40 respectively.

## Size, memory and limits

- The compiler changed from 4,750,616 to 4,824,552 bytes (+1.56%). The gate runner changed from 704,112 to 705,264 bytes (+0.16%). The library tool grew from 1,065,896 to 1,536,568 bytes (+44.2%) because it now includes the full runner. The gate build includes all 13 shared modules and excludes library fetching, HTTP, TLS, gzip and tar. Runner sources plus the gate entry point total 7,348 lines compared with 7,604 for the Phase 0 runner and duplicate eval implementation.
- Highest median RSS in MiB across the three states was 147.14 → 149.40 for the compiler self-check, 52.11 → 52.14 for the gate eval command and 2.00 → 12.37 for the four-case library command. The library runner now schedules multiple compilers concurrently. OS time reports do not measure the simultaneous full process-tree peak.
- Both eval workloads and both mixed test modes met the 5% cold regression budget. The three cold check workloads and tiny native run exceeded it. Warm internal compiler and runner checks took 71 and 17 ms respectively. The end-to-end runner check improved by 69.9%.
- These are local measurements. Unused field bindings in the migrated runner were changed to discards during final verification. Most timing samples precede that source cleanup. The corrected library samples and binary sizes use the final build.

## Verification

Both differential modes passed nine cases each. Another 41 focused tests covered the shared runner, executable integrity, test harness, check cache and cache modes. The fast self-host gate with adler32 and bits passed bootstrap, selected mainline, formatting, lint, diagnostic coverage, language-reference examples and the seedless fixed point. The library entry point passed 140 data and 152 ML cases with nine platform skips. The first ML run timed out on one tensor case at 30 seconds. The library runner now uses the gate's 90-second case budget.

The repository lint gate covers compiler sources, std and libraries. A separate default lint check over `tools/runner` reports 69 complexity, nesting and size findings carried over from the old tools. The release tarball built from the seed and passed native and interpreted smoke tests through both library entry points. Linux and the full verification gate were not run.

## Reproduce

Build the release compiler, library tool and gate runner in both trees. Use the Phase 5 harness with a separate checkout of the Phase 0 sources.

```sh
python3 benchmarks/incremental/compare.py "$PHASE0" --phase 5 --rounds 6 --jobs 4 --output build/phase5.csv
python3 benchmarks/incremental/shared_runner.py
python3 benchmarks/incremental/differential.py --fresh
python3 benchmarks/incremental/differential.py
python3 benchmarks/incremental/harness.py
python3 benchmarks/incremental/check_cache.py
python3 benchmarks/incremental/cache_modes.py
python3 benchmarks/incremental/executables.py
```
