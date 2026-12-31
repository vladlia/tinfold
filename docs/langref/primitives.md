<a id="primitives"></a>
# Primitive Types and Values

Tinfold provides fixed-width integers, IEEE-754 floating-point numbers, booleans, Unicode scalar values, and `void`.

<a id="integers"></a>
## Integers

| Signed | Unsigned | Size |
| --- | --- | --- |
| `i8` | `u8` | 1 byte |
| `i16` | `u16` | 2 bytes |
| `i32` | `u32` | 4 bytes |
| `i64` | `u64` | 8 bytes |
| `isize` | `usize` | Pointer width (8 bytes on 64-bit targets) |

Integer literals take their type from surrounding context. Binding an untyped integer literal with `:=` without a type annotation is an error (`E0513`):

```tin compile_error=E0513 name=untyped_integer_literal
fun main() {
    n := 5;
    _x := n;
}
```

Arithmetic (`+`, `-`, `*`, `/`, `%`, unary `-`) is **checked** and traps with a runtime panic on overflow or division by zero. Explicit wrapping helpers (`num.wrapping_add`, `num.checked_add`, etc.) live in [`lib/std/num.tin`](../../lib/std/num.tin).

```tin panic=E0604 name=integer_overflow_panic
fun main() {
    x: u8 = 250;
    y: u8 = 10;
    _z := x + y;
}
```

<a id="floats"></a>
## Floating-Point Numbers

`f32` and `f64` follow IEEE-754 binary floating-point semantics. Decimal float literals (`3.14`, `1.5e-3`) default to `f64`. [`std.num.f32_sqrt`](../../lib/std/num.tin#sym:f32_sqrt) and [`std.num.f64_sqrt`](../../lib/std/num.tin#sym:f64_sqrt) take the square root at the input width. Both preserve signed zero and positive infinity. Negative values and NaNs give NaN. Bit-level conversions live in [`std.num.f64_bits`](../../lib/std/num.tin#sym:f64_bits) and [`std.num.f32_bits`](../../lib/std/num.tin#sym:f32_bits).

<a id="casts"></a>
## Conversions with `@cast`

`@cast(T, expr)` converts between numeric types and from fieldless enums to integers. Narrowing integer casts and float-to-integer casts are checked at runtime and panic on out-of-range values or `NaN`. No cast produces a `char`; use [`std.char.from_u32`](../../lib/std/char.tin#sym:from_u32) or [`std.char.from_u8`](../../lib/std/char.tin#sym:from_u8).

```tin run name=casts_demo
import io "std:io"

fun main() {
    wide: usize = 300;
    narrow: u16 = @cast(u16, wide);
    f: f64 = 3.75;
    whole: i32 = @cast(i32, f);
    io.printf("{} {}\n", [narrow, whole])!;
}
```

```output
300 3
```

<a id="bool-char-void"></a>
## `bool`, `char`, and `void`

- `bool` holds `true` or `false`.
- `char` holds one Unicode scalar value (`0..=0x10FFFF`, excluding surrogates `0xD800..=0xDFFF`) in 4 bytes.
- `void` is the empty result type of functions that return no value.

<a id="type-aliases-and-const"></a>
## Type Aliases and Constants

`type Name = Target;` (or `pub type Name = Target;`) declares a transparent type alias. `const NAME: T = expr;` declares a compile-time constant evaluated once and stored in read-only data.

```tin run name=const_and_alias
import io "std:io"

type Count = usize;

const BASE: Count = 100;

fun main() {
    total: Count = BASE + 23;
    io.printf("{}\n", [total])!;
}
```

```output
123
```
