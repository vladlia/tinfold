<a id="compound-types"></a>
# Compound Types

<a id="tuples"></a>
## Tuples

Tuples `(T1, T2, ...)` group heterogeneous values, indexed by `.0`, `.1`, and so on, and destructured with `let (a, b) = expr;` (with `_` holes for non-linear elements). They support mutation, borrows, structural `==`/`!=`, generic inference, and automatic element `Drop`.

```tin run name=tuples_demo
import io "std:io"

fun swap(a: usize, b: usize) -> (usize, usize) {
    return (b, a);
}

fun main() {
    let (first, second) = swap(10, 20);
    let (kept, _) = (first + second, 0u);
    io.printf("{} {} {}\n", [first, second, kept])!;
}
```

```output
20 10 30
```

<a id="arrays-and-slices"></a>
## Fixed-Size Arrays, Array Literals, and Slices

- **Fixed-size array `[T; N]`:** `N` is a compile-time `usize` expression. Construct with `[e0, e1, ...]` (when typed as `[T; N]`) or repeat `[v; N]` (requires `T: Copy` for `N > 1`). Supports `.len`, bounds-checked `a[i]`, and slicing `a[lo..hi]` / `a[..]`.
- **Array literal `[a, b, c]`:** Evaluates elements left to right into contiguous frame storage and produces a read-only `&Slice[T]`. Elements must be `Copy`; returning a non-empty array literal from its frame is rejected (`E0418`).
- **Slices `&Slice[T]` and `&!Slice[T]`:** Fat pointers `(ptr, len)`. Shared subslices use `s[lo..hi]`, `s[lo..]`, `s[..hi]`, `s[..]`. Mutable subslices require explicit `&!`: `&!s[lo..hi]`, `&!s[..]`.

```tin run name=arrays_and_slices
import io "std:io"

fun sum(xs: &Slice[usize]) -> usize {
    total: usize = 0;
    for i in 0..xs.len {
        total += xs[i];
    }
    return total;
}

fun main() {
    arr: [
        usize;
        4
    ] = [1, 2, 3, 4,];
    mid := arr[1..3];
    io.printf("{} {}\n", [sum(arr[..]), sum(mid)])!;
}
```

```output
10 5
```

<a id="structs"></a>
## Structs

Structs group named fields. Fields are public by default; mark a field `priv` to restrict access to its defining module (`E0469`). Struct fields are packed by descending alignment by default; add `@c_layout` before `type` to preserve declaration order for C ABI interop.

```tin run name=structs_demo
import io "std:io"

type Point struct {
    x: i32;
    y: i32;
}

fun main() {
    x: i32 = 3;
    p := Point {
        x,
        y = 4,
    };
    io.printf("({}, {})\n", [p.x, p.y])!;
}
```

```output
(3, 4)
```

<a id="enums"></a>
## Unified Enums

An enum declares unit variants, single-payload variants, and inline struct variants. The default tag type is `u8`; an explicit unsigned integer type (`enum[u16]`) or matching fieldless enum (`enum[Kind]`) may follow `enum`. Read the tag with `@enum_tag(e)`.

```tin run name=enums_demo
import io "std:io"

type Shape enum {
    Dot;
    Circle: usize;
    Rect {
        w: usize;
        h: usize;
    }
}

fun area(s: Shape) -> usize {
    match s {
        Dot -> {
            return 0;
        }
        Circle(r) -> {
            return r * r * 3;
        }
        Shape.Rect { w, h } -> {
            return w * h;
        }
    }
}

fun main() {
    r := Shape.Rect {
        w = 4,
        h = 5,
    };
    io.printf("{} {}\n", [area(Shape.Dot), area(r)])!;
}
```

```output
0 20
```

<a id="any-type"></a>
## `any`

A copyable expression wraps implicitly where `any` is expected (used by `std:fmt` argument slices). A `match` on `any` uses typed arms (`usize(n) -> ...`) and requires a wildcard arm.

```tin run name=any_demo
import io "std:io"

fun describe(v: any) {
    match v {
        usize(n) -> {
            io.printf("usize:{}\n", [n])!;
        }
        bool(b) -> {
            io.printf("bool:{}\n", [b])!;
        }
        _ -> {
            io.println("other")!;
        }
    }
}

fun main() {
    n: usize = 7;
    describe(n);
    describe(true);
}
```

```output
usize:7
bool:true
```
