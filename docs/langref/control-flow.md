<a id="control-flow"></a>
# Control Flow and Pattern Matching

<a id="if-expressions"></a>
## `if` and Condition Lists

`if` works as both a statement and an expression (`x := if cond { a } else { b };`). Comma-separated condition clauses evaluate left to right, combining optional unwrapping, plain bindings, and boolean checks:

```tin run name=if_clauses
import io "std:io"

fun lookup(k: usize) -> ?usize {
    if k == 1 {
        return 21;
    }
    return none;
}

fun main() {
    if v := lookup(1), doubled := v * 2, doubled > 30 {
        io.printf("{}\n", [doubled])!;
    }
}
```

```output
42
```

<a id="match-expressions"></a>
## `match` Statements and Expressions

`match` switches over enums, errors, optionals, results, `bool`, `char`, integers, `&str`, and `any`. It supports:
- Scrutinee-inferred bare variant names (`Some(v)`, `None`, `Ok(v)`, `Err(e)`) alongside qualified `Type.Variant` names.
- `|` or-patterns, half-open (`0..10`) and inclusive (`b'0'..=b'9'`, `'a'..='z'`) range patterns, and `const` values.
- `if cond` guards (guarded arms do not count toward exhaustiveness).
- `_` wildcard (cannot discard a linear payload).

```tin run name=match_expr
import io "std:io"

fun classify(n: usize) -> &str {
    return match n {
        0 -> "zero",
        1..=9 -> "small",
        _ -> "large",
    };
}

fun main() {
    io.printf("{} {} {}\n", [classify(0), classify(5), classify(99)])!;
}
```

```output
zero small large
```

<a id="loops"></a>
## Loops (`for`), Labels, `break`, and `continue`

Tinfold has one loop keyword, `for`, in four forms:
1. Half-open range: `for i in a..b { ... }`
2. Inclusive overflow-free range: `for i in a..=b { ... }`
3. Condition loop: `for cond { ... }` (including `for x is Pat { ... }`)
4. Iterable / iterator / array / mutable-slice loop: `for item in expr { ... }` (via `Iterable` / `Iter` without importing `std:col`; see [Generics and Traits](generics-and-traits.md#container-iteration))

Both range forms evaluate their bounds once. You can change the counter inside the loop. Falling through the body or using `continue` advances the **current** value by one. An inclusive range stops before incrementing if that value is at or above the upper bound. A `break` exits without advancing.

For example, skip the byte after each backslash by advancing once in the body and once on `continue`:

```tin run name=range_counter
import io "std:io"

fun main() {
    xs := b"a\\bc";
    for i in 0..xs.len {
        if xs[i] == b'\\' {
            i += 1;
            continue;
        }
        io.printf("{}\n", [i])!;
    }
}
```

```output
0
3
```

If the backslash is last, `i += 1;` sets `i` to `xs.len`. Reading `xs[i]` there would panic. Check `i < xs.len` again before reading at the changed index, or let the loop test the next index as above.

Attach a label `'outer:` to break or continue an enclosing loop (`break 'outer;`, `continue 'outer;`).

```tin run name=labeled_loops
import io "std:io"

fun main() {
    found: usize = 0;
    'outer: for i in 0..5 {
        for j in 0..5 {
            if i * 10 + j == 23 {
                found = i * 10 + j;
                break 'outer;
            }
        }
    }
    io.printf("{}\n", [found])!;
}
```

```output
23
```

<a id="defer-statements"></a>
## `defer`

`defer call(...);` and `defer { ... }` register cleanup at the current lexical scope. Pending defers and automatic `Drop` destructors run in reverse registration (LIFO) order on normal exit, `return`, `?`, `break`, `continue`, or panic unwind. Control flow cannot escape a `defer` body (`E0443`).

```tin run name=defer_order
import io "std:io"

fun main() {
    defer {
        io.println("first")!;
    }
    defer {
        io.println("second")!;
    }
    io.println("body")!;
}
```

```output
body
second
first
```
