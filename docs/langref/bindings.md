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
## Consuming Struct Destructuring (`let`)

`let Pair { first, second } = pair;` consumes an intact struct local inside its defining module, moving its fields out individually (required when implementing `Drop.drop` for a linear owner; see [Ownership and Drop](memory-and-scopes.md#ownership-and-drop)).

```tin run name=let_destructure
import io "std:io"

type Pair struct {
    first: usize;
    second: usize;
}

fun main() {
    p := Pair {
        first = 4,
        second = 9,
    };
    let Pair{first, second} = p;
    io.printf("{}\n", [first + second])!;
}
```

```output
13
```
