# Incremental checks and tests after merging main

## Method

Compared a fresh release build of Phase 0 (e5daaf1) against the uncommitted worktree on b1cdaab, including the review fixes. Four paired rounds on macOS arm64, four jobs, alternating which checkout ran first. CPU idle at the start of the standalone and batch blocks was 83% and 91%. The comparisons include intervening main changes and use each checkout's own compiler and runner sources. These measurements describe the combined change. They cannot attribute every difference to caching.

Each round starts with a private empty compiler cache, repeats unchanged, then appends a comment to one source. The OS file cache stays warm. Standalone wall times include startup. Batch requests exclude worker startup. Cells show median milliseconds for Phase 0 → current and the relative time change. Negative is faster.

[Standalone samples](main-review.csv) · [Batch samples](main-review-batch.csv)

| Workload | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| check-compiler | 492.88 → 511.37 (+3.8%) | 485.61 → 19.26 (-96.0%) | 484.26 → 510.19 (+5.4%) |
| check-runner | 57.77 → 67.93 (+17.6%) | 57.33 → 16.30 (-71.6%) | 57.65 → 63.06 (+9.4%) |
| check-hello | 12.40 → 19.63 (+58.3%) | 11.93 → 10.30 (-13.7%) | 11.87 → 15.66 (+31.9%) |
| run-hello | 369.05 → 393.66 (+6.7%) | 70.22 → 64.99 (-7.5%) | 49.59 → 62.93 (+26.9%) |
| run-scale | 388.29 → 382.19 (-1.6%) | 71.47 → 57.41 (-19.7%) | 68.69 → 82.80 (+20.5%) |
| build-hello | 159.00 → 160.01 (+0.6%) | 79.47 → 78.62 (-1.1%) | 79.38 → 78.87 (-0.6%) |
| test | 543.27 → 556.65 (+2.5%) | 112.59 → 111.56 (-0.9%) | 378.64 → 378.15 (-0.1%) |
| test-isolate | 564.40 → 557.00 (-1.3%) | 523.70 → 108.62 (-79.3%) | 520.33 → 343.49 (-34.0%) |
| comptime-named | 330.99 → 22.22 (-93.3%) | 60.87 → 12.64 (-79.2%) | 229.14 → 16.55 (-92.8%) |
| comptime-unnamed | 266.43 → 20.27 (-92.4%) | 235.96 → 11.15 (-95.3%) | 232.30 → 15.09 (-93.5%) |
| library-eval | 1132.24 → 416.45 (-63.2%) | 226.40 → 116.17 (-48.7%) | 204.40 → 120.94 (-40.8%) |
| eval | 486.47 → 398.02 (-18.2%) | 90.20 → 45.08 (-50.0%) | 135.37 → 147.86 (+9.2%) |
| batch-check-compiler | 482.16 → 509.33 (+5.6%) | 482.46 → 12.82 (-97.3%) | 481.39 → 499.80 (+3.8%) |
| batch-check-runner | 53.39 → 62.07 (+16.2%) | 52.34 → 10.23 (-80.4%) | 52.63 → 56.57 (+7.5%) |
| batch-check-hello | 7.48 → 13.06 (+74.7%) | 6.95 → 3.65 (-47.5%) | 6.74 → 8.36 (+24.0%) |

Compiler check peak RSS medians were cold 146.1 → 150.3 MiB, warm 146.1 → 3.4 MiB, edit 147.0 → 150.3 MiB. The release compiler grew from 4,750,632 to 4,844,328 bytes (+1.97%). The gate runner grew from 704,112 to 706,208 bytes. The library tool grew from 1,065,896 to 1,538,632 bytes with the shared runner. Full-suite peak RSS is unmeasured.

## Findings and changes

- The interpreted test path ignored isolation. The combined flags now launch each runtime test separately. A regression exercises an early exit followed by another test. Execution buffers are scoped to each job and isolated test, and parallel test compilers receive one job each.
- Refresh now replaces existing harnesses. Fixtures overriding a read-only or disabled parent with writable settings get a private cache. The compiler and runner share the default size limit.
- Compiler and artifact hashes stream through a 64 KiB buffer. Module, runtime and tensor objects have verified SHA-256 sidecars. Truncated or substituted objects miss, including in read-only mode. Publication hashes the private output. A size sweep withdraws the digest and renews the object first, leaving a grace period for active linkers. This is not a lock against external deletion or a build spanning multiple sweeps.
- The PATH probe could preprocess through an unrecognized wrapper before validation. Both parallel tasks now check the resolved driver. In [six paired rounds](main-review-probes.csv), 0 denotes serial validation and 1 guarded parallel validation. Median edit times changed from 82.93 to 62.98 ms for run-hello and from 162.46 to 142.97 ms for gate evals. The single-job path stays serial.
- One initial differential run missed a reuse result during a concurrent runner rebuild. The reuse key includes that executable. Separate runs with a stable binary passed. This was a missed reuse with a passing case, distinct from the earlier unexplained 40/41 case failure.

## Verification

The compiler rebuilt from the C seed during review. The final release compiler reproduced its own LLVM IR byte for byte. Both runner frontends and the LSP rebuilt. The 68 incremental test executions include two nine-case differential runs. All eight object-cache groups and 41 selected mainline evals passed. Compiler lint covered 33 changed files. Diagnostic coverage and the full diff whitespace check passed. No full-suite, Linux, or post-merge verifier was run.

Repeat with two release checkouts using `python3 benchmarks/incremental/compare.py "$PHASE0" --phase 6 --rounds 4 --jobs 4 --output build/review.csv`, then add `--batch` and choose a second output file.
