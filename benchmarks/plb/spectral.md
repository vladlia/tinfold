# Why spectral-norm took longer on arm64

Tinfold's checked integer arithmetic in `multiply` explains the measured gap.
Changing only the denominator arithmetic brought its median user CPU time
within 1.1% of Rust in this test. The reduction order, vector buffers,
floating-point division and final square root stayed the same.

## Original experiment

On the local Apple silicon Mac, each binary ran `spectral-norm 2000` once
to warm up, then seven times in rotating order. Every launch returned
`1274224152`. Other builds were running, so these figures use child user
CPU time from `getrusage` to limit the effect of scheduling delays.
The absolute times can change with CPU frequency and system load.

| Variant | Median user CPU (ms) |
| --- | ---: |
| Tinfold release, ordinary integer operators | 157.48 |
| Same, plus a guard requiring equal slice lengths ≤ 8000 | 155.36 |
| Same release build, wrapping arithmetic only in the denominator | 110.10 |
| Tinfold release with `--no-overflow-checks` | 108.41 |
| Rust 1.99.0 `-O` | 109.00 |
| Rust 1.99.0 `-O -C overflow-checks=yes` | 121.91 |
| Zig 0.17.1 `-OReleaseFast` | 112.87 |

A separate wall-clock test also gave a median paired time ratio of 0.77
for Tinfold with overflow checks disabled relative to ordinary release,
compared with 0.76 for Rust and 0.75 for Zig. These are local observations.

## Generated code

Ten iterations each evaluate four matrix-vector products for a total of
160 million inner iterations at size 2000. For each entry the original
formula computes `k = i + j`, then `k * (k + 1) / 2 + row + 1`.
Tinfold's LLVM IR uses overflow intrinsics for the four additions and
one multiplication. In the arm64 disassembly (`otool -tv`), five conditional
branches lead to panic paths per entry. The product needs both `umulh` and
`mul`. The shared loop also selects the row with `tst` and `csel`.

The locally wrapping version, the unchecked Tinfold build, Rust and Zig
each specialize the transpose direction. The hot loop computes
`k * k + k` with `madd` followed by a shifted add, then uses the same
`ucvtf`, `fdiv` and `fadd` sequence. Rust with overflow checks enabled
retained a check on the product, but eliminated the addition checks.

## Checked release build with range propagation

The benchmark now checks both slice lengths against 8000 before entering
the loops. On the continuing paths, `i,j ≤ 7999`, so `k ≤ 15998` and
`k * (k + 1) ≤ 255952002`. The compiler can prove that the product,
the sum with the selected row and the final increment all fit in a word.
The source keeps the ordinary checked expression. No wrapping operations or
global changes to overflow checking are needed.

Inspect the function named `multiply` in `build/plb/bench-tinfold.ll` after
a release build. The four additions and the multiplication in the formula
use `add nuw` and `mul nuw` with no calls to `llvm.*.with.overflow`.
The separate final square root now uses `num.f64_sqrt`.

## Scalar square root check

To isolate scalar latency, start with `x = 1` and repeat
`x = sqrt(x + float(i))` for integers 1 through 16,777,216 inclusive.
Each iteration depends on the previous root. Use the same width for
the conversion, addition and square root. Print the final IEEE bits.
On macOS arm64, `otool -tv` showed scalar `fsqrt` in both release
builds for both widths. Eight alternating rounds gave the following
median wall times and maximum physical footprints (separate launches
under `/usr/bin/time -l`). Small differences can reflect machine load.

| Width | Matching result bits | Tinfold ms / MiB | Rust ms / MiB |
| --- | ---: | ---: | ---: |
| f32 | 1166017536 | 51.62 / 1.13 | 54.37 / 1.11 |
| f64 | 4661226164117815296 | 72.73 / 1.13 | 76.53 / 1.11 |
