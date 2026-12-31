# `std:math`: Generic Numeric Math Library

**Status:** Increment 1 implemented (`lib/std/math.tin`, `lib/std/math/ops.tin`); Increments 2–3 planned

## 1. Motivation

Tinfold's standard library currently exposes low-level numeric primitives in [`lib/std/num.tin`](../lib/std/num.tin): checked/wrapping arithmetic, bit-cast helpers (`f32_bits`/`f64_bits`), width-suffixed `f32_sqrt`/`f64_sqrt`, and an unconstrained `max[T]`. It has no `abs`, `min`, `clamp`, float classification, rounding, or transcendental functions, and callers must spell concrete widths (`f32_sqrt` vs `f64_sqrt`) even when the argument type is already known.

This specification defines `lib/std/math.tin`:
- Generic numeric wrappers whose type parameter is inferred from typed arguments (`math.abs(x)`, `math.min(a, b)`, `math.clamp(x, lo, hi)`, `math.sqrt(x)`).
- Nominal trait constraints on type parameters so invalid combinations fail at compile time with `E0529` — in particular, `math.abs` rejects unsigned integers (`u8`, `u16`, `u32`, `u64`, `usize`) and `math.sqrt` rejects integers.
- Zero runtime overhead through static monomorphization and `@inline` forwarding.

## 2. Module Placement: `std:math` vs `std:num`

The new API lives in a dedicated **`lib/std/math.tin`** module rather than expanding `lib/std/num.tin`:

