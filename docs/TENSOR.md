# Fused Tensor Comprehensions (`tensor`)

**Status** — The compiler implements a subset of each phase. The preview syntax is available directly. `@has_feature("tensor")` stays false until the full Phase 1 contract is available. See [packed and blocked products](TENSOR-EXECUTION.md#phase-2-packed-execution), [fusion regions](TENSOR-EXECUTION.md#phase-3-explicit-fusion) and [row normalization](TENSOR-EXECUTION.md#3d-multi-pass-kernels). Try [elementwise operations and reductions](../examples/tensor/ops.tin) and [fused matrix multiplication](../examples/tensor/matmul.tin). See [automatic shared storage](TENSOR-EXECUTION.md#automatic-shared-storage) with ordinary comprehensions and [resident matrix chaining](../examples/tensor/resident.tin) for explicit transfers and [warmup](TENSOR-EXECUTION.md#lightweight-and-full-warmup). See [current execution and limitations](TENSOR-EXECUTION.md#current-implementation) and [measurements](../benchmarks/tensor/README.md). The remaining sections specify the target design.

The compiler recognizes contextual headers, expands them before ordinary checking and borrow analysis, and infers extents from inputs or the destination. Use explicit slices and matrix views for inputs. Fresh results own their storage. The compiler accepts positive decimal schedule literals and automatic selection. Recognized products act on the schedule. Two-dimensional reductions also accept a depth block. General expressions use checked inline loops. Full typed plan retention, general SIMD scheduling, implicit owner projections and complete compile-time restrictions remain open.

This document specifies Tinfold's fused tensor and index comprehension construct (`tensor`), which lowers concise 1D and 2D index expressions, broadcasts, reductions, and fused epilogues to checked MIR and automatically selected CPU or GPU kernels with deterministic native performance and zero garbage collection.

See [SIMD and tensor kernels](SIMD.md) for the underlying `std/simd` and `std/tensor` APIs, [Tensor eval and example plan](analysis/TENSOR-EVALS.md) for the Phase 1 test matrix and runnable examples, [Language](LANGUAGE.md) for general syntax and traits, [Memory and ownership](MEMORY.md) for allocation scopes and borrow checking, [Diagnostics](DIAGNOSTICS.md) for error rendering contracts, and [Design decisions](DECISIONS.md) for standing toolchain contracts.

---

## 1. Design Pillars and Non-Goals

### 1.1 Pillars

1. **Delimited, contextual expression syntax:** `tensor` expressions introduce no new reserved keywords, live in [compiler data tables](../compiler/src/tables/rows.tin) per [Decisions](DECISIONS.md#6-names-live-in-data-tables), and compose with ordinary Tinfold result handling (`?`, `!`, `or`, `match`, `return`). Capability discovery uses `@has_feature("tensor")` ([Language](LANGUAGE.md#statements-and-control-flow)).
2. **Errors over panics:** Recoverable runtime failures—shape mismatches, invalid view layouts, empty extrema reductions, unsupported destination aliasing, size overflow, and allocation failure—report through one `TensorErr` error type (`T ! TensorErr`), validated atomically before the first output write.
3. **Schedule-invariant FP32 semantics:** Scheduling hints (`lanes(1)` vs `lanes(4)`, `tile(R, C)`) control traversal and vectorization without silently changing rounding order or contraction semantics. Separate `*` + `+` stays two roundings; `fma` and `dot` are explicit single-rounding contractions.
4. **First-class memory safety and `<scope>` arenas:** Fresh outputs allocate in the caller's selected or inherited allocation scope (`<scope>`, defaulting to the active arena or heap), returning owning `VecBuffer[f32]<out>` (1D) or `Mat[f32]<out>` (2D) with synthesized `Drop`. Lowering runs before `borrow.check_program`, so borrow lifetimes, escapes, and invalidations are enforced by the existing checker.
5. **No unproven assumptions:** Every bounds check and overflow check elided in MIR must be established by a width-aware proof (not assumed via LLVM fast-math or unchecked `noalias` flags, per [Decisions](DECISIONS.md#5-self-hosting-and-native-execution)).
6. **Mainline-only implementation:** The Rust seed (`bootstrap/`) is unchanged per [Decisions](DECISIONS.md#1-seed-expressive-and-trusting-the-tinfold-compiler-complete-and-checking). All compiler parsing, checking, lowering, and evals live in `compiler/src/` and `evals/mainline/`.

### 1.2 Explicit Non-Goals (Phase 1)

- Packed reduced-precision inputs (`HalfBlock`, `ByteBlock`, `NibbleBlock`) and opt-in depth-major panel packing (`std/tensor.tile_packed` remains independent in Phase 1; planned for Phase 2).
- Explicit multi-statement fusion regions (e.g., fusing Softmax's `max` → `exp` → `sum` → normalize across separate comprehensions; planned for Phase 3).
- Loop-unroll hints (`unroll(idx, F)`), cache-blocking schedules (`tile(R, C, K_block)`), and loop-interchange hints (`order(...)`).
- Rank ≥ 3 tensors, affine/stencil offsets (`A[i + 1, j]`), gather/scatter (`A[idx[i]]`), masked reductions (`sum(k if pred)`), nested or multiple reductions in one expression, and non-`f32` SIMD (`f64`, integers).
- Implicit multi-threading (callers parallelize outer loops explicitly with `thread.spawn_in`).
- Auto-vectorization of arbitrary handwritten `for` loops.

---

## 2. Syntax and Grammar

### 2.1 Expression forms

Every `tensor` construct is a brace-delimited expression returning `T ! TensorErr`:

```tin
// 1. Write into an existing destination (&!Slice[f32] or MutView2[f32]) -> void ! TensorErr
tensor C[i, j] {
    max(0.0, bias[j] + dot(k) { A[i, k], B[k, j] })
}?;

// 2. Allocate a fresh output in an explicit or inherited scope -> VecBuffer[f32]<out> ! TensorErr (1D)
//    or Mat[f32]<out> ! TensorErr (2D)
c := tensor[i, j]<scratch> {
    dot(k) { A[i, k], B[k, j] }
}?;
y := tensor[i] { alpha * x[i] + b[i] }?;

// 3. Scalar reduction -> f32 ! TensorErr
d := tensor reduce {
    dot(i) { a[i], b[i] }
}?;

// 4. Logical intermediates inside one fallible region
z := tensor fuse {
    scaled := tensor[i] { alpha * x[i] };
    yield tensor[i] { scaled[i] + b[i] };
}?;
```

Ordinary Tinfold postfix and result-handling operators (`?`, `!`, `or`, `or (err) { ... }`) attach directly after the closing `}` (or after the trailing `with ...` schedule clause):

```tin
tensor y[i] { fma(alpha, x[i], y[i]) }!;

tensor C[i, j] {
    sum(k) { A[i, k] * B[k, j] }
} or (err) {
    return err;
};

return tensor C[i, j] {
    max(0.0, C[i, j])
};
```

Discarding a `void ! TensorErr`, `f32 ! TensorErr`, `VecBuffer[f32] ! TensorErr`, or `Mat[f32] ! TensorErr` expression without handling its error is rejected with `E0534` (`DiscardedResult`). Implementation note: `discard_value` in `compiler/src/check/lower.tin` must check discarded `Result` errors before running synthesized cleanup on linear `Mat[f32]`/`VecBuffer[f32]` payloads so owning tensor results cannot silently drop `TensorErr`.

### 2.2 Formal Grammar (EBNF)

```ebnf
tensor_expr      := "tensor" tensor_head "{" tensor_body "}" [ tensor_schedule ]
                  | tensor_fusion ;
tensor_fusion    := "tensor" "fuse" [ "<" scope_name ">" ] "{"
                    binding { binding } "yield" logical [ tensor_schedule ] ";" "}" ;
binding          := ident ":=" logical ";" ;
logical          := "tensor" "[" index_binders "]" "{" tensor_body "}" ;

tensor_head      := ident "[" index_binders "]"
                  | "[" index_binders "]" [ "<" scope_name ">" ]
                  | "reduce" ;

index_binders    := ident [ "," ident ] ;

tensor_schedule  := "with" schedule_hint { "," schedule_hint } ;
schedule_hint    := "tile" "(" expr "," expr [ "," expr ] ")"
                  | "pack" "(" ident ")" "<" scope_name ">"
                  | "lanes" "(" ( "auto" | expr ) ")" ;

tensor_body      := tensor_expr_inner ;
index_args       := ident [ "," ident ] ;
tensor_expr_inner := literal | ident | ident "[" index_args "]"
                   | "(" tensor_expr_inner ")" | "-" tensor_expr_inner
                   | tensor_expr_inner ( "+" | "-" | "*" | "/" ) tensor_expr_inner
                   | tensor_call | tensor_reduction ;

tensor_reduction := ( "sum" | "max" | "min" ) "(" ident ")" "{" tensor_expr_inner "}"
                  | "dot" "(" ident ")" "{" tensor_expr_inner "," tensor_expr_inner "}" ;

tensor_call      := ( "max" | "min" ) "(" tensor_expr_inner "," tensor_expr_inner ")"
                  | "fma" "(" tensor_expr_inner "," tensor_expr_inner "," tensor_expr_inner ")"
                  | "sqrt" "(" tensor_expr_inner ")" ;
```

`tensor_expr_inner` uses ordinary arithmetic precedence and associativity. It permits contextual `f32` decimal literals, captured scalar `f32` names, indexed tensor reads (`ident "[" index_args "]"`), unary `-`, binary `+ - * /`, parentheses, and `tensor_call`. In Phase 1, `tensor_body` may contain at most one `tensor_reduction`, optionally wrapped by elementwise operations (a fused epilogue) that do not reference the reduction binder.

### 2.3 Contextual Parsing and Disambiguation

The compiler resolves the standard tensor types and helpers by declaration identity through the builtin tables, even without a source import. An explicit import is still needed to name the module in user code. No new reserved keywords are added. `tensor`, `reduce`, `sum`, `dot`, `max`, `min`, `fma`, `sqrt`, `tile`, `auto`, and `lanes` are contextual words looked up through `compiler/src/tables/`. (`with` is already `TokenKind.KwWith`.)

Existing valid Tinfold expressions using `tensor` as an identifier, module alias, or type name must keep working unchanged:

```tin
tensor.dot4(a, b)      // module-qualified call
tensor[i]              // slice indexing
tensor[i] < limit      // indexed comparison
tensor[T](x)           // generic call
if tensor[i] { ... }   // indexed bool condition
```

The expression parser commits to `tensor_expr` only when a complete header matches:

| Form | Lookahead / Gate |
| --- | --- |
| Write-into-existing | `Ident("tensor")` followed by `Ident` `[` `ident` (`,` `ident`)? `]` `{` |
| Fresh output (explicit scope) | `Ident("tensor")` followed by `[` `ident` (`,` `ident`)? `]` `<` `scope` `>` `{` |
| Fresh output (inherited scope) | `Ident("tensor")` followed by `[` `ident` (`,` `ident`)? `]` `{` **only when `p.allow_struct_lit` is `true`** |
| Scalar reduction | `Ident("tensor")` followed by `Ident("reduce")` `{` |

Gating the unscoped fresh form on `p.allow_struct_lit` (the same flag used for `Type { ... }` struct literals in `if`/`for` conditions) eliminates the `if tensor[i] { ... }` collision, since a `VecBuffer[f32] ! TensorErr` is never a valid condition anyway. Requiring `tensor reduce { ... }` avoids colliding with a struct literal for a user type named `tensor`.

`with ...` is parsed as part of `tensor_expr` immediately after `}` before returning to the postfix-expression parser, so `?`, `!`, and `or` require zero special-case grammar.

---

## 3. `std/tensor` Types and Library API

### 3.1 Rank-1 and Rank-2 Types

Rank-1 inputs and destinations reuse `&Slice[f32]` and `&!Slice[f32]`. Rank-2 adds two `Copy` borrowed view types and one linear owning matrix type in `lib/std/tensor.tin`:

```tin
pub type TensorErr error {
    ShapeMismatch;
    InvalidLayout;
    EmptyReduction;
    AliasingConflict;
    Overflow;
    OutOfMemory;
}

pub type View2[T] struct {
    priv data: &Slice[T];
    priv rows: usize;
    priv cols: usize;
    priv stride: usize;
}

pub type MutView2[T] struct {
    priv data: &!Slice[T];
    priv rows: usize;
    priv cols: usize;
    priv stride: usize;
}

pub type Mat[T] struct {
    priv data: VecBuffer[T];
    priv rows: usize;
    priv cols: usize;
}
```

| Rank | Read input | Write destination | Fresh result |
| --- | --- | --- | --- |
| 0 | `f32` | — | `f32` |
| 1 | `&Slice[f32]` | `&!Slice[f32]` | `VecBuffer[f32]<out>` |
| 2 | `View2[f32]` | `MutView2[f32]` | `Mat[f32]<out>` |

RHS indexing also accepts fixed arrays, mutable slices, mutable views, and owned or borrowed `VecBuffer[f32]` and `Mat[f32]`. Project owners as shared slices or views for the duration of the expression, preserving the backing region without moving the owner. For example, `x := tensor[i] { a[i] + b[i] }?;` can feed `y := tensor[i] { x[i] * scale }?;`. Write heads still require a mutable slice or mutable view.

### 3.2 Construction, Slicing, and Invariants

All fields of `View2`, `MutView2`, and `Mat` are `priv` ([Language](LANGUAGE.md#module-paths-and-visibility)), so only `std/tensor` can construct or mutate them. Constructors validate layout invariants once using `std/num.checked_mul` and `checked_add` (never raw `*`/`+`, which could panic on overflow before returning `TensorErr.Overflow`):

- `stride >= cols` (required even when `rows == 0`, otherwise `TensorErr.InvalidLayout`).
- If `rows > 0 && cols > 0`:
  - `last_row := num.checked_mul[usize](rows - 1, stride)` (`TensorErr.Overflow` on failure).
  - `required := num.checked_add[usize](last_row, cols)` (`TensorErr.Overflow` on failure).
  - `required <= data.len` (`TensorErr.InvalidLayout` on failure).
- If `rows == 0 || cols == 0`: skip span arithmetic (never evaluate `rows - 1` when `rows == 0`).

For subviews, validate the logical half-open ranges first. If either resulting extent is zero, use a zero-length prefix of the parent data with the original region and stride. Do not compute an offset for an empty window at the bottom or right boundary. Otherwise check the start offset and occupied span before slicing.

Free functions in `lib/std/tensor.tin`:

- `view2[T]<src>(data: &<src>Slice[T], rows: usize, cols: usize, stride: usize) -> View2[T]<src> ! TensorErr`
- `row_major[T]<src>(data: &<src>Slice[T], rows: usize, cols: usize) -> View2[T]<src> ! TensorErr` (shorthand with `stride = cols`)
- `mut_view2[T](data: &!Slice[T], rows: usize, cols: usize, stride: usize) -> MutView2[T] ! TensorErr`
- `row_major_mut[T](data: &!Slice[T], rows: usize, cols: usize) -> MutView2[T] ! TensorErr`
- `subview2[T]<src>(v: View2[T]<src>, r0: usize, r1: usize, c0: usize, c1: usize) -> View2[T]<src> ! TensorErr` (preserves parent `stride` and `<src>` provenance; validates `r0 <= r1 <= v.rows` and `c0 <= c1 <= v.cols` with checked arithmetic)
- `subview2_mut[T](v: MutView2[T], r0: usize, r1: usize, c0: usize, c1: usize) -> MutView2[T] ! TensorErr`
- `mat_view[T](m: &Mat[T]) -> View2[T]` and `mat_mut_view[T](m: &!Mat[T]) -> MutView2[T]` (infallible; `Mat[T]` maintains `data.len == rows * cols` and `stride == cols` as a private invariant)
- `mat_as_slice[T](m: &Mat[T]) -> &Slice[T]` and `mat_as_mut_slice[T](m: &!Mat[T]) -> &!Slice[T]` (never expose `&!VecBuffer[T]`, which would allow callers to resize backing storage and break `rows * cols == data.len`)
- Shape getters via a `Shape2` trait (or concrete `view2_rows` / `mut_view2_rows` / `mat_rows` wrappers) exporting `tensor.rows(&v)`, `tensor.cols(&v)`, and `tensor.stride(&v)`, matching `lib/std/col.tin`'s `Len` pattern.

### 3.3 Ownership, `Drop`, and `<scope>` Arenas

- **`View2[T]` and `MutView2[T]`** derive `Copy` automatically and carry the borrow regions of their inner slice. Neither owns storage or implements `Drop`.
- **`Mat[T]`** is linear and receives **synthesized fieldwise destruction** (no custom `Drop` needed; mirrors `Queue[T]` in `lib/std/queue.tin`):
  - Moving `Mat[T]` transfers ownership of its inner `VecBuffer[T]`.
  - Dropping a heap-backed `Mat[T]` frees its backing block.
  - Dropping an arena-backed `Mat[T]` accounts for ownership (and `mir/buffers.tin` elides the runtime drop call when arena backing is proven), with storage reclaimed in bulk at arena exit.
  - Views returned by `mat_view(&m)` / `mat_mut_view(&!m)` tie directly to `m`'s region; moving or dropping `m` while a view is live is rejected by `borrow/check.tin` (`E0419`).
- **Fresh output allocation (`tensor[i, j]<scope> { ... }`):**
  - Validates all shapes, reduction emptiness, and `rows * cols` / `count * 4` byte overflow **before** allocating, so a failed comprehension never wastes bump space in a long-lived arena ([Memory](MEMORY.md#stores-and-results)).
  - Allocates initialized storage via `vec.alloc[f32](count)<scope>` (`MirOp.BufReserve` with `init_len` flag), mapping `AllocErr.OutOfMemory` to `TensorErr.OutOfMemory`. (Accepting zero-initialization in Phase 1 avoids uninitialized-memory proofs; eliding initialization after full-coverage proofs is a future optimization.)
  - When `<scope>` is omitted, inherits the active allocation scope (enclosing `with arena`, `with heap`, or thread arena).

---

## 4. Static Semantics, Index Rules, and Numerical Contract

### 4.1 Index Binding, Shapes, and Broadcasting

- Every index variable has type `usize` and exactly one logical extent.
- Output binders (`C[i, j]` or `[i, j]`) must be distinct (`C[i, i]` is a compile-time error).
- A repeated input index such as `A[i, i]` reads a diagonal and requires equal extents on both axes. Treat it as non-contiguous for vectorization. A reduction binder is visible only inside its braces.
- `tensor reduce` requires exactly one reduction (E0585 if absent). Output forms allow zero or one.
- A reduction binder (`sum(k)`) must not shadow an output binder and must appear in at least one RHS operand.
- Index binders occur only in subscripts. Every free index used in the RHS must be bound by the destination (or enclosing reduction); unbound indices are rejected at compile time.
- **Extent inference:**
  - For write-into-existing (`tensor C[i, j] { ... }`), `i` gets `C.rows` and `j` gets `C.cols`. Every RHS operand indexed by `i`, `j`, or `k` contributes a runtime equality check against that index's extent; any mismatch returns `TensorErr.ShapeMismatch`.
  - For fresh output (`tensor[i, j] { ... }`), each output index must appear in at least one RHS operand (e.g., `tensor[i, j] { bias[j] }` is a compile-time error because `i` has no extent source).
- **Broadcasting = index omission only:**
  - Scalar `alpha`, row vector `bias[j]`, and column vector `row_scale[i]` broadcast over omitted axes.
  - Length-1 dimensions do **not** implicitly broadcast to arbitrary extents (no NumPy-style dim-1 broadcasting in Phase 1).
- **Phase 1 kernel body restrictions:**
  - Element type `f32` only; no implicit integer/float casts.
  - Plain index identifiers only in operand subscripts (reject `A[i + 1, j]`, `A[idx[i]]`).
  - At most one reduction per expression, no nested reductions, no arbitrary function calls, no control flow (`if`/`match`/`for`), and no fallible/side-effecting subexpressions inside the body.

### 4.2 Floating-Point Semantics (Schedule-Invariant)

All arithmetic uses strict IEEE-754 FP32 with no LLVM `fast`/`reassoc`/`contract` flags:

| Construct | Semantics |
| --- | --- |
| `a + b`, `a - b`, `a * b`, `a / b`, `-a` | Standard IEEE-754 FP32 operations. `a * b + c` performs two roundings. |
| `fma(a, b, c)` | Single-rounding fused multiply-add (`@simd_fma` / `@simd_fma_scalar`). |
| `sqrt(a)` | IEEE-754 FP32 square root (`@simd_sqrt` / scalar `llvm.sqrt.f32`). |
| `max(a, b)` | Ordered comparison: if `a > b` select `a`, else select `b` (matches `tensor.relu`: `max(0.0, x)` preserves `-0.0` and NaN payloads). |
| `min(a, b)` | Ordered comparison: if `a < b` select `a`, else select `b`. |
| `sum(k) { expr }` | Increasing-`k` left fold starting at `+0.0`. Empty extent (`K == 0`) yields `+0.0`. |
| `dot(k) { a, b }` | Increasing-`k` `fma(a, b, acc)` starting at `+0.0` (matches `tensor.tile`'s accumulation order). Empty extent (`K == 0`) yields `+0.0`. |
| `max(k) { expr }` / `min(k) { expr }` | Increasing-`k` left fold initialized from `k = 0` using the ordered binary rule above. Empty extent (`K == 0`) returns `TensorErr.EmptyReduction` when the reduction is evaluated. |

**Reproducibility boundary.** On a given supported target with the same floating-point environment, require identical non-NaN result bits across schedules, including zeros, infinities and subnormals. Preserve the selected operand bits for ordered selection with identical inputs. For NaNs generated by arithmetic, require NaN classification only. Payload and sign may vary, including when a later selection forwards that NaN. Implement unary minus as sign-bit inversion, including for zero and NaNs. Scalar cleanup must use the same operand order and contraction policy as vector code.

**Schedule invariance.** Vector lanes may evaluate independent columns and matrix tiles may evaluate multiple rows and columns. Each cell retains its increasing reduction order and rounding points. Scalar reductions have no independent output axis. For an explicit tree reduction the existing [fixed-width library](SIMD.md) provides `tensor.dot4`.

### 4.3 Empty Shapes

Empty `0×N`, `M×0`, and `0×0` views are valid:

| Case | Result |
| --- | --- |
| `sum` or `dot` over `K == 0` | `+0.0`, then apply any epilogue |
| `max(k)` or `min(k)` over `K == 0` with nonempty output (`M > 0 && N > 0`) | `TensorErr.EmptyReduction` |
| `max(k)` or `min(k)` over `K == 0` with empty output (`M == 0 \|\| N == 0`) | Success (zero output elements evaluated) |
| Incompatible shapes with empty destination (e.g., `C` is `0×5`, `A` is `0×3`) | `TensorErr.ShapeMismatch` |

---

## 5. Failure Atomicity and Aliasing Safety

### 5.1 Preflight Execution Order

Every `tensor` expression executes in seven ordered stages so that **no destination element is written if any recoverable `TensorErr` occurs**:

1. Capture operand descriptors and scalar values once in source order before validation. Snapshot scalars by value even if their storage overlaps the destination. Indexed operands retain their backing storage.
2. Resolve and validate all index extents (`TensorErr.ShapeMismatch`).
3. Validate reduction emptiness (`TensorErr.EmptyReduction`) and checked element/byte counts (`rows * cols`, `count * 4`, occupied spans → `TensorErr.Overflow`, enforced even under `--no-overflow-checks`).
4. Validate destination aliasing (`TensorErr.AliasingConflict`).
5. Allocate fresh output if requested (`TensorErr.OutOfMemory`).
6. Execute the selected kernel with no further recoverable errors. Complete any device work or safe CPU retry before publishing the result.
7. Return `void` / `f32` / `VecBuffer[f32]` / `Mat[f32]`.

### 5.2 Aliasing Rules (`&` vs `&!`)

Within one thread, Tinfold permits `&` and `&!` to alias ([Memory](MEMORY.md#inferred-invalidation), [Decisions](DECISIONS.md#9-memory-and-threads)), and regions are not index-precise ([Memory](MEMORY.md#9-special-cases-and-limits)). Therefore, borrow checking guarantees storage liveness but cannot statically prove `C` is disjoint from `A` or `B`.

Phase 1 enforces exact coordinate-preserving safety:

1. **Fresh `<scope>` outputs:** Disjoint from all inputs by construction; no runtime alias check emitted.
2. **Existing destination (`&!Slice[f32]` or `MutView2[f32]`):**
   - Each nonempty RHS operand is compared against the destination's occupied bounding byte interval `((rows - 1) * stride + cols) * 4` (for 1D: `len * 4`; empty views overlap nothing).
   - **Conservative bounding interval:** Strided subviews of the same backing buffer whose bounding intervals intersect are conservatively rejected in Phase 1 (documented explicitly).
   - **Exact coordinate-preserving exception:** An overlapping RHS operand is permitted **only** when every output coordinate maps to the exact same element address as the destination:
     - Same starting address (`SameStart`),
     - Same logical dimensions and stride,
     - Identical index order (`C[i, j]` reading `C[i, j]`, `y[i]` reading `y[i]`), and
     - No reduction-dependent or cross-coordinate access (`C[j, i]`, `C[i, j] + bias[j]` with `bias` borrowed from the first row of `C`, `sum(k) { C[i, k] * B[k, j] }` all fail with `TensorErr.AliasingConflict` on overlap).
   - Every RHS operand is checked independently; one exact-match operand does not exempt another overlapping operand.

Compare occupied spans, excluding unused trailing storage. Compute byte lengths with checked arithmetic. For ordered start addresses compare their distance with the earlier span length, avoiding a potentially overflowing end address. Empty spans are disjoint even at equal starts. A constant subscript such as `y[0]` is a static E0585, never a runtime alias test.

To support this without exposing raw pointer arithmetic to user code, add one internal checked range-comparison primitive (returning a 3-way enum `Disjoint | SameStart | PartialOverlap`) that preserves slice provenance in MIR. Do not emit LLVM `noalias` solely from `&!`.

---

## 6. Schedule Hints

Omit hints for portable code. The same program may use different kernels for different calls. Hints after the closing brace describe logical work and introduce no instruction set requirement.

| Hint | Contract |
| --- | --- |
| omitted or `lanes(auto)` | Choose CPU scalar, fixed or scalable vectors, matrix tiles or GPU execution using the [dispatch policy](TENSOR-EXECUTION.md#kernel-selection-and-dispatch). |
| `lanes(1)` | Use scalar tensor lowering as a reference. |
| `lanes(W)`, W > 1 | Group up to W consecutive elements on the last output axis. Split groups across registers, predicate, or use scalar cleanup as needed. No native width is promised. |
| `tile(R, C)` | Partition 2D output into logical rectangles, clipping at edges. The backend may subdivide each rectangle into smaller register tiles. |
| `tile(R, C, K)` | Visit ordered depth panels of at most K terms in a 2D reduction. |
| `pack(input)<scope>` | Reserve a lossless scratch panel in the named allocator for a canonical FP32 product with a depth block. See [packing restrictions](TENSOR-EXECUTION.md#phase-2-packed-execution). |

Sizes must be positive compile-time `usize` values. Reject duplicate hints, zero, nonconstant or overflowing arguments and tiles on other ranks (E0586). Resolve hints independently of order. No width list, divisibility condition or architecture-specific expansion limit applies. Clip by remaining extent before addition. Use counted loops when expanding a hint would exceed the backend's code budget.

Reserve bare `auto` only in the hint argument. Explicit W > 1 requires an output axis and each input must omit the last output binder (broadcast) or use it exactly once in a unit-stride dimension. Reject incompatible mappings including diagonal reads and transpose with E0587. Automatic scheduling can fall back to scalar for such mappings. Explicit groups constrain matrix candidates too. The four-lane API in [std/simd](SIMD.md) retains its fixed behavior.

---

## 7. Compiler Architecture, MIR Lowering, and Bounds Elimination

### 7.1 Pipeline Placement

Per [compiler/src/driver/compile.tin](../compiler/src/driver/compile.tin#L550-L649):

```text
syntax/parser (contextual tensor AST)
  ↓
check/tensor_* (binding, shapes, aliasing plan, schedule validation)
  ↓
check/tensor_lower (shared preflight + dispatch + checked kernel variants)
  ↓
resolve_calls → dropflags → finish.check_mir (callscope + borrow)
  ↓
flowmode → proven.specialize → specialize → elide_checks → bufproof.simplify
  ↓
reachable → llvm/emit (llvm/simd, llvm/memory)
```

Keep tensor analysis and lowering in focused modules under `compiler/src/check/` (`tensor_bind.tin`, `tensor_plan.tin`, `tensor_lower.tin`) rather than growing `check/lower.tin`. Keep the checked `TensorPlan` internal and transient—no new persistent MIR tensor dialect in Phase 1.

Keep logical expression and ordered reduction, index-to-axis mappings, physical storage descriptors, and schedule separate in the plan. Validate a plan before choosing scalar or vector emission. Build scalar emission first as a reference. Preserve the ability to connect plans before emitting MIR for [explicit fusion](TENSOR-EXECUTION.md#phase-3-explicit-fusion).

Lowering before borrow checking is necessary. The new operations also require explicit integration.

- Share access classification across scalar and vector operations (read/write, backing slice, index, value and width). Audit region propagation, liveness, summaries, escape checks, scoped-thread conflicts, and optimizer invalidation. A vector load reads the source region and a vector store writes its destination even when no scalar tail runs. The overlap primitive consumes descriptors without reading element values or returning addresses. Verify effects through calls and copied views.
- `mir/proven.tin` continues to specialize `<out>` storage proofs (`ProvenEq`/`ProvenOutlives`) on enclosing functions without changes (it does not prove numeric bounds).
- Mark tensor execution as runtime-only before schedule selection. Preserve a comptime rejection point in checked MIR (E0703, operation `tensor`) even for scalar reductions, empty shapes and `lanes(1)`. Do not rely on reaching SIMD instructions.

### 7.2 Width-independent memory proofs

Represent physical vectors internally by element type and fixed count or scalable minimum count. Track the actual active prefix separately. A logical schedule group can span several physical operations. A packed storage block can supply multiple compute vectors. Neither determines accumulator shape.

`MirOp.SliceLoadVector` and `MirOp.SliceStoreVector` access one contiguous prefix of A elements. Check `A <= capacity && offset <= len && A <= len - offset` before accessing memory (E0602 on failure). Validate the entire store before any write. A zero prefix touches no memory. Existing fixed-width library accesses use their declared count. Inactive lanes cannot read, write or affect results. Use scalar cleanup when the backend cannot suppress inactive accesses.

```text
base = 0
while base < end:
    remaining = end - base
    active = min(remaining, current_capacity)
    compute full vector, predicated prefix or scalar remainder
    base = base + active
```

Require positive capacity and advance by the count actually processed. Bound each row by its view, logical tile and group end. A proof must establish `base <= end <= len` independently of wrapping subtraction, and `active <= end - base`. Extend `WindowGe` and duplicate-access tracking to carry constant or dynamic widths. Reuse only a dominating proof for the same live slice and offset covering at least the requested prefix. Scalar access proves one element. Invalidate on relevant mutations, vector-length changes or joins without a common proof. Retain checks on proof loss or guard eviction, including under `--no-overflow-checks`.

### 7.3 Backend lowering

Emit fixed LLVM vectors such as `<N x float>` or scalable vectors such as `<vscale x N x float>` with backend-supported predication. Keep scalable values and matrix state local to the kernel. The public ABI passes ordinary descriptors and scalars. Derive alignment from the storage proof (normally 4 bytes for FP32 slices, possibly 1 for packed bytes). Preserve strict arithmetic without fast-math flags.

Emit equivalent checked memory effects for matrix operations, including each active row and column. Verify every variant before specialization. Share the preflight and output owner across variants. See [kernel selection and dispatch](TENSOR-EXECUTION.md#kernel-selection-and-dispatch) for feature guards, cost selection and SME2.

---

## 8. Diagnostics (`E0580–E0589`)

Following the [planned diagnostic reservations](DIAGNOSTICS.md#planned-diagnostic-ranges), reserve `E0580–E0589` for compile-time tensor diagnostics. Existing codes (`E0402`, `E0418`, `E0419`, `E0504`, `E0534`, `E0602`, `E0703`) are reused where their meaning already matches.

| Code | Condition |
| --- | --- |
| `E0580` | Duplicate index binder (`tensor C[i, i]` or reduction binder shadowing output binder) |
| `E0581` | Unbound index variable in tensor body |
| `E0582` | Output index has no extent source in fresh `tensor[i, j]` expression |
| `E0583` | Unused reduction binder (does not appear in reduction body) |
| `E0584` | Unsupported operand type or rank mismatch (e.g., 2D indexing on `&Slice[f32]`, non-`f32` element) |
| `E0585` | Unsupported expression inside tensor body (missing scalar reduction, nested/multiple reductions, constant or computed subscript, call, control flow) |
| `E0586` | Invalid schedule hint (nonconstant, zero or overflowing size, duplicate hint, tile on 1D) |
| `E0587` | Incompatible explicit `lanes(W)` schedule for W > 1 (on `tensor reduce` or non-contiguous output axis) |
| `E0588` | Write destination is not mutable (`&Slice[f32]` or `View2[f32]` instead of `&!Slice[f32]` or `MutView2[f32]`) |
| `E0589` | Unsupported tensor fusion plan, binding or use |

---

## 9. Tooling and Phased Rollout

Per [Decisions](DECISIONS.md#11-comptime-const-generics-and-reflection), tooling updates ship with the syntax in Phase 1: `compiler/src/format/`, `compiler/src/lint/`, `compiler/src/ide/`, `tools/tree-sitter-tinfold/`, and `tools/zed/`.

### Phase 1 (Initial Deliverable)

The first performance milestone is [automatic CPU/GPU matrix multiplication](TENSOR-EXECUTION.md#phase-1-automatic-cpu-and-gpu-execution), including fused bias and ReLU. Exercise both paths across workloads using the same unhinted expression on capable systems. Benchmark the same typed operation on optimized CPU, GPU and automatic selection before expanding kernel coverage.

- `TensorErr`, `View2[T]`, `MutView2[T]`, `Mat[T]`, `Shape2`, constructors, and `subview2` in `lib/std/tensor.tin`.
- Contextual `tensor` parser, `check/tensor_*` modules, `E0580–E0588` diagnostics, and `E0534` discard check for linear `Result` payloads.
- `MirOp.SliceLoadVector`, `MirOp.SliceStoreVector`, width-aware `WindowGe` proofs in `mir/buffers.tin`/`mir/bounds.tin`, and internal 3-way slice-overlap primitive.
- Mainline evals (`evals/mainline/tensor/`): positive, negative, and exact `diag_*` coverage across syntax, shapes, layouts, aliasing, failure atomicity, `<scope>` ownership/escapes, IEEE-754 edge cases (NaNs, `-0.0`, subnormals, partial vectors and tiles), and schedules; `scripts/diagnostics-coverage.sh` and `scripts/selfhost.sh` passing.
- Release-mode LLVM IR and target assembly inspection verifying the selected vector or matrix operations, zero intermediate Tinfold tensor allocations, no hot-loop shape/overflow/per-lane bounds checks, and benchmarks against handwritten `std/simd` / `std/tensor` kernels.

Develop the CPU and GPU kernels against a shared reference and benchmark fixture alongside the library types, syntax and validation. Integrate both through shared preflight, checked memory effects and selection. Add ordinary regression evals before fixing discarded results. Complete width-independent scheduling, SME2 coverage and release verification in this phase. Ship tooling alongside syntax and gate feature discovery on complete Phase 1 support.

### Phase 2 (Packed Precision & Blocking)

[Packed execution](TENSOR-EXECUTION.md#phase-2-packed-execution) adds explicit packed storage, decoding, reusable scratch and reduction blocking. Affine offsets, other compute types and alternative reduction orders have independent prerequisites.

### Phase 3 (Multi-Statement Fusion)

[Explicit fusion](TENSOR-EXECUTION.md#phase-3-explicit-fusion) connects typed plans inside one fallible region. Ordinary sequential expressions retain their individual validation, allocation and write effects.
