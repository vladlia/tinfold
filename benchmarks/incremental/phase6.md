# Phase 6 compiler checks and native tool discovery

## Compiler repeat

The machine was busy during these runs. In the first comparison a cold Phase 0 self-check took 2.91 s compared with 0.65 s in the [Phase 5 study](phase5.md). To check the effect of scheduling, the [repeat](phase6-repeat.csv) ran all six orders of Phase 0, the saved Phase 5 compiler and Phase 6. Both newer binaries checked the same current sources. The original compiler checked its own source tree. Each cell shows median milliseconds in phase order 0 → 5 → 6. Child CPU time includes user and system time for the measured command and its timing wrapper.

| Compiler self-check | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| Wall time | 2182.66 → 2133.26 → 1919.34 | 2005.36 → 125.39 → 38.44 | 1857.34 → 2190.07 → 1774.77 |
| CPU time | 887.74 → 916.21 → 910.18 | 886.06 → 103.09 → 31.65 | 869.71 → 893.04 → 895.88 |

Warm wall time and CPU time both fell about 69% from Phase 5, and warm median RSS fell from 70.7 to 7.8 MiB. Cold and edit CPU time changed by less than 1% relative to Phase 5 and rose 2.5% and 3.0% relative to Phase 0. Cold and edited wall times reversed direction compared with the initial comparison. These runs do not establish a cold or edit speedup.

## Paired comparison with Phase 0

[All 432 samples](phase6.csv) use release builds on Apple M5 macOS with four jobs. Each pair starts with a private empty Tinfold cache, repeats unchanged, then appends a comment to one source. OS caches stay warm. The starting checkout alternates each round. Cells show median external milliseconds across six rounds for Phase 0 (`e5daaf1`) → Phase 6. The [batch row](phase6-batch.csv) measures requests in a live worker and excludes startup.

| Workload | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| Library eval, 4 cases | 1552.54 → 953.06 (-38.6%) | 475.72 → 289.16 (-39.2%) | 462.79 → 338.45 (-26.9%) |
| Gate eval, 41 cases | 1015.84 → 1148.71 (+13.1%) | 191.60 → 133.55 (-30.3%) | 295.10 → 421.46 (+42.8%) |
| Mixed tests | 963.06 → 1011.23 (+5.0%) | 254.64 → 136.53 (-46.4%) | 467.89 → 370.74 (-20.8%) |
| Mixed tests, isolated | 923.33 → 1059.78 (+14.8%) | 732.97 → 212.87 (-71.0%) | 653.18 → 465.24 (-28.8%) |
| Check runner | 315.36 → 280.02 (-11.2%) | 396.76 → 34.25 (-91.4%) | 315.91 → 227.13 (-28.1%) |
| Check compiler | 2914.78 → 3657.40 (+25.5%) | 2665.84 → 44.91 (-98.3%) | 2713.54 → 4567.48 (+68.3%) |
| Check hello | 29.01 → 44.80 (+54.5%) | 29.39 → 22.66 (-22.9%) | 28.01 → 36.59 (+30.7%) |
| Build hello | 513.05 → 446.72 (-12.9%) | 193.90 → 164.26 (-15.3%) | 165.32 → 170.55 (+3.2%) |
| Run hello | 897.56 → 953.17 (+6.2%) | 144.02 → 116.42 (-19.2%) | 141.89 → 194.14 (+36.8%) |
| Run scale | 1118.33 → 1258.96 (+12.6%) | 168.44 → 118.65 (-29.6%) | 179.95 → 285.98 (+58.9%) |
| Comptime, named | 593.11 → 60.94 (-89.7%) | 119.89 → 37.49 (-68.7%) | 392.17 → 46.90 (-88.0%) |
| Comptime, unnamed | 756.95 → 72.23 (-90.5%) | 458.95 → 26.79 (-94.2%) | 353.34 → 44.00 (-87.5%) |
| Batch check compiler | 1929.90 → 2131.80 (+10.5%) | 1958.35 → 37.72 (-98.1%) | 1837.29 → 2084.47 (+13.5%) |

