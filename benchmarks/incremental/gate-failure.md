# Investigating the intermittent 40/41 gate result

The original [interrupted run](gate-interrupted.csv) lost the child output. A search of macOS logs around the failure found no matching process error. The cause remains open. No retries, changed expectations or cache invalidation workarounds were added.

## Reproduction

- 60 cycles of a cold gate, a warm gate and ten successive edits passed all 720 invocations. Each edit appended a different comment to the original adler32_basic.tin.
- Three concurrent runners with independent caches each ran cold and warm, then restored their warm cache before each of 350 identical first edits. Each appended the benchmark comment and ran through /usr/bin/time with four jobs. A temporary runner recorded the live child's raw streams. All 1,050 first edits returned exactly `ok\n` on stdout and empty stderr. All 1,776 stress invocations reported 41 passes and the expected reuse count.
- A controlled unknown function in that same fixture produced 40/41 with 40 reused. The saved child stderr identified E0403 with the exact source line. The regression test also verifies recovery on the next valid edit. This tests the diagnostics only.

A failing live case under `--reuse` now reports the complete captured streams as hex alongside the existing comparison, which shows only a short byte excerpt. The benchmark saves the invocation, status, timing, suite, runner stdout and stderr, and decoded child streams under the failing checkout's `build/gate-failure-*` before temporary cleanup. Historical binaries can only supply their original output. The benchmark stops on a bad status, summary or reuse count.

## Comparison

[Raw timings](gate-failure.csv) cover 24 rounds on macOS arm64 with four jobs. Each order of Phase 0 (e5daaf1), the previous build and the diagnostic build ran four times. Starting CPU idle was 82%, 87%, 84% and 84% across the blocks. All 216 invocations passed. Values are median wall milliseconds. Wins compare the diagnostic build with the previous build in the same round.

| State | Phase 0 | Previous | Diagnostic | vs. Phase 0 | vs. previous | Wins |
|---|---:|---:|---:|---:|---:|---:|
| Cold | 433.04 | 401.28 | 402.23 | -7.1% | +0.2% | 10/24 |
| Warm | 90.81 | 47.51 | 48.17 | -47.0% | +1.4% | 11/24 |
| Edit | 138.98 | 139.21 | 143.75 | +3.4% | +3.3% | 12/24 |

Median edit CPU time was 95.40, 91.87 and 93.62 ms respectively. Median edit peak RSS was 18,006,016, 18,022,400 and 18,022,400 bytes. The runner grew by 224 bytes. A separate [12-round check](gate-failure-repeat.csv) after tightening summary validation measured −8.5% cold, −47.8% warm and +1.1% edit against Phase 0. The small edit difference varied across runs.

Rebuilt both runner frontends. The incremental checks passed 65 tests counting both nine-test differential modes and the new capture test. No Linux or full-suite verification was run.

To repeat with two release builds, run `python3 benchmarks/incremental/compare.py "$PHASE0" --phase 6 --rounds 24 --only eval --output build/gate-pair.csv`. To test the failure archive, run `python3 benchmarks/incremental/shared_runner.py SharedRunner.test_gate_diagnostics`.
