# SIMD and tensor kernels

Use [std/simd](../lib/std/simd.tin) for explicit four-lane FP32 arithmetic, [std/simd/x8](../lib/std/simd/x8.tin) and [std/simd/x16](../lib/std/simd/x16.tin) for eight and sixteen lanes, and [std/tensor](../lib/std/tensor.tin) for slice operations and matrix microkernels. The native compiler supports these modules on arm64 macOS and x86-64 Linux. No target flags or external libraries are needed. Use `--release` for performance.

## Examples

From the repository root after `scripts/selfhost.sh`, run any of these programs.

```sh
build/release2/tinfold run --release examples/simd/dot.tin
build/release2/tinfold run --release examples/simd/matmul.tin
build/release2/tinfold run --release examples/simd/weights.tin
```

- [Dot product](../examples/simd/dot.tin) handles six elements with a four-lane accumulator and two scalar tail operations.
- [Matrix multiplication](../examples/simd/matmul.tin) shows how to pack columns of A and rows of B to compute a 4×4 result.
- [Quantized weights](../examples/simd/weights.tin) shows the effect of rounding a weight of 5 to 4 in FP4. The score drops from 34 to 30.

## Vector operations

`F32x4` and `Mask4` are Copy structs with private storage. Lane zero comes first in memory. A mask contains four 32-bit words, each all ones or zero. No implicit conversion between scalar and vector values occurs.

| Operation | Behavior |
| --- | --- |
| `from_array`, `to_array` | Convert between `[f32; 4]` and `F32x4`. |
| `from_bits`, `to_bits` | Reinterpret `[u32; 4]` without numeric conversion. |
| `load(x, i)`, `store(y, i, v)` | Read or write four consecutive elements of a borrowed FP32 slice at an element offset. A store requires a mutable slice. The entire range is checked before the first write. A short range raises E0602. Scalar alignment suffices. |
| `splat(x)`, `broadcast[I](v)` | Replicate one scalar or an existing lane. The lane is a compile-time index from 0 through 3. |
| `add`, `sub`, `mul`, `div`, `sqrt` | Compute each lane separately. A multiply followed by an add rounds twice. |
| `fma(a, b, c)`, `fma_scalar(a, b, c)` | Compute a × b + c with a single rounding, either per lane or on scalars. |
| `eq`, `ne`, `lt`, `le`, `gt`, `ge` | Produce a mask. Only `ne` returns true for an unordered pair. |
| `select(mask, yes, no)` | Copy bits from the selected lane. Both arguments are evaluated before selection. |
| `sum_ordered(start, v)` | Add lanes 0 through 3 to start from left to right. |
| `sum_pairwise(v)` | Compute (v₀ + v₁) + (v₂ + v₃). |

The vector intrinsics are runtime operations. Attempting to evaluate them at compile time reports E0703. Compile-time parameters still specialize the surrounding code.

### Eight and sixteen lanes

`F32x8` with `Mask8` and `F32x16` with `Mask16` have the same operations and rules as `F32x4`, without `broadcast` and the packed formats. `join(low, high)`, `low(v)` and `high(v)` move between a vector and its halves. `sum_pairwise` adds the pairwise sums of the halves.

The compiler targets baseline instructions, so these vectors work on every supported processor. Clang splits one that is wider than the processor's registers, and the results are the same. They make a wide loop easy to write. They do not make the code use AVX.

## Instruction tiers

The slice operations `dot4`, `axpy` and `relu` and the CPU tensor kernels live in the C runtime, compiled once per tier. The runtime picks the widest tier the processor and the operating system support. Every tier returns the same bits.

| Tier | Processor | FP32 lanes |
| --- | --- | --- |
| `Sse2` | Every x86-64 | 4 |
| `Avx2` | AVX2, FMA and F16C | 8 |
| `Avx512` | AVX-512 F, BW, DQ and VL | 16 |
| `Neon` | Every arm64 | 4 |
| `Sme2` | arm64 with SME2 | 4 in these kernels. The tensor runtime's [SME2 backend](TENSOR-EXECUTION.md) sets its own width |

- `simd.active_tier()` returns the tier in use, and `simd.max_lanes()` its lanes.
- `simd.set_tier(tier)` selects a tier for the whole process. `Tier.Auto` removes the selection. A tier the processor lacks is `TierErr.Unsupported` and changes nothing.
- `TINFOLD_SIMD=<auto|sse2|avx2|avx512|neon|sme2>` selects one when the program has not. An empty, unknown or unsupported value means `auto`.

`dot4` keeps four sums at every tier, because their number decides how the result rounds. `tile`, `tile_packed` and the packed conversions compile to baseline instructions. On x86-64 a baseline `fma` is a library call, so those are much slower there than the runtime's kernels.

## Packed floating-point formats

The following functions convert four values at once. Arithmetic uses FP32 after widening. The names denote storage formats. They do not introduce scalar types or implicit block scales.

| Format | Four lanes | Converter pair | Behavior |
| --- | --- | --- | --- |
| IEEE binary16 | `[u16; 4]` | `pack_f16`, `unpack_f16` | Binary16 bits including infinity, subnormals and NaNs. |
| FP8 E4M3FN | `[u8; 4]` | `pack_f8`, `unpack_f8` | Finite saturation at ±448. Both NaN encodings decode as NaN. Packing a NaN gives 0x7f. |
| FP4 E2M1 | `[u8; 2]` | `pack_f4`, `unpack_f4` | Finite saturation at ±6. NaN maps to +0. Lane 0 occupies the low nibble of byte 0, lane 1 the high nibble, then lanes 2 and 3 use byte 1. |

All three use round-to-nearest with ties to even and preserve signed zero. FP4 and FP8 round directly from FP32. This avoids double rounding through binary16. Their element layouts follow the [OCP microscaling formats](https://www.opencompute.org/documents/ocp-microscaling-formats-mx-v1-0-spec-final-pdf/). The conversion policies above belong to this library.

## Tensor operations

- `dot4(a, b)` returns `?f32`. Unequal lengths return `none`. Equal empty inputs give +0. Each group of four contributes to four independent fused sums, followed by pairwise reduction and a scalar fused tail. Rounding may differ from a sequential dot product.
- `axpy(alpha, x, y)` updates a mutable slice with alpha × x + y using fused arithmetic. Unequal lengths return false and leave y unchanged.
- `relu(y)` replaces negative values in place with +0. Negative zero and NaNs retain their bits.
- `tile[R, C](a, b)` computes a (4R)×(4C) tile from packed FP32 panels. `tile_packed[A, B, R, C]` chooses each input storage type independently. Use `tensor.Block`, `HalfBlock`, `ByteBlock` or `NibbleBlock` for the four representations above.

The panel depth K is the common slice length. Unequal lengths panic before computation. At depth p, lane i of `a[p][g]` holds A[4g+i,p] and lane j of `b[p][h]` holds B[p,4h+j]. The result is indexed as `result[row][h][j]`. Accumulators start at +0 and follow increasing p, including when the panels have different formats. For K = 0 all outputs are +0.

The packed matrix operations are full-tile kernels. Callers choose the tile dimensions at compile time, prepare panels and handle incomplete edges. The kernels allocate no heap storage. The separate slice operations can retain bounds checks for dynamic lengths. Larger dimensions increase code size and register pressure. See the [NEON comparison](../benchmarks/simd/README.md) for measured shapes, scope and limits, and [Tensor comprehensions](TENSOR.md) for the planned high-level fused comprehension layer over these primitives.
