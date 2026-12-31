# Phase 4 native executable reuse

Warm default tests took 30.3% less time and isolated tests took 82.5% less. The larger native program benefited on warm runs. The smallest program did not. Toolchain discovery, runtime preprocessing and digest verification still account for much of the warm time.

## Measurements

Release builds at Phase 0 (`e5daaf1`) and Phase 4 on the same Apple M5 running macOS, four jobs. Each cell gives median external milliseconds for Phase 0 → Phase 4 and the relative change. Each of six paired rounds alternates the starting checkout. Cold starts with an empty private Tinfold cache, warm repeats unchanged, then the edit appends a comment to one source file. OS caches stay warm.

| Workload | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| Run hello | 383.04 → 398.89 (+4.1%) | 58.55 → 60.96 (+4.1%) | 57.65 → 80.78 (+40.1%) |
| Run scale | 426.03 → 440.07 (+3.3%) | 77.60 → 61.76 (-20.4%) | 75.95 → 99.88 (+31.5%) |
| Mixed tests | 609.00 → 553.68 (-9.1%) | 119.98 → 83.57 (-30.3%) | 358.10 → 333.05 (-7.0%) |
| Mixed tests, isolated | 622.75 → 497.13 (-20.2%) | 520.51 → 91.17 (-82.5%) | 528.45 → 333.71 (-36.9%) |
| Comptime, named | 303.23 → 22.20 (-92.7%) | 63.83 → 13.29 (-79.2%) | 210.36 → 17.47 (-91.7%) |
| Comptime, unnamed | 299.08 → 22.94 (-92.3%) | 216.43 → 13.38 (-93.8%) | 243.77 → 18.07 (-92.6%) |
| Eval, 41 cases | 847.86 → 800.50 (-5.6%) | 170.10 → 105.00 (-38.3%) | 248.48 → 330.29 (+32.9%) |
| Check compiler | 604.33 → 616.01 (+1.9%) | 619.88 → 71.87 (-88.4%) | 600.35 → 617.42 (+2.8%) |
| Check eval runner | 73.34 → 86.38 (+17.8%) | 73.28 → 22.11 (-69.8%) | 72.52 → 77.48 (+6.8%) |
| Check hello | 15.05 → 24.05 (+59.8%) | 14.73 → 12.57 (-14.7%) | 14.33 → 20.26 (+41.4%) |
| Build hello | 186.29 → 188.48 (+1.2%) | 91.17 → 94.42 (+3.6%) | 92.06 → 93.78 (+1.9%) |

[Main samples](phase4.csv) include the original hello fixture and a two-file mixed suite. [Scale samples](phase4-scale.csv) use the 332,394-byte tooling fixture. The table uses the [repeat eval comparison](phase4-eval.csv) after a final change to recognize the eval runner's temporary `cc` symlink when it resolves to the active Xcode Clang. All other timings precede that probe change. The first eval edit measurement was 155.04 → 363.67 ms (+134.6%). Both tools ran more slowly in the repeat, so compare each result to its paired baseline.

The benchmark checked all 48 expected early executable hits. Each warm native run had one, each warm test suite had two, and each edited suite had one for the unchanged file. Cold commands and edited native files had zero. Every test invocation required five live PASS lines. Separate differential tests changed fixture contents, checked execution order, and exercised an early successful exit without a completion record.

On warm hello the compiler reported a median 52.5 ms to reach the cache hit. The graph key includes comments. After a comment-only edit the compiler checks and lowers the file, then can reuse a verified program if the generated objects and link inputs are identical. The initial implementation relinked hello and took 214.54 ms on edits. Preserving late reuse reduced that to 80.78 ms, still slower than Phase 0. The edit benchmark does not predict the cost of changing generated code.

## Budgets and verification

- Both native run workloads and both mixed test modes met the 5% cold regression budget. Cold checks of the eval runner and hello exceeded it. Internal warm check times were 66.5 ms for the compiler and 16.5 ms for the eval runner, under the 162.6 ms and 18.3 ms targets.
- The final compiler grew from 4,750,616 to 4,824,328 bytes (+1.55%). The highest median self-check RSS across the three states was 147.12 → 149.40 MiB (+1.55%). The command-level RSS readings cannot establish the full suite's concurrent process-tree peak.
- The differential suite passed against both standalone `--fresh` and independent empty caches. Focused checks covered executable damage, modes, SDK changes, opaque wrappers, the eval symlink, guest arguments, unchanged-object fallback, warnings, fresh debug paths, and a four-job limit across 16 files. A Metal smoke run reused its verified program. Verification was targeted on macOS.

## Reproduce

Build the release compiler, test tool and eval runner in both trees, then run from the Phase 4 checkout. The current harness includes scale in the default run.

```sh
python3 benchmarks/incremental/compare.py "$PHASE0" --phase 4 --output build/phase4.csv
python3 benchmarks/incremental/executables.py
python3 benchmarks/incremental/harness.py
python3 benchmarks/incremental/cache_modes.py
python3 benchmarks/incremental/check_cache.py
python3 benchmarks/incremental/differential.py --fresh
python3 benchmarks/incremental/differential.py
python3 scripts/object-cache.py build/release2/tinfold
```
