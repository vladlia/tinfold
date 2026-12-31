# Gate evals after a single-file edit

## Where the time went

The cold run groups cases into shared executables. When 40 results are reusable, the remaining case runs as a standalone program. The first edit has no standalone executable for that source. The compiler still checks the runtime and toolchain, checks the source, lowers it, links and runs it. A 40/41 reuse count measures skipped cases, not the fraction of compilation time saved.

[Temporary instrumented builds](gate-profile.csv) recorded cumulative compiler phases and separate runner intervals for six edits per build. IDs 0, 1 and 2 correspond to Phase 0, the previous runner and the optimized runner. Times below are median milliseconds. The program-cache interval includes selection. The compiler interval is part of the case time and must not be added to it.

| Interval | Phase 0 | Previous | Optimized |
|---|---:|---:|---:|
| Environment capture | 12.77 | 12.21 | 11.86 |
| Direct Clang setup | 10.18 | 9.84 | 10.13 |
| Initial reuse validation | 24.12 | 23.68 | 14.65 |
| Selection and grouped program cache | 5.05 | 4.86 | 0.01 |
| Run the changed case | 45.70 | 75.12 | 75.67 |
| Compiler through reported parse time | 4.00 | 33.00 | 33.00 |
| Revalidate and save results | 26.48 | 26.03 | 16.96 |

The previous runner spent about 29 ms more than Phase 0 running the one case. Nearly all of that difference accumulated before the compiler reported parsing. That timestamp includes preprocessed runtime and toolchain discovery for executable reuse. The following check and IR stages cost about 7–8 ms in all three builds. The runner optimizations reduce overhead around that compiler call. They leave executable integrity checks intact.

## Changes

- Skip grouped-program directory creation, touches and pruning for one remaining case.
- On macOS with multiple jobs, overlap the Metal version query with file hashing and C compiler discovery. Use the same digest construction for serial and concurrent execution. Revalidate both before and after running cases. A new shared key version invalidates old ledgers once.
- Probe SME, SME2 and Metal availability on first use during selection. Cache each answer within the invocation. These probes are separate from the tool version used for cache validation.
- Run the environment capture helper with isolated Python startup and skip redundant creation of the ledger parent. Refresh always replaces the pass record even when its bytes are unchanged.

## Release comparisons

The [original study](cold.md) measured 156.52 → 213.75 ms (+36.6%). Each comparison below used twelve rounds, all six build orders twice, four jobs and the same 41 adler32 and bits cases on Apple M5 macOS. The previous and optimized runners used the same compiler. Phase 0 was rebuilt from e5daaf1. Each round used an empty private cache, an unchanged repeat and a comment appended to adler32_basic.tin. All included invocations passed 41/41 and reused 0, 41 and 40 respectively. Each cell reports a median in milliseconds or a relative change. Wins count rounds faster than the previous runner.

[First run](gate-edit.csv) started each six-round block at 43% CPU idle.

| State | Phase 0 | Previous | Optimized | vs. Phase 0 | vs. previous | Wins |
|---|---:|---:|---:|---:|---:|---:|
| Cold | 562.44 | 599.78 | 509.57 | -9.4% | -15.0% | 10/12 |
| Warm | 117.14 | 79.44 | 63.23 | -46.0% | -20.4% | 11/12 |
| Edit | 166.77 | 214.99 | 183.45 | +10.0% | -14.7% | 11/12 |

[Repeat](gate-repeat.csv) started each block at 66% and 70% CPU idle. The samples describe starting load, not guaranteed isolation.

| State | Phase 0 | Previous | Optimized | vs. Phase 0 | vs. previous | Wins |
|---|---:|---:|---:|---:|---:|---:|
| Cold | 453.08 | 490.28 | 410.59 | -9.4% | -16.3% | 8/12 |
| Warm | 90.60 | 62.10 | 49.22 | -45.7% | -20.7% | 11/12 |
| Edit | 135.79 | 168.09 | 144.12 | +6.1% | -14.3% | 12/12 |

An [interrupted comparison](gate-interrupted.csv) started at 82% and 81% idle. The optimized runner reported 40/41 passed on round 10's edit. The failure detail was truncated. Its partial samples are excluded from both tables. A separate 20-cycle stress run passed all 80 invocations, including 40 successive edit checks. The failure remains unexplained.

## Checks

The incremental suites passed 64 test runs. After refactoring, both nine-case differential references, six cache-mode tests and seven shared-runner tests passed again. New coverage checks reuse across job counts, a changed case that fails then recovers, grouped cache metadata, lazy capabilities and refresh of the pass record. Both runner executables rebuilt. No Linux or full-suite run was performed.

To repeat a baseline pair with two release checkouts, run `python3 benchmarks/incremental/compare.py "$PHASE0" --phase 6 --rounds 12 --only eval --output build/gate-pair.csv`.
