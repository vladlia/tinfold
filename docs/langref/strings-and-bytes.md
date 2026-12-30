<a id="strings-and-bytes"></a>
# Strings and Bytes

Tinfold keeps valid UTF-8 text (`&str`, `&!str`, `String<s>`) strictly separate from arbitrary byte slices (`&Slice[u8]`, `&!Slice[u8]`). The two never convert implicitly.

<a id="str-views"></a>
## UTF-8 Views: `&str` and `&!str`

`&str` borrows valid UTF-8 text and has the same runtime layout as `&Slice[u8]`. Its `.len` field counts **bytes**. `str` is unsized and always appears behind `&` or `&!`.

- String literals (`"hello"`) and raw string literals (`r#"say "hi""#`) have type `&<static>str`.
- Byte string literals (`b"GET \xff"`) have type `&<static>Slice[u8]`.
- Convert explicitly with [`std/str.from_utf8`](../../lib/std/str.tin#sym:from_utf8) and [`std/str.as_bytes`](../../lib/std/str.tin#sym:as_bytes).

```tin run name=strings_basic
import io "std/io"
import str "std/str"

fun main() {
    greeting := "hello, Tinfold";
    raw := r#"quoted "text""#;
    bytes := str.as_bytes(greeting);
    io.printf("{} ({} bytes) | {}\n", [greeting, bytes.len, raw])!;
}
```

```output
hello, Tinfold (14 bytes) | quoted "text"
```

<a id="str-slicing"></a>
## Slicing and Indexing

- `s[lo..hi]` returns a `&str` and panics if `lo`/`hi` are out of bounds or fall inside a multi-byte UTF-8 sequence (`E0613`).
- Use [`std/str.slice`](../../lib/std/str.tin#sym:slice) for a non-panicking `?(&str)` check.
- Indexing a single byte of a `&str` with `s[i]` is rejected at compile time (`E0593`); convert with `str.as_bytes(s)` or iterate characters with [`std/str.chars`](../../lib/std/str.tin#sym:chars).

```tin run name=str_slice_demo
import io "std/io"
import str "std/str"

fun main() {
    s := "alpha-beta";
    io.printf("{}\n", [s[0..5]])!;
    if sub := str.slice(s, 6, 10) {
        io.printf("{}\n", [sub])!;
    }
}
```

```output
alpha
beta
```

<a id="mutable-text-and-string"></a>
## Mutable Text (`&!str`) and Owned `String<s>`

- `&!str` is a move-only mutable UTF-8 view (`str.from_utf8_mut(&!buf)`). Passing it to a function lends it, and `text[..]` reads it as `&str`.
- A live `&str` rejects any write to its underlying bytes ([Text borrows](borrows-and-proofs.md#text-borrows)).
- `str.String<s>` is an owned growable UTF-8 string backed by allocator `s`. See [Strings and characters](../STRINGS.md) and [`lib/std/str.tin`](../../lib/std/str.tin).