1. **Seed boundary ([Decisions §1](DECISIONS.md#1-seed-expressive-and-trusting-the-tinfold-compiler-complete-and-checking)):** `compiler/src` imports `std:num` across ~25 modules (`symbols.tin`, `check/lower.tin`, `comptime/*`, `interp/*`, `driver/*`, `syntax/*`). Everything in `std/num.tin` must remain accepted by the C11 seed in `bootstrap/`. Putting trait-constrained float/math APIs in `std:math` keeps the seed untouched.
2. **Separation of concerns:** `std:num` stays focused on low-level machine/radix primitives (`checked_*`, `wrapping_*`, `mul_high`, `ctz`/`clz`, `f32_bits`/`f64_bits`, `f32_sqrt`/`f64_sqrt`, `align_up`, `parse_uint`). `std:math` builds the typed mathematical API on top of `std:num`.
3. **Unchanged `std:num` and `std:cmp`:** `num.max[T]` stays in `std:num` for existing callers (including the compiler), and `std.cmp.Ord` stays unchanged. `math.max` does not reuse `num.max` because `num.max` returns the right operand whenever `left > right` is false (operand-order-dependent on NaN and opposite signed zeros).

## 3. Trait Hierarchy & Surface Area

Tinfold supports nominal traits with associated types, static monomorphized dispatch, and an orphan rule ([Language](LANGUAGE.md#coherence-and-orphan-rule)): external modules cannot implement a `std:math` trait for primitive types, though user modules *may* implement a `std:math` trait for their own nominal structs or declare their own traits for primitives. All primitive implementations live in `lib/std/math.tin` alongside the trait declarations (not relying on the compiler-internal cross-`std` exception in `check/lower.tin:2170`).

Tinfold traits do **not** have supertraits (`T: Float` does not imply `T: Signed + Number`; generic algorithms needing multiple bounds list them explicitly with `+`). To keep implementation repetition small ([Decisions §13](DECISIONS.md#13-what-every-solution-optimizes-for)), each trait holds only the minimal width- or representation-dependent primitives, while derived operations are shared generic functions:

| Trait | Supplied primitive impls | Primitives excluded | Minimal trait methods |
| --- | --- | --- | --- |
| `Number` | `u8`, `u16`, `u32`, `u64`, `usize`, `i8`, `i16`, `i32`, `i64`, `isize`, `f32`, `f64` | `bool`, `char`, `str` | `min`, `max`, `clamp` *(see §4.1)* |
| `Signed` | `i8`, `i16`, `i32`, `i64`, `isize`, `f32`, `f64` | All unsigned ints (`u8..usize`) | `abs` |
| `SignedInt` | `i8`, `i16`, `i32`, `i64`, `isize` | Unsigned ints, floats | `type Unsigned;`, `checked_abs`, `unsigned_abs` |
| `Float` | `f32`, `f64` | All integers | Width-dependent IEEE-754 primitives (bit classification, `copysign`, `sqrt`, rounding in Increment 2, zero-arg constants) |

### Canonical Call Style and `E0532` Compatibility

Tinfold's concrete method lookup (`f64.abs(x)`) considers all transitively imported public traits ([Language](LANGUAGE.md#trait-dispatch)). Adding `std:math` to an import graph can make a concrete `f64.abs(x)` call ambiguous (`E0532`) if another visible trait also defines `abs` on `f64`.
- **Canonical spelling:** call the generic module wrappers (`math.abs(x)`, `math.min(a, b)`, `math.sqrt(x)`). These dispatch through the wrapper's explicit trait bound and remain unambiguous even when another trait defines `abs` on `f64`.
- **Escape hatch:** `math.Signed.abs[f64](x)` (trait-qualified dispatch) also avoids `E0532`.
- **Zero-argument generic constructors:** functions with no value parameter (e.g. `math.nan[f32]()`, `math.infinity[f64]()`) infer `T` from expected return type when present (e.g. `x: f64 = math.nan();`, per `check/lower.tin:2732–2736`); when no type context exists, pass an explicit type argument or use `math.Float.nan[f32]()`.

### Why Traits Instead of `comptime if` + `meta.type_info[T]()`

Both monomorphize to identical machine code, but traits make the type constraint part of the signature, surface in LSP hover/docs, and produce standard `E0529` diagnostics at the call site rather than failing inside the body via `meta.error(...)`.

## 4. Staged Scope & Exact Semantics

Implementation is split into three independently verifiable increments.

### Increment 1 — Core (`abs`, `checked_abs`, `unsigned_abs`, `min`, `max`, `clamp`, `sqrt`, classification, `copysign`)

#### 4.1 Shared Int + Float Functions

| Function | Signature | Integer Semantics | Float (`f32`, `f64`) Semantics |
| --- | --- | --- | --- |
| `abs` | `fun abs[T: Signed](x: T) -> T` | `if x < 0 { return -x; } return x;` (see overflow table below) | Clears sign bit (`f32_bits(x) & 0x7FFF_FFFF` / `f64_bits(x) & 0x7FFF_FFFF_FFFF_FFFF`). `-0.0` → `+0.0`, `±inf` → `+inf`, NaN sign bit cleared with payload preserved, never panics |
| `min` | `fun min[T: Number](a: T, b: T) -> T` | `if a < b { return a; } return b;` | Deterministic non-NaN-preferring min with ordered zeros (table below) |
| `max` | `fun max[T: Number](a: T, b: T) -> T` | `if a > b { return a; } return b;` | Deterministic non-NaN-preferring max with ordered zeros (table below) |
| `clamp` | `fun clamp[T: Number](x: T, lo: T, hi: T) -> T` | Panics if `lo > hi`; else clamps to `[lo, hi]` | Direct comparisons after bound check (below); preserves in-range zero sign and NaN |

**Overflow behavior of `abs(T::MIN)` on signed integers across execution modes:**

| Mode | Result for `math.abs[i32](-2147483648)` |
| --- | --- |
| Native, default | Panic `E0604` (integer overflow) |
| Native, `--no-overflow-checks` | Wraps to `-2147483648` (negative; matches checked-disabled `-x` in [Compiler](COMPILER.md)) |
| Interpreter, default | Panic `E0604` |
| Interpreter, `--no-overflow-checks` | `E0901` (unsupported flag in interpreter) |
| Comptime | Compile error `E0711` (comptime trap on overflow) |

**Deterministic float `min` / `max` contract** (stronger than Rust's `f64::min`/`f64::max`, which leave opposite signed zeros unspecified):

| Inputs (`a, b`) | `math.min(a, b)` | `math.max(a, b)` |
| --- | --- | --- |
| `-0.0, +0.0` | `-0.0` | `+0.0` |
| `+0.0, -0.0` | `-0.0` | `+0.0` |
| `-0.0, -0.0` | `-0.0` | `-0.0` |
| `NaN, x` (non-NaN `x`) | `x` | `x` |
| `x, NaN` (non-NaN `x`) | `x` | `x` |
| `NaN, NaN` | quiet NaN (no payload guarantee) | quiet NaN (no payload guarantee) |

Signaling NaNs are treated as NaN (quieted if returned); no payload preservation is guaranteed when both operands are NaN.

**Float and integer `clamp` contract:**
Do **not** implement `clamp` as `min(max(x, lo), hi)` on floats — that would rewrite an in-range `-0.0` to `+0.0` (e.g. `clamp(-0.0, +0.0, 1.0)`) and could swallow a NaN input. Instead:

```tin
if !(lo <= hi) {
    @panic("invalid clamp bounds");
}
if x < lo {
    return lo;
}
if x > hi {
    return hi;
}
return x;
```

For floats, `!(lo <= hi)` traps both `lo > hi` and any NaN bound (`lo` or `hi` is NaN). When `x` is NaN, both `x < lo` and `x > hi` are `false`, so `x` (NaN) is returned unchanged. When `x` is `-0.0` and `lo` is `+0.0`, `-0.0 < +0.0` is `false`, preserving `-0.0`. For integers, `!(lo <= hi)` is identical to `lo > hi`.

#### 4.2 Overflow-Safe Signed Integer Helpers (`SignedInt`)

`checked_abs` and `unsigned_abs` never depend on `--no-overflow-checks`:

```tin
pub type SignedInt trait {
    type Unsigned;
    fun checked_abs(x: Self) -> ?Self;
    fun unsigned_abs(x: Self) -> Self.Unsigned;
}
```

- **`checked_abs`:** for negative `x`, delegates to `num.checked_sub[Self](0, x)` (returning `none` on `T::MIN`); for `x >= 0`, returns `x`.
- **`unsigned_abs`:** avoids wrapping-negate + cast (which would pass `T::MIN` as a negative value to `@cast(Unsigned, ...)` and panic with `E0606`!). Instead, for every signed width (shown for `i8` → `u8`):

```tin
impl SignedInt for i8 {
    type Unsigned = u8;

    @inline
    fun checked_abs(x: Self) -> ?Self {
        if x < 0 {
            return num.checked_sub[i8](0, x);
        }
        return x;
    }

    @inline
    fun unsigned_abs(x: Self) -> u8 {
        if x < 0 {
            return @cast(u8, -(x + 1)) + 1;
        }
        return @cast(u8, x);
    }
}
```

For `x = -128`: `x + 1 = -127` (in range), `-(-127) = 127` (in range), `@cast(u8, 127) + 1 = 128` (exact, no overflow in any mode).

#### 4.3 Float Core (`Float` for `f32`, `f64`)

- **Classification** (bit-exact via `f32_bits` / `f64_bits`): `is_nan`, `is_infinite`, `is_finite`, `is_normal`, `is_sign_positive`, `is_sign_negative`.
  - `is_sign_positive` / `is_sign_negative` inspect the sign bit directly (including `±0.0` and `±NaN`, matching Rust `f64::is_sign_positive` / `is_sign_negative`).
- **Sign manipulation:** `copysign(mag: T, sign: T) -> T` — combines magnitude bits of `mag` with sign bit of `sign`; bit-exact for `±0.0`, `±inf`, and NaN.
- **Square root:** `sqrt[T: Float](x: T) -> T` — delegates to `num.f32_sqrt` / `num.f64_sqrt` (preserves signed zero and `+inf`; negative values and NaN yield NaN; currently fails in `comptime` with `E0703`).

---

### Increment 2 — Rounding & Constants

- **Rounding:** `trunc`, `floor`, `ceil`, `round`, `fract` on `T: Float`.
  - **Signed zero, infinity, NaN:** `trunc`, `floor`, `ceil`, and `round` preserve `±0.0`, `±inf`, and NaN. `fract` preserves `±0.0` and NaN, and returns quiet NaN for `±inf`.
  - **Large magnitudes:** for `trunc`, `floor`, `ceil`, and `round`, values with `|x| >= 2^23` (`f32`) or `|x| >= 2^52` (`f64`) are already integral and return `x` unchanged (preventing double-rounding bugs immediately below `0.5` or near `2^52`). For `fract`, any finite integral input (including large magnitudes and negative integers such as `-3.0`) returns `copysign(0.0, x)` (preserving the input's sign bit, since raw `x - trunc(x)` yields `+0.0` under round-to-nearest-even).
  - **`round` ties:** ties away from zero (`0.5` → `1.0`, `-0.5` → `-1.0`, `0.49999999999999994` → `0.0`, matching Rust `f64::round`).
  - **`fract(x)`:** for non-integral finite `x`, `x - trunc(x)` (e.g., `fract(-3.25) == -0.25`); for integral finite `x`, `copysign(0.0, x)` (`fract(-3.0) == -0.0`, `fract(3.0) == +0.0`); `fract(±inf) == NaN`, `fract(NaN) == NaN`.
  - **Pure Tinfold first, measure before adding intrinsics:** Adding compiler rounding intrinsics touches at least 8 compiler/interpreter files (`tables/rows.tin`, `tables.tin`, `llvm/intrinsics.tin`, `llvm/simd.tin`, `interp/system.tin`, `interp/loop.tin`, `interp/floats.tin`, `comptime/eval.tin`). Start with pure-Tinfold bit manipulation, benchmark against Rust, and add intrinsics only where measurement shows a real gap.
- **Constants:**
  - Module-level `f64` constants (`pub const PI: f64`, `TAU`, `E`, `LN_2`, `LN_10`, `SQRT_2`, `FRAC_PI_2`, `FRAC_PI_4`).
  - Zero-arg `Float` constructors (`math.infinity[T]()`, `math.neg_infinity[T]()`, `math.nan[T]()`, `math.epsilon[T]()`, `math.min_positive[T]()`, `math.max_value[T]()`) with explicit IEEE-754 bit definitions:
    - `nan()`: canonical positive quiet NaN (`0x7FC0_0000` for `f32`, `0x7FF8_0000_0000_0000` for `f64`).
    - `min_positive()`: smallest positive **normal** value (`2^-126` for `f32`, `2^-1022` for `f64`, matching Rust `f32::MIN_POSITIVE` / `f64::MIN_POSITIVE`).

---

### Increment 3 — Advanced Math (Deferred)

- `lerp` (deferred until its numerical contract — endpoint exactness, monotonicity, intermediate overflow at `±MAX`, extrapolation, and infinities — is specified).
- `to_radians` / `to_degrees` (specify constant precision and intermediate overflow behavior).
- Transcendentals (`sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `exp`, `exp2`, `ln`, `log2`, `log10`, `pow`, `powi`, `cbrt`, `hypot`) and `fma(a, b, c)`:
  - Do **not** assume a single blanket ULP bound or that every operation has an identical portable LLVM intrinsic + interpreter path.
  - Separate operations into: (a) correctly rounded (`fma`), (b) IEEE-exact (`sqrt`), and (c) platform-`libm`-bounded transcendentals with per-operation accuracy and interpreter lowering specified and measured on `macos-arm64` and `linux-x64`.
- Integer-only extensions (`isqrt`, `ilog2`, `gcd`, `lcm`, `next_power_of_two`, `ipow`).

## 5. Prerequisite Compiler Bugs & Language Interactions

Testing this design against the current compiler (`eb4f1f70`) surfaced two real compiler bugs that must be fixed (with reproducing mainline evals first per [Decisions §2 & §4](DECISIONS.md#4-language-and-library-contracts)) and clarified literal inference:

### 5.1 Prerequisite Bug: Associated Return Type Hides `E0529` with `E0406`
Calling `math.unsigned_abs(1.0)` or `math.unsigned_abs[f64](1.0)` currently fails with:
```text
error[E0406]: module `T` has no member `Unsigned`
```
pointing inside `unsigned_abs`'s return type (`-> T.Unsigned`), instead of reporting `E0529` (unsatisfied bound `SignedInt`) at the call site.
- **Suspected cause:** Associated-type resolution in `compiler/src/check/lower.tin` (`1041–1071`, `2217–2220`) — although `check_bounds` is called before lowering, signature return-type substitution resolves `T.Unsigned` on an earlier path before the bound failure is reported. Investigate the exact path during implementation.
- **Acceptance criterion:** Add a reproducing negative eval in `evals/mainline/traits/` and fix the checker so `unsigned_abs(1.0)` and `unsigned_abs[f64](1.0)` report `E0529` at the call site, matching [Language](LANGUAGE.md#generic-bounds-and-associated-types).

### 5.2 Prerequisite Bug: Comptime Float Arithmetic Discrepancies
Float bit-casts (`f32_bits`, `f32_from_bits`, `f64_bits`, `f64_from_bits`) **already work in `comptime`** (`check/retype.tin` lowers them to MIR `Copy`, which `comptime/eval.tin:255` executes directly), so `comptime math.abs(-1.5)` works with no comptime VM changes.

However, [`compiler/src/comptime/float_bits.tin`](../compiler/src/comptime/float_bits.tin) has existing bugs that break comptime parity for `min`, `max`, `clamp`, and `fract`:
- `0.0 < 0.5` evaluates to `false` for both `f32` and `f64` (and `0.0 < num.f64_from_bits(1)` is `false`) — zero is given a biased exponent (`lines 33–42, 429–448`).
- `0.0 - 0.0` evaluates to `-0.0` instead of `+0.0` (`lines 195–199, 410–412`).
- `1.75 % 1.0` silently evaluates to `0.0` (`lines 398–426` returns `0` for unhandled binary ops).
- **Action:** Add reproducing mainline evals and fix these three bugs in `compiler/src/comptime/float_bits.tin` before promising comptime parity for float `min`/`max`/`clamp`/`fract`.

### 5.3 Literal Inference vs Bound Failure
Verified compiler behavior (`check/lower.tin:2725–2744`, `check/literals.tin:100–103`):
- `_x := math.abs(-5)` and `_x := math.abs(5)` fail with **`E0524`** (unconstrained integer literal cannot infer `T` before checking bounds).
- `_x: i32 = math.abs(-5)`, `_x := math.abs[i32](-5)`, and `_x := math.abs(1.0)` all succeed.
- `_x := math.abs[u8](1)` and `u: u8 = 1; _x := math.abs(u)` fail with **`E0529`** (unsatisfied bound `Signed`).

Both `E0524` (inference failure) and `E0529` (bound failure) must have dedicated exact-diagnostic fixtures.

## 6. Verification & Benchmark Plan

Per [Decisions §2 & §13](DECISIONS.md#13-what-every-solution-optimizes-for), evals live under **`evals/mainline/stdlib/`** (matching existing `std_num_wrapping_bits.tin`) and reuse the float bit-pattern conventions from `evals/mainline/types/float_bits.tin`.

1. **Positive evals** (`evals/mainline/stdlib/std_math_*.tin`):
   - `abs` on all 5 signed int types + `f32`/`f64` (including `0`, `-0.0`, `+0.0`, `±inf`, quiet NaN, `-NaN`, subnormals, `MAX`, `MIN + 1`, tested via bit patterns for signed zeros).
   - Overflow behavior for `abs[i8](-128)` and `abs[i32](-2147483648)` under default (`E0604`), `--no-overflow-checks` (wraps), and `comptime` (`E0711`).
   - `checked_abs` and `unsigned_abs` on `MIN` for all 5 signed int types (both default and `--no-overflow-checks`).
   - `min`, `max`, `clamp` across ints and floats, including all opposite-zero and NaN combinations, in-range signed-zero preservation (`clamp(-0.0, +0.0, 1.0)` → `-0.0`), and panics on `lo > hi` or NaN bounds.
   - `Float` classification (`is_nan`, `is_infinite`, `is_finite`, `is_normal`, `is_sign_positive`, `is_sign_negative`), `copysign`, and generic `sqrt`.
   - `E0532` resilience test: a local trait defining `abs` on `f64` causes `E0532` on `f64.abs(1.0)` while `math.abs(1.0)` and `math.Signed.abs[f64](1.0)` still compile and run.
   - `comptime` parity evals (once §5.2 is fixed) and interpreter parity (`tinfold run --interpret`).
2. **Negative & exact-diagnostic evals** (`evals/mainline/stdlib/diag_std_math_*.tin`):
   - Inferred typed locals and explicit type args: `math.abs[u8](1)` (and `u16`/`u32`/`u64`/`usize`, plus `u: u32 = 1; math.abs(u)`) → `E0529`.
   - `math.abs(-5)` (unconstrained literal) → `E0524`.
   - `math.sqrt[i32](4)` (and typed `i32` local) → `E0529`.
   - `math.min[bool](true, false)` → `E0529`.
   - `math.checked_abs(1.0)` and `math.unsigned_abs(1.0)` / `math.unsigned_abs[f64](1.0)` → `E0529` (after fixing §5.1).
3. **Five-goal Rust comparison ([Decisions §13](DECISIONS.md#13-what-every-solution-optimizes-for)):**
   - Answer parity against Rust `std` across the full edge-case matrix (documenting Tinfold's stronger opposite-zero contract for `min`/`max`).
   - Release execution time and memory comparisons against Rust on `macos-arm64` and `linux-x64`.
   - `--cpu-profile`, `--mem-profile`, and a `--mem-hooks` zero-allocation eval ([Coding Guidelines](CODING-GUIDELINES.md)) confirming zero heap/arena allocations.
   - Binary size delta and source line counts reported in the PR.
   - Record both Tinfold and Rust numbers in this document and the PR, optimize until parity with Rust (or state the remaining gap and what would close it), using generated assembly inspection to explain measured performance rather than enforcing a blanket single-instruction rule.

### Benchmark Results (Increment 1 vs Rust, `macos-arm64`)

20,000,000-iteration release loop exercising `abs` (`i64`, `f64`), `clamp` (`i64`), `min`/`max`/`sqrt`/`copysign` (`f64`) with identical parenthesization and outputs (`99999999999000 88833325833`):

| Metric | Tinfold (`--release`) | Rust (`rustc -O`) |
| --- | ---: | ---: |
| Wall / user time (steady-state) | `0.01s` (`13 ms` under `--cpu-profile`) | `0.01s` |
| Max RSS (`/usr/bin/time -l`) | `1.50 MiB` (`1,572,864` B) | `1.58 MiB` (`1,654,784` B) |
| Binary size | `136 KiB` (`139,640` B) | `460 KiB` (`471,016` B) |
| Math-loop allocations (`--mem-hooks`) | `0` | `0` |

Arm64 disassembly confirms every Increment 1 operation inlines to direct hardware instructions (`cneg` for signed int `abs`, `fabs`, `fminnm`, `fmaxnm`, `fsqrt`, `bit.16b` for `copysign`). No remaining gap against Rust on `macos-arm64`.

## 7. Open Questions

1. **`signum`:** Omit from `Signed` (since int `signum(0) == 0` conflicts with Rust float `0.0_f64.signum() == 1.0`), or define `signum` separately on `SignedInt` and `Float`?
2. **TinStudy allowlist:** Should `std:math` be added to TinStudy's allowed stdlib modules alongside `std:num` once Increment 1 lands?
