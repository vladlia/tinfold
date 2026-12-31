<a id="optionals-and-errors"></a>
# Optionals and Errors

Expected absence uses `?T`; expected failure uses `T ! E`. Unrecoverable contract violations use panics.

<a id="optionals"></a>
## Optionals (`?T`)

`?T` holds either a `T` or `none`. Test without binding using `x is Some` or `x is None`. Unwrap with `if v := opt`, `match`, `opt!`, `opt?` (in a `?R` function), or `opt or fallback`.

```tin run name=optionals_demo
import io "std:io"

fun half_even(n: usize) -> ?usize {
    if n % 2 != 0 {
        return none;
    }
    return n / 2;
}

fun main() {
    a := half_even(10) or 0;
    b := half_even(7) or 99;
    io.printf("{} {}\n", [a, b])!;
}
```

```output
5 99
```

<a id="error-types-and-results"></a>
## Error Types and Results (`T ! E`)

An `error` type defines a 2-byte `u16` error code with data-free variants (`E0538` rejects non-`error` types in `T ! E`). Rich failure context travels via a payload enum or an explicit `&!Pending` output slot.

Handle `T ! E` with:
- `expr?` — propagate `E` to an enclosing `R ! E` function.
- `expr!` — unwrap value or panic on error.
- `expr or fallback` / `expr or (err) { ... }` — recover with a value or diverging block.
- `match expr { Ok(v) -> ..., Err(e) -> ... }` — inspect both branches.

```tin run name=results_demo
import io "std:io"

type MathErr error {
    Zero;
}

fun div(a: usize, b: usize) -> usize ! MathErr {
    if b == 0 {
        return MathErr.Zero;
    }
    return a / b;
}

fun main() {
    ok := div(20, 4) or 0;
    bad := div(20, 0) or (_err) 999;
    io.printf("{} {}\n", [ok, bad])!;
}
```

```output
5 999
```

<a id="custom-nullable"></a>
## Custom Nullable Wrappers (`Nullable` and `NullableRef`)

A wrapper type can reserve a sentinel value by implementing `Nullable[T]` (`from_none`, `into_opt`) and optionally `NullableRef[T]` (`as_opt`), enabling `none`, `if v := w`, `!`, `?`, and `or` with zero extra tag bytes. See [`lib/std/nullable.tin`](../../lib/std/nullable.tin).

<a id="panics"></a>
## Explicit Panics (`@panic`)

`@panic("message")` traps with exit code `3` (unrecovered runtime panic; see [Runtime and Concurrency](runtime-and-concurrency.md#panics-and-recovery)).

```tin panic=E0609 message="invalid state" name=explicit_panic
fun main() {
    @panic("invalid state");
}
```
