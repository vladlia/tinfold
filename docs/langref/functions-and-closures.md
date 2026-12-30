<a id="functions-and-closures"></a>
# Functions and Closures

Tinfold uses a free-function call style everywhere (`mod.fn(&x)`, `Type.op(&x)`). Function-valued parameters go last so trailing closures attach naturally.

<a id="function-declarations"></a>
## Function Declarations and Values

A non-generic top-level function name is a non-capturing function value of type `fun(T1, T2) -> R` (omitting `-> R` means `void`). Generic declarations cannot be used directly as function values.

```tin run name=function_values
import io "std/io"

fun add(a: usize, b: usize) -> usize {
    return a + b;
}

fun apply(a: usize, b: usize, f: fun(usize, usize) -> usize) -> usize {
    return f(a, b);
}

fun main() {
    io.printf("{}\n", [apply(19, 23, add)])!;
}
```

```output
42
```

<a id="closures"></a>
## Closures

> **Status:** Partly implemented. Literals, captures, trailing closures, `fun`/`&fun`/`fun<heap>`, `closure.heap`, and core `std` callbacks are implemented; full closure effect summaries and remaining `std` integrations are tracked in [Project decisions](../DECISIONS.md#10-closures).

There are three callable types:

| Type | Holds | Copy | Environment |
| --- | --- | --- | --- |
| `fun(T) -> R` | Plain function or non-capturing literal | Yes | None |
| `&fun(T) -> R` | Non-escaping closure borrow (or plain function) | Yes | Creating frame slot |
| `fun<heap>(T) -> R` | Escaping heap-owned closure | No (move-only) | Heap allocation |

Creating a closure literal never allocates; storing one on the heap uses `closure.heap(f)` or an expected `fun<heap>` type (which returns `fun<heap>(...) ! AllocErr`). Captures are read-only by-value copies (`E0476`); move-only values cannot be captured (`E0473`).

<a id="trailing-closures"></a>
## Trailing Closures

When a call's last parameter is a callable, a block-bodied closure literal may follow the closing `)`. `f(args) |x| { ... }` is identical to `f(args, |x| { ... })`.

```tin run name=trailing_closure
import col "std/col"
import io "std/io"

fun main() {
    arr: [
        usize;
        4
    ] = [1, 2, 3, 4,];
    zero: usize = 0;
    total := col.fold(arr[..], zero) |acc, x| {
        return acc + x;
    };
    io.printf("{}\n", [total])!;
}
```

```output
10
```
