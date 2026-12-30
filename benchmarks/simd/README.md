# Packed matrix multiplication on arm64 macOS

Run `python3 benchmarks/simd/run.py` from the repository root after `scripts/selfhost.sh`. Set `TINFOLD` to choose another native compiler or `RUNS` to change the seven measured trials. The script builds [Tinfold](bench.tin) in release mode with default safety checks and [C Neon](neon.c) with Clang at `-O2`. It saves the binaries and linked disassembly under `build/simd/`.

Each kernel computes one packed tile at depth 256. The left input and accumulators use FP32. The right input uses the format in the table. Both programs vary one left element every iteration and consume every output. A separate integer calculation checks the sum over all repetitions. Inputs and partial sums are exactly representable. The narrower formats use weights from 0 through 3 to isolate conversion costs.

The script checks the linked depth loops for independent lane FMAs, calls, stores, stack accesses and extra branches. FP32 and FP16 also require matching opcode counts and vector load widths. FP8 and FP4 report instruction differences because LLVM can choose different unpack sequences. A new compiler may change loop structure or instruction selection. Inspect the saved disassembly if recognition fails.

## Apple M5 results

Apple Clang 21.0.0 and the native stage 2 compiler. One warm-up per binary and shape followed by seven alternating trials. Higher throughput is better. The last two columns give median elapsed time and the observed range of process CPU time, both in milliseconds.

| Tile | Right input | Loop instructions Tin / C | Tin GFLOP/CPU-s | C GFLOP/CPU-s | Wall ms Tin / C | CPU ms Tin / C |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 4×4 | FP32 | 9 / 9 | 31.87 | 30.97 | 276 / 284 | 250–285 / 248–293 |
| 4×8 | FP32 | 14 / 14 | 52.83 | 51.78 | 169 / 178 | 154–168 / 151–171 |
| 8×8 | FP32 | 23 / 23 | 79.06 | 76.89 | 115 / 123 | 97–112 / 101–109 |
| 8×12 | FP32 | 31 / 31 | 81.08 | 80.82 | 142 / 139 | 106–137 / 104–130 |
| 8×8 | FP16 | 25 / 25 | 67.70 | 68.44 | 146 / 168 | 115–127 / 114–130 |
| 8×8 | FP8 | 43 / 45 | 37.62 | 36.24 | 231 / 241 | 204–261 / 207–247 |
| 8×8 | FP4 | 41 / 40 | 35.43 | 32.61 | 310 / 350 | 226–241 / 241–255 |

The 8×12 test does 20% more work per trial than the others. Its loop kept 24 accumulators live. It had the highest measured throughput among these shapes. FP16 added two widening instructions per depth step to the corresponding 8×8 FP32 loop. FP8 used a vector comparison for the NaN code. FP4 used one extra instruction in Tinfold to split a combined load. Lower storage costs did not compensate for unpacking on these cache-resident inputs.

The table divides useful FLOPs (two per fused multiply-add per lane) by median child-process CPU time, including startup, input construction, checksumming and output. The harness also reports elapsed time inside each program, excluding setup but including checksums. This machine was busy during the measurements. For example, wall time for the 8×12 Tinfold trials ranged from 122 to 171 ms, versus 117 to 158 ms for C. Use a quiet host to compare latency.

Matching hot loops establish zero additional instructions for the tested FP32 and FP16 cases. This benchmark does not establish peak CPU utilization, streaming bandwidth, full GEMM performance, or the cost of repeatedly packing real weights.
