<a id="generics-and-traits"></a>
# Generics and Traits

All generic functions and trait calls in Tinfold are **statically monomorphized** at compile time with zero virtual-dispatch overhead.

<a id="trait-declarations"></a>
## Trait Declarations, Implementations, and Bounds

A trait declares associated types (`type Item;`, `type Item: Bound;`) and function signatures using `Self` and `Self.Assoc`. Implementations are nominal (`impl Trait for Type`), subject to:
- **Strict orphan rule (`E0310`):** `impl Trait for Target` must live in either `Trait`'s module or `Target`'s module.
- **Global uniqueness (`E0309`):** At most one `impl` per `(Trait, TargetHead)` across the program.

Call trait operations via type-qualified (`C.op(args)`) or trait-qualified (`Trait.op(args)`) syntax:

```tin run name=traits_demo
import io "std/io"

type Area trait {
    fun area(self: &Self) -> usize;
}

type Rect struct {
    w: usize;
    h: usize;
}

impl Area for Rect {
    fun area(self: &Self) -> usize {
        return self.w * self.h;
    }
}

fun print_area[T: Area](shape: &T) {
    io.printf("{}\n", [T.area(shape)])!;
}

fun main() {
    r := Rect {
        w = 6,
        h = 7,
    };
    print_area(&r);
}
```

```output
42
```

<a id="copy-bound"></a>
## The `Copy` Bound

`Copy` is a compiler-derived bound usable on generic structs, functions, impls, and associated types (`T: Copy`). Unsatisfied bounds fail at monomorphization with `E0529`.

<a id="container-iteration"></a>
## Container Iteration (`Iterable`, `Iter`, and `col.refs`)

Core traits `Drop`, `Iter`, `Iterable`, `Nullable`, and `NullableRef` are preloaded. `for x in expr` desugars through `Iterable.iter(&expr)` and `Iter.next(&!it)` (or iterates array elements directly). Use [`std/col.refs`](../../lib/std/col.tin#sym:refs) to borrow elements from a container (including move-only elements) without copying.
