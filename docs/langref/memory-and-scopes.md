<a id="memory-and-scopes"></a>
# Memory, Ownership, and Allocation Scopes

Tinfold separates **allocation authority** (where memory comes from), **ownership** (who frees it), and **borrow validity** (whether a view is still live). See [Memory and ownership](../MEMORY.md) for the full formal model.

<a id="ownership-and-drop"></a>
## `Copy`, Move-Only Types, and `Drop`

- **Automatic `Copy`:** A struct or enum is `Copy` if and only if all of its fields/payloads are `Copy` and it has no `Drop` implementation. Programs cannot implement `Copy` manually.
- **Move-only & linear owners:** `&!T`, `VecBuffer[T]`, `Map`, `Set`, `Queue`, `File`, `Worker[R]` (must be consumed via `thread.join_in`), `Mutex`, `Atomic`, and `fun<heap>` are move-only. Passing `&!T` to a function lends it.
- **`Drop`:** Types implementing `Drop` run `Drop.drop(self)` automatically in reverse declaration order on scope exit and unwind. Inside `impl Drop for T`, `drop` must consume `self` (e.g., via `let T { ... } = self;`, `E0457`). Early destruction uses `Drop.drop(x)`.

```tin run name=drop_lifo
import _drop "std:drop"
import io "std:io"

type ScopeLog struct {
    id: usize;
}

impl Drop for ScopeLog {
    fun drop(self: Self) {
        let ScopeLog{id} = self;
        io.printf("drop {}\n", [id])!;
    }
}

fun main() {
    _a := ScopeLog {
        id = 1,
    };
    _b := ScopeLog {
        id = 2,
    };
    io.println("work")!;
}
```

```output
work
drop 2
drop 1
```

<a id="allocation-scopes"></a>
## Allocation Scopes (`with arena`, `with heap`, `<scope>`)

Calls inherit the current allocation scope or override it with a `<scope>` suffix:
- `with arena scratch { ... }` (or `with arena scratch(chunk_size)` / `with arena scratch(chunk_size, limit)`) opens a lexical arena whose memory is released in bulk when the block ends.
- `with heap { ... }` selects the heap allocator.
- `<out>` refers to the caller's selected allocation scope.

```tin run name=arena_scope_demo
import io "std:io"
import slice "std:slice"
import vec "std:vec"

fun build_squares(n: usize) -> &<out>Slice[usize] ! AllocErr {
    with arena scratch {
        tmp := vec.new[usize]()<scratch>;
        for i in 0..n {
            vec.push[usize](&!tmp, i * i)?;
        }
        return slice.from[usize](&tmp)<out>?;
    }
}

fun main() {
    with arena work {
        xs := build_squares(4)<work>!;
        io.printf("{} {} {} {}\n", [xs[0], xs[1], xs[2], xs[3]])!;
    }
}
```

```output
0 1 4 9
```

<a id="struct-storage-parameters"></a>
## Struct Storage Parameters

Owning structs work with `<out>` and use-site scope contracts without declaring `<...>` parameters (`Doc<out>`, `Doc<out, strings = heap>`, `Doc<_>`), and container scopes propagate deeply into unpinned owning elements by default (`VecBuffer[Doc]<scratch>`, or `VecBuffer[Doc<_>]<scratch>` for heterogeneous elements). A struct may optionally declare storage parameters (`type Batch[T]<s> struct`) to tie fields together, or pin a field to `<heap>`. Trailing `<...>` on a type supplies its backing arguments (`Batch[u8]<scratch>`); prefix `<...>` immediately after `&` names the loan (`&<owner>Batch[u8]<s>`).

```tin check name=struct_storage_params
import vec "std:vec"

type Batch[T]<s> struct {
    items: VecBuffer[T]<s>;
}

fun view<s, owner>(b: &<owner>Batch[u8]<s>) -> &<owner>Slice[u8] {
    return &b.items;
}

fun main() {
    with arena a {
        b := Batch[u8] {
            items = vec.new[u8]()<a>,
        };
        _s := view(&b);
    }
}
```
