<a id="comptime-and-reflection"></a>
# Comptime, Const Generics, and Reflection

Tinfold uses a single `comptime` keyword — ordinary functions run at compile time over checked MIR with no `const fn` color. See [Comptime, const generics, and reflection](../COMPTIME.md).

<a id="comptime-if-and-const"></a>
## `comptime if`, `@has_feature`, and Const Generics

- `comptime if cond { ... } else { ... }` evaluates `cond` at compile time and skips semantic checking of the inactive branch. At module scope, `comptime if @has_feature("...")` selects function declarations.
- Const generic parameters (`[const N: usize]`) parameterize types and functions over compile-time integer values, such as fixed-size arrays `[T; N]`.

```tin run name=comptime_if_demo
import io "std/io"

const ENABLED: bool = true;

fun main() {
    comptime if ENABLED {
        io.println("enabled")!;
    } else {
        io.println("disabled")!;
    }
}
```

```output
enabled
```

<a id="reflection-and-meta"></a>
## Reflection and `std/meta`

[`lib/std/meta.tin`](../../lib/std/meta.tin) provides compile-time type queries (`meta.size_of[T]()`, `meta.align_of[T]()`, `meta.type_id[T]()`), explicit static publication (`meta.publish_slice`, `meta.publish_value`), and span-accurate comptime diagnostics (`meta.error_at`, `meta.error`). Structural reflection uses `comptime for` with `@fields`, `@variants`, `@field`, `@field_mut`, and `@variant` (enforcing `priv` field visibility `E0469`).

<a id="lexeme-literals"></a>
## Lexeme Literals (`@[...]`)

`@[...]` produces `&<static>Slice[meta.Lexeme]` at compile time or runtime, exposing DSL-neutral lexemes (`Word`, `Integer`, `Float`, `String`, `Punct`, `Open`, `Close`) with exact source spans and `joint` adjacency. A lexeme literal may follow a call as a trailing argument (`parse(base) @[1 + 2]`). See [Lexeme literals](../LEXEME-LITERALS.md).
