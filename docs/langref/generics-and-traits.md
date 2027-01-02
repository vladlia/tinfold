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
import io "std:io"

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
## Container Iteration (`Iterable`, `Iter`, and `RefIterable`)

Core traits `Drop`, `Iter`, `Iterable`, `RefIterable`, `Nullable`, and `NullableRef` are preloaded. `Slice[T]` and `VecBuffer[T]` implement `Iterable` and `RefIterable` in `std:iter`; `ChunkedBuffer`, `Map`, `Set`, `Queue`, `RingBuf`, `DirEntries`, and `PathList` implement iteration directly in their defining modules without importing `std:col`. `for x in expr` borrows container places and desugars through `Iterable.iter(&expr)` and `Iter.next(&!it)` (also accepting arrays and non-text mutable slices). Borrowing a container (`for x in &c`) does not switch from `Iterable` to `RefIterable` — the container's `Iterable` impl still governs its item type (e.g., `T: Copy` for `Slice`/`VecBuffer` and `V: Copy` for `Map[K, V]`). Use `RefIterable.refs(&container)` (or `RefIterable.refs(slice)` / `RefIterable.refs(arr[..])`, or [`std.col.refs`](../../std/col.tin#sym:refs)) to borrow elements—including move-only or large items—without copying and without importing `std:col`. Text types (`&str`, `&!str`, `String`) are intentionally non-`Iterable` because UTF-8 has no single element unit; iterate with `str.chars`, `str.bytes`, `str.char_indices`, or `str.lines`.

```tin run name=ref_iterable_demo
import io "std:io"
import vec "std:vec"

fun main() {
    rows := vec.new[VecBuffer[u8]]();
    vec.push(&!rows, vec.from[u8](b"hi")!)!;
    vec.push(&!rows, vec.from[u8](b"tinfold")!)!;
    total: usize = 0;
    for row in RefIterable.refs(&rows) {
        total += row.len;
    }
    io.printlnf("{}", [total])!;
}
```

```output
9
```