- All six warm compiler checks in each mode hit before parsing. Cold and edited checks missed. All 48 expected early executable hits occurred. Gate evals reused 0, 41 and 40 of 41 cases. Each mixed test invocation reported five passes.
- Both warm checks cleared the 70% relative target. Internal compiler and runner medians were 35.5 and 23.5 ms. The runner missed the absolute 18.3 ms target. Several cold workloads exceeded 5%, including both compiler modes, tiny checks, isolated tests and gate evals. The two edited native runs and gate evals remain slower than Phase 0.
- The release compiler grew from 4,750,616 to 4,826,088 bytes (+1.59%). Highest median RSS across states in MiB was 147.16 → 149.67 for compiler checks, 52.09 → 52.12 for gate evals and 2.00 → 12.41 for library evals. These are command measurements, not simultaneous process-tree peaks or full-suite RSS.

## Native probe

The Phase 5 warm hello run regressed 23.5% and its edit regressed 51.3%. Apple Clang printed the same version, target, threading model and directory in its link plan as in its separate version response. Use that plan once and request the separate version only when the Clang version string is absent. The linker, SDK, tool files and preprocessed runtime still participate.

The [first comparison](phase6-probe.csv) overlapped the end of a targeted tool build. The [second](phase6-probe-repeat.csv) ran separately. Both used six alternating pairs on identical sources. Each cell shows median wall milliseconds for Phase 5 → 6. Warm and edited times fell in both comparisons. Cold results were mixed.

| Native run | Cold | Warm | Single-file edit |
|---|---:|---:|---:|
| First run-hello | 683.75 → 713.40 | 102.62 → 98.13 | 147.52 → 126.87 |
| First run-scale | 910.30 → 1052.70 | 146.25 → 123.75 | 231.00 → 219.58 |
| Repeat run-hello | 682.91 → 694.81 | 108.13 → 93.65 | 150.27 → 138.36 |
| Repeat run-scale | 1045.00 → 1017.82 | 118.45 → 110.56 | 236.02 → 219.19 |

## Why the shortcut is limited to compiler checks

The [Phase 5 measurements](phase5.md) put a warm compiler check at 77.18 ms wall time and 71 ms inside the compiler. That was close to the time to parse the compiler alone. The runner has extra import roots and a much smaller parse cost. A second general resolver would add invalidation risk for little measured benefit there.

1. The driver still selects the entry, loads the manifest and checks for a compiler tree with its runtime. It requires ordinary check eligibility, no test entry, one program root, no named modules and no import rules. The index key binds the compiler digest, target, entry path, program and standard roots, and the same settings as the ordinary receipt.
2. Each first resolution must be a program or standard import whose requested path equals its canonical path. The loader checks even requests that resolve to a previously loaded module. External imports and aliases disqualify the whole index. With a fixed importer origin, an unqualified import has just one root, and a standard import always uses the standard root. No other candidate can take precedence.
3. A silent success records the entry digest and the canonical paths and SHA-256 digests of loaded sources from the bytes actually parsed. On replay, the entry bytes and every canonical path and digest must still match. Starting at the same entry, unchanged bytes produce the same imports, and the single-candidate rule selects the same modules recursively. This preserves origins, privileges, edges and cycles without persisting the AST or trusting timestamps.
4. The index is capped at 1 MiB. A checksum binds the index to its path and the ordinary success key. The original 16-byte marker must still validate. Missing, corrupt or stale data falls back to parsing and the usual receipt check. The local cache is trusted against deliberate forgery. As with an uncached check, concurrent source edits do not provide a filesystem snapshot.
5. Off skips both paths. Read-only hits leave both files untouched. Refresh ignores existing receipts. Writable hits touch both files and pruning applies the check lifetime and size limit to both. A damaged index can still use a good ordinary receipt and is replaced on the next full silent success.

## Other decisions

Phase 5 already improved all three measured hello build states. That workload does not justify storing and restoring binaries, LLVM IR and basename-dependent debug bundles. No warning-heavy or repeatedly rejected workload established a bottleneck, and runtime tests still lack an isolation contract for parallel execution. Build, fixed-point verification, diagnostic handling and test execution order remain unchanged.

## Reproduce

Use two built checkouts as described in the [benchmark guide](README.md). The initial comparisons use these commands.

```sh
python3 benchmarks/incremental/compare.py "$PHASE0" --phase 6 --output build/phase6.csv
python3 benchmarks/incremental/compare.py "$PHASE0" --phase 6 --batch --only check-compiler --output build/phase6-batch.csv
python3 benchmarks/incremental/differential.py --fresh
python3 benchmarks/incremental/differential.py
python3 benchmarks/incremental/check_cache.py
```

All 61 incremental test runs passed across the harness, check cache, cache modes, both differential references, executables and shared runner. The focused mainline selection passed 10/10. The seed-built compiler checked its own source. No full-suite or Linux run was performed.
