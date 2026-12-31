# Cold and single-file edit investigation

The [main comparison](cold.csv) covers 540 invocations on Apple M5 macOS. The host reported 80–88% CPU idle in the one-second sample before each workload. All Docker containers were stopped. These are start conditions, not a guarantee of uninterrupted idle time. Use the paired results within this study. The original Phase 6 run had substantial background contention.

## Phase 0 → current

Cells show median wall milliseconds and relative change. The baseline was rebuilt from e5daaf1. Six rounds used four jobs, an empty private Tinfold cache, an unchanged repeat, then a comment appended to one source. OS caches remained warm. A comment may leave generated code identical. The compiler and runner checks include the cost of checking each revision's own sources.

| Workload | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| Check compiler | 597.65 → 566.03 (-5.3%) | 600.55 → 21.31 (-96.5%) | 540.91 → 555.06 (+2.6%) |
| Check runner | 59.37 → 69.19 (+16.5%) | 58.80 → 16.88 (-71.3%) | 58.15 → 64.37 (+10.7%) |
| Check hello | 12.17 → 21.12 (+73.5%) | 12.25 → 10.89 (-11.0%) | 14.35 → 15.46 (+7.7%) |
| Run hello | 392.10 → 404.96 (+3.3%) | 62.26 → 62.06 (-0.3%) | 49.78 → 62.50 (+25.6%) |
| Run scale | 373.78 → 371.29 (-0.7%) | 73.66 → 56.10 (-23.8%) | 67.56 → 78.97 (+16.9%) |
| Build hello | 166.28 → 162.90 (-2.0%) | 82.04 → 84.13 (+2.5%) | 82.03 → 80.90 (-1.4%) |
| Mixed tests | 585.85 → 503.22 (-14.1%) | 108.52 → 78.44 (-27.7%) | 311.90 → 338.59 (+8.6%) |
| Isolated tests | 636.79 → 524.71 (-17.6%) | 523.97 → 88.17 (-83.2%) | 524.15 → 336.93 (-35.7%) |
| Comptime named | 280.37 → 21.76 (-92.2%) | 57.35 → 11.98 (-79.1%) | 192.76 → 15.46 (-92.0%) |
| Comptime unnamed | 279.12 → 21.18 (-92.4%) | 199.40 → 11.64 (-94.2%) | 260.47 → 15.20 (-94.2%) |
| Library evals | 1112.89 → 433.32 (-61.1%) | 217.84 → 121.24 (-44.3%) | 214.34 → 131.53 (-38.6%) |
| Gate evals | 517.07 → 583.99 (+12.9%) | 95.36 → 62.33 (-34.6%) | 156.52 → 213.75 (+36.6%) |

The compiler cold check met the 5% budget. The runner and tiny checks and gate evals missed it. The mixed edit varied from 238 to 398 ms in the current build and 248 to 358 ms in the baseline. The current compiler produced all 48 expected early program hits. All gate samples passed 41 cases and reused 0, 41 and 40 in order.

## Phase 6 → current

Direct commands ran in all six permutations of baseline, saved Phase 6 and current release binaries. The two newer compilers used the same current source fixtures. Other workloads alternated baseline and current to avoid mixing the old driver with the new library tool.

| Workload | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| Check compiler | 569.14 → 566.03 (-0.5%) | 21.01 → 21.31 (+1.4%) | 546.70 → 555.06 (+1.5%) |
| Check runner | 68.36 → 69.19 (+1.2%) | 17.24 → 16.88 (-2.1%) | 63.77 → 64.37 (+0.9%) |
| Check hello | 21.88 → 21.12 (-3.5%) | 10.70 → 10.89 (+1.8%) | 15.92 → 15.46 (-2.9%) |
| Run hello | 396.71 → 404.96 (+2.1%) | 53.96 → 62.06 (+15.0%) | 69.24 → 62.50 (-9.7%) |
| Run scale | 385.14 → 371.29 (-3.6%) | 56.87 → 56.10 (-1.4%) | 83.51 → 78.97 (-5.4%) |
| Gate evals | 490.77 → 583.99 (+19.0%) | 68.39 → 62.33 (-8.9%) | 199.47 → 213.75 (+7.2%) |

## Profile and decisions

- In a [15-round shuffled hello profile](cold-profile.csv), disabling caching took 12.88 ms. A read-only miss took 15.22 ms, writing with the directory and maintenance stamp prepared took 16.68 ms, and an empty cache took 21.33 ms. Directory setup accounts for about 4.65 ms. The remaining differences include compiler identity, graph hashing and atomic publication. Retained the no-clobber setup and atomic receipt contract. For compiler self-checks the dependency index now uses digests already computed for the graph. The extra hash pass is gone, with no clear wall-time change.
- A temporary instrumented Phase 6 build timed synchronous child processes. One loaded hello edit spent 53 ms in tool discovery and 35 ms on cache validation, pinning and publication. Those individual trace durations are diagnostic only. Validation and pinning now share a shell, a new executable can publish with one hard link, and replacement or cross-device publication retains the partial-file fallback. Digest verification and sidecar-last ordering still apply. The macOS direct compiler probe checks the selected executable by file identity and the SDK reader replaces its shell. Edited native commands improved relative to Phase 6 but remained slower than Phase 0. Warm hello also regressed relative to Phase 6.
- A single eligible eval can use the runner's compiler job budget through a flag. The child's environment, explicit fixture flags and parallel worker limits stay unchanged. In the main comparison gate edit times ranged from 168 to 262 ms for the current toolchain. A [separate runner comparison](cold-runner.csv) held the compiler fixed and alternated ten comment edits per runner after one initial fill. The median fell from 189.88 to 162.93 ms, with 40 of 41 results reused every time. That supplemental run started at 70% idle and is excluded from the main table. The full gate regression remains unresolved.

## Verification and reproduction

All 62 incremental test runs passed, including nine differential scenarios against each of fresh mode and an empty cache. The seed-built compiler checked its source, 10 targeted mainline evals passed and the release compiler, both runners and LSP built. No full-suite or Linux run was performed.

Build a Phase 0 checkout and the current release tools. Save Phase 6's compiler as phase6 and its gate runner as tinfold-evals in a separate directory. On macOS run the following command.

```sh
python3 benchmarks/incremental/idle.py "$PHASE0" "$SAVED" build/cold.csv
```
