<a id="bindings"></a>
# Variables, Bindings, and Assignment

<a id="local-bindings"></a>
## Local Bindings and Blocks

Declare locals with `x := expr;` (type inferred) or `x: T = expr;` (explicit type). Bare `{ ... }` blocks introduce a nested lexical scope whose owned values and `defer` actions clean up on exit.

<a id="assignment-and-eval-order"></a>
## Assignment, Parallel Assignment, and Evaluation Order

- **Simple and nested assignment:** `x = expr;`, `a.b.c = expr;`, `s[i] = expr;`, `*r = expr;`, and compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`) on any writable place.
- **Parallel assignment:** `a, b = b, a;` evaluates destination addresses left to right, then saves all right-hand values left to right before storing them in target order.
- **Left-to-right operand evaluation:** Operands of binary operators, call arguments, array/tuple elements, range bounds, indexing `s[i]`, slicing `s[lo..hi]`, and `s[i] = x` all evaluate strictly left to right.

```tin run name=parallel_assign
import io "std:io"

fun main() {
    a: usize = 1;
    b: usize = 2;
    a, b = b, a + b;
    io.printf("{} {}\n", [a, b])!;
}
```

```output
2 3
```

<a id="let-destructuring"></a>
## Destructuring Bindings (`let`)

`let` destructures flat tuples (`let (a, b) = expr;`, 1-tuples `let (x,) = expr;`) and structs (`let Pair { first, second } = expr;`) from any RHS expression, both as statements and as `if` / `for` condition-list clauses (`if let (k, v) = opt, k != "" { ... }`):

- **Wildcard holes (`_`):** Any position or field may be `_` to ignore a `Copy` element. `_` cannot discard a linear/move-only field (including `VecBuffer[u8]`).
- **Exhaustiveness & scope:** Tuple arity must match exactly; struct unpacking is restricted to its defining module and must cover every field once with no duplicates. A borrowed tuple (`&(A, B)`) cannot be unpacked as an owned tuple.
- **No expected type on RHS:** Untyped integer literals in tuple literals (`let (a, b) = (1, 2);`) fail with `E0513`; use typed expressions or suffixed literals (`1u`, `2u`).
- **Move vs copy & `Drop`:** Unpacking a move-only local moves it (skipping the outer struct's `Drop` while registering individual `Drop` on newly bound owners — required when implementing `Drop.drop`; see [Ownership and Drop](memory-and-scopes.md#ownership-and-drop)). Unpacking a `Copy` local copies it and leaves the original usable.

```tin run name=let_destructure
import io "std:io"
import str "std:str"

type Pair struct {
    first: usize;
    second: usize;
}

fun make_pair() -> Pair {
    return Pair {
        first = 4,
        second = 9,
    };
}

fun divmod(a: usize, b: usize) -> (usize, usize) {
    return (a / b, a % b);
}

fun main() {
    let Pair{first, second} = make_pair();
    let (q, r) = divmod(17, 5);
    let (_, only_rem) = divmod(10, 3);
    if let (k, v) = str.split_once("port=8080", "="), k == "port" {
        io.printf("{} {} {} {} {}\n", [first + second, q, r, only_rem, v])!;
    }
}
```

```output
13 3 2 1 8080
```
