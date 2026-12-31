<a id="operators"></a>
# Operators and Precedence

<a id="precedence-table"></a>
## Precedence Table

From highest to lowest infix precedence:

| Level | Operators | Notes |
| --- | --- | --- |
| 1 (highest) | `*` `/` `%` | Checked arithmetic; traps on overflow or division by zero |
| 2 | `+` `-` | Checked arithmetic; traps on overflow |
| 3 | `<<` `>>` | Shift count masked modulo width; arithmetic right shift on signed integers |
| 4 | `&` | Bitwise AND |
| 5 | `^` | Bitwise XOR |
| 6 | `|` | Bitwise OR |
| 7 | `==` `!=` `<` `<=` `>` `>=` `is` | Comparisons and pattern predicate (`is` binds tighter than `&&`/`||`) |
| 8 | `&&` | Short-circuiting logical AND |
| 9 | `||` | Short-circuiting logical OR |
| 10 (lowest) | `or` | Right-associative fallback for `?T` and `T ! E` |

Unary prefix operators are `-` (checked signed negation), `~` (bitwise NOT), `!` (logical NOT), `&` / `&!` (borrow), and `*` (dereference a copyable referent). Postfix operators are calls `f(...)`, field access `.f`, indexing `[i]`, slicing `[lo..hi]`, unwrap `!`, and propagation `?`.

<a id="structural-equality"></a>
## Structural Equality

`==` and `!=` compare copyable structs, tuples, and payload enums field by field (checking enum tags first). A struct with `priv` fields can only be compared inside its defining module (`E0504`).

<a id="is-predicate"></a>
## Pattern Predicate (`is`)

`x is Pat` evaluates to `bool` against one or more `|`-separated patterns (variants, literals, integer/byte/char ranges, or `any` types). Non-binding `is` tests work in any boolean expression and inspect a move-only local's tag without moving it. Payload-binding `is` patterns (`if e is Ev.Tick(n) && n > 0`) are permitted in `if` and `for` conditions.

```tin run name=is_predicate_demo
import io "std:io"

fun is_hex_digit(b: u8) -> bool {
    return b is b'0'..=b'9' | b'a'..=b'f' | b'A'..=b'F';
}

fun main() {
    io.printf("{} {}\n", [is_hex_digit(b'a'), is_hex_digit(b'z')])!;
}
```

```output
true false
```
