# Tinfold language

This reference describes the Tinfold compiler. The C11 seed accepts the subset used to build that compiler. See the [compiler design](COMPILER.md#c11-seed) for the seed contract.

## Declarations

A file is a sequence of top-level declarations. Line comments start with `//` and run to the end of the line. Block comments `/* ... */` nest.

```
module app

import "std:io"
import scanner "support/scanner"

pub type Color enum[u8] {
    Red = 1;
    Green = 2;
}

type Pair[A, B] struct {
    first: A;
    second: B;
}

type Shape enum {
    Dot;
    Line: u8;
    Point { x: u8; y: u8; }
}

type ParseErr error {
    Empty;
    Overflow;
}

pub fun area(s: Shape) -> u8 { ... }
fun main() { ... }
```

| Form | Meaning |
| --- | --- |
| `module name` | Sets the program namespace. Only the entry file can declare it. The default is `user`. |
| `import "path"` | Loads the file at `path` and binds its last path segment. |
| `import alias "path"` | Loads the same file and chooses a different local binding. |
| `import _ "path"` | Loads and checks the module without binding a local name. Its canonical path stays available. Multiple imports may discard their names. Lint permits unused discarded imports. |
| `alias parent.Name = target` | Publishes a declaration or module in the immediate parent namespace. |
| `struct { field: T; ... }` | An [anonymous struct](#anonymous-structs) in a type position. |
| `type Name struct { field: T; ... }` | A struct. Type parameters and their bounds follow the name, as in `type Map[K: Copy, V] struct`. |
| `type Name enum { Unit; Value: T; Pair { x: T; y: T; } }` | An enum with unit, single-payload or inline struct variants. An optional tag representation follows `enum`, as in `enum[u16]`. |
| `type Name error { Variant; ... }` | An error type for results `T ! Name`. Its variants carry no data. |
| `type Name trait { ... }` / `impl Trait for Type { ... }` | Declare or implement a nominal trait. [Trait rules](LANGUAGE.md#traits) |
| `@test fun name(...)` | A runtime test taking no arguments or one mutable `&!test.T` context. Returns `void` or `void ! E`. [Test signatures and assertions](LIBRARIES.md#61-runtime-unit-tests-test--stdtest) |
| `@test(comptime) fun name()` | A parameterless test evaluated at compile time during `tinfold test`. |
| `@test import test "std:test"` | Loads a module only when testing. The alias is local to the file. |
| `fun name[T](params) -> R { ... }` | A function, generic when it has type parameters. `pub` exports it from its module. Call-site type arguments may be omitted when inferable from arguments or expected return type (mainline compiler). |

Structs and enums take type parameters. Use `pub type` to expose a type or trait through its original name. Each nominal declaration has an identity within its file. An alias preserves that identity.

### Pair constraints

A non-generic two-field struct may end with a single `where` clause comparing
its two `usize` fields or the lengths of its two shared slices. Both operands
must name different fields. Use `<=` or `==`. The clause adds no storage.

A named or inline [bit-field pair](BIT-FIELDS.md#pair-constraints) may
compare two fields of the same unsigned type, even if their bit widths
differ. The relation is part of an inline type's identity. A constrained
pair can be cast to its backing word. To construct one from raw data,
decode the fields first and prove the relation before construction.

```tin
type Span struct {
    start: usize;
    end: usize;
    where start <= end;
}

type Code struct {
    instructions: &Slice[u32];
    spans: &Slice[Span];
    where instructions.len == spans.len;
}

fun ordered(start: usize, end: usize) -> ?Span {
    if start <= end {
        return Span { start, end };
    }
    return none;
}
```

The compiler accepts ordered integer literals, repeated reads of one local,
a matching comparison of locals in the true arm immediately before construction,
or two shared prefixes with the same local end and omitted start. A matching
equality also proves either ordering. Write an explicit guard for dynamic
input. A failed proof is a compile error. No runtime test is inserted.
Generated field lists are unsupported. Replace a constrained pair as a unit.
Writing a field or borrowing it mutably would invalidate the relation.

For a local record value, `proven(s.start <= s.end)` and
`proven(code.instructions.len == code.spans.len)` query the declared
relation at compile time. The two paths must refer to the same local.
An unknown relation yields false even if the current values happen to
satisfy it. Shared slice field reads retain normal bounds checks unless
the compiler can prove them redundant. See [proof rules](PROOFS.md#record-constraints-at-construction)
and [examples](../evals/mainline/constraints/).

### Quantified slice constraints

End a non-generic struct with one or more `where for` clauses. Each clause
requires one comparison to hold for every element in its domain. An empty
domain satisfies it. The compiler's [panic messages](../compiler/src/driver/native.tin)
use both forms.

```tin
type PanicMessages struct {
    spans: &Slice[Span];
    text: &Slice[u8];
    where for span in spans {
        span.end <= text.len;
    }
    where for i in 1..spans.len {
        spans[i - 1].end <= spans[i].start;
    }
}
```

The first clause is equivalent to
`where for i in 0..spans.len { spans[i].end <= text.len; }`.
The source is a shared slice field. Read a public `usize` field of its
element and compare it with another such projection or the length of a
shared slice field using `<=` or `==`. In an indexed clause use `i` or,
when the range begins at one, `i - 1`. The only supported ranges are
`0..field.len` and `1..field.len`. Use a distinct binder. Pair clauses
and quantified clauses currently cannot be mixed in one declaration.

The declaration adds no storage or traversal. To construct the view,
validate the local shared slices explicitly. Use a direct local initializer
or return with local names as field values, immediately after the loops.

```tin
for i in 0..xs.len {
    if xs[i].end > buf.len {
        return none;
    }
    if i > 0 && xs[i - 1].end > xs[i].start {
        return none;
    }
}
return PanicMessages { spans = xs, text = buf };
```

The checker matches one guard per clause in declaration order. Use `>`
for `<=` and `!=` for `==`. A guard must return on failure. A zero-based
loop can cover a one-based clause with the exact prefix `i > 0 &&`.
Separate consecutive loops over the declared ranges also work. Renaming
the index and binding fields to differently named locals are allowed.
Other filters, writes, intervening statements, `break` and `continue`
cannot establish coverage. A missing proof is E0494. Replace the view as
a unit. The pair-only `proven` query and ordinary indexing rules are unchanged.

### Sorted slices

`where sorted(xs);` means
`where for i in 1..xs.len { xs[i - 1] <= xs[i]; }` for a shared slice
of `u8`, `u16`, `u32`, `u64` or `usize`. For a public `usize` field,
`where sorted(rows, .key);` means
`where for i in 1..rows.len { rows[i - 1].key <= rows[i].key; }`.
Both spellings use the same construction rules and generate the same code.
Empty and singleton slices satisfy the constraint. Equal neighbors are
allowed. Ordering by start alone allows overlapping intervals.

### Index results

A function can bound an index on entry, on return, or both.

```tin
fun find(xs: &Slice[u8], key: u8) -> ?usize where result < xs.len {
    for i in 0..xs.len {
        if xs[i] == key {
            return i;
        }
    }
    return none;
}
```

Use `<` for an element and `<=` for a boundary that may equal the length.
For `?usize` the bound holds only for a present value. A missing value
never supplies an index. The declaration adds no runtime checks.

### Index arguments and mutations

```tin
fun at(p: &Parser, i: usize) -> Token where i < p.tokens.len {
    return p.tokens[i];
}

fun choose(p: &Parser, i: usize) -> usize
    where i < p.tokens.len where result < p.tokens.len {
    return i;
}
```

An ordinary non-generic function can have one argument clause followed
by one result clause. Either can stand alone. The left side names a
`usize` parameter or the contextual name `result` for a `usize` or
`?usize` return. The right side names a parameter followed by zero or
more fields and `.len`. It can measure a slice, buffer, array or record
with a `usize` length. For a record describing a subrange, this bounds a
relative position only. The backing store needs a separate proof.

Call directly with a named owner. A matching guard such as
`if i < p.tokens.len { return at(p, i); }` proves the first call in
that branch. A matching half-open range, an unchanged input bound, or
a successful search over the same owner can also supply the index.
E0497 rejects an unproved call or erasing a precondition by taking a
function value. E0498 rejects an invalid declaration or unproved return.

Entry bounds describe the state on arrival. Result bounds describe the
state on successful exit. Rebinding the owner cannot establish a result
about the original argument. A function returning a bound cannot defer
work past its proof. To return the index of an appended element, save
`next := xs.len;` before the append and check `if next < xs.len { return next; }`
afterward. A subtraction alone cannot prove a bound because the program
may be compiled with overflow checks disabled.

```tin
fun replace(t: &!Table, text: &Slice[u8], i: usize) -> ?usize
    where result < t.row.xs.len {
    t.row = Row { xs = text };
    if i < t.row.xs.len {
        return i;
    }
    return none;
}
```

A read can reuse a strict bound after `if i := search(t)` or
`i := search(t)?`. The compiler tracks one recent successful binding.
A shared owner and unchanged index can keep the fact across statements.
A mutable result is used immediately. For incoming parameters and range
loops the checker also recognizes simple element stores and writes to a
different top-level field. Replacing the sequence, shrinking it, or
passing a mutable owner to an unknown operation can invalidate evidence.
When the checker loses a fact, ordinary indexing retains its runtime
check. An explicit clause still needs proof.

A direct call producing the end of `xs[..position(xs)]` can use either
bound on the same stable slice. See [operation proofs](PROOFS.md#parameter-and-field-bounds).

### Anonymous structs

Write `struct { field: T; ... }` wherever a type is expected. Each field has a name and a type and ends with a semicolon. Fields are public. Use a named struct to hide fields with `priv` or give the type its own identity.

Anonymous structs have the same type when the field names, order and resolved types match. A named struct remains distinct even when its fields match. Anonymous structs use the same layout, borrow checking and cleanup rules as named structs. The compiler can pack fields in memory in a different order from their declaration.

```tin
fun sum(pair: struct { a: i32; b: i32; }) -> i32 {
    return pair.a + pair.b;
}

fun main() {
    cases: [struct { a: i32; b: i32; want: i32; }; _] = [
        { 2, 3, 5 },
        { -2, -3, -5 },
        { a = 7, b = 0, want = 7 },
    ];
    for c in cases {
        if c.want != sum({ c.a, c.b }) {
            @panic("wrong sum");
        }
    }
}
```

### Inline bit fields

Use [`bits[Word] { ... }`](BIT-FIELDS.md) wherever an anonymous struct type is allowed. Inline bit fields pack into one unsigned word in declaration order, starting at the low bit. They follow the layout, range checks, casts and assignment rules of named bit fields.

```tin
type Packet struct {
    flags: bits[u8] { enabled: bool; priority: usize(3); };
}

fun main() {
    p := Packet {
        flags = { enabled = true, priority = 3 },
    };
    p.flags.priority += 1;
    // The low bit is set and bits 1 through 3 hold 4.
    if @cast(u8, p.flags) != 9 {
        @panic("unexpected flags");
    }
}
```

Two inline bit types match when their resolved backing types, ordered field names, resolved field types, effective widths and [pair constraints](#pair-constraints) match. Reversing the operands of `==` preserves the type. Reversing the operands of `<=` changes it. Transparent aliases preserve identity. A bare `u8` field and a `u8(8)` field have the same width. Named bit types and ordinary structs remain distinct.

### Struct storage parameters

Owning structs participate in use-site storage contracts without needing to declare `<...>` parameters. An undeclared struct tracks each owning field independently and accepts uniform (`Doc<out>`), flat field-override (`Doc<out, strings = heap>`, `Doc<strings = heap>`), concrete (`Doc<heap>`), and existential (`Doc<_>`) arguments at use sites. A field may also be pinned to heap storage in the declaration (`overflow: VecBuffer[u8]<heap>;`), which cannot be overridden at use sites.

A struct may optionally declare backing parameters after its type parameters to tie fields together or publish named groups for `priv` fields. Each use on a field specifies the allocator from which that field grows. Repeating a name requires the same allocator. Different names allow independent choices, including the same allocator for both fields. Declared backing parameter names cannot collide with field names on the same struct.

```tin
type Doc struct {
    nodes: VecBuffer[u8];
    strings: VecBuffer[u8];
}

type Batch[T]<s> struct {
    items: VecBuffer[T]<s>;
}

type Index<data, offsets> struct {
    bytes: VecBuffer[u8]<data>;
    starts: VecBuffer[usize]<offsets>;
}

fun first<a, b, owner>(idx: &<owner>Index<a, b>) -> &<owner>Slice[u8] {
    return &idx.bytes;
}
```

A container scope propagates deeply by default into unpinned owning elements (`VecBuffer[Doc]<out>` puts both the vector and every `Doc`'s fields in `out`), stopping at borrows (`VecBuffer[&Slice[u8]]<out>`), explicit element overrides (`VecBuffer[Doc<heap>]<scratch>`, `VecBuffer[Doc<strings = heap>]<scratch>`), and existential `<_>` (`VecBuffer[Doc<_>]<scratch>` for heterogeneous elements). A prefix tag immediately after `&` names the loan (`&<owner>Index`, `&<owner>Index<a, b>`), while trailing `<...>` on the referent names its backing arguments (`&Index<a, b>`, `&!Batch[T]<s>`, `&!Doc<scratch, strings = heap>`). The canonical formatted spelling omits whitespace between `>` and the referent (`&<owner>Index`), while the parser also accepts whitespace (`&<owner> Index`). A public bare mutable receiver permits replacement. Direct private helpers can rely on inferred effects.

Implementations quantify over all receiver backings. For example, `impl[T]<s> Count for Batch[T]<s>` names the binder explicitly. A trait factory returning `Self<out>` requires a receiver with one backing parameter. The factory substitutes the selected destination for that parameter. A method taking `&!Self` keeps the receiver's existing parameter. A bound supplying this factory contract permits a generic result such as `F<out>`.

See [backing and lifetime checks](MEMORY.md#struct-backing), [use-site scopes](analysis/USE-SITE-SCOPES.md), and the [grouped reference eval](../evals/mainline/storage/storage_loan.tin).

### Enums

An enum declares at least one variant. Each inline struct variant declares at least one field. These fields share the enum's visibility. Type parameters, bounds and const parameters precede `enum`, as in `type Maybe[T] enum { None; Some: T; }`.

A single-variant `match` arm or a binding `is` condition can prove that a copyable enum local holds no borrowed data. For example, `if v is Integer(n) { return v; }` can return the whole value even when another variant borrows local text. [Variant tests and lifetimes](MEMORY.md#borrow-checking)

The tag defaults to `u8`. An explicit representation may be any unsigned integer type, including a transparent alias, and must be independent of generic parameters. A variant can set its discriminant with `= expr;` after its name, payload type or closing brace. Use a constant expression of the representation type. Untyped integer literals take that type. Without an explicit value, the first variant gets zero and each later variant gets one more than its predecessor. The increment is checked only when needed. Values must be distinct and in range for each instantiation.

A payload enum can instead name a fieldless enum as its tag type. The two must have exactly the same variant names. The payload enum inherits the numeric tags by name and cannot specify discriminants. Reflection and match coverage use declaration order even when tag order differs.

```tin
type Kind enum[u16] { Idle = 500; Tick = 7; Point = 80; }
type Event enum[Kind] {
    Point { x: u8; y: u8; }
    Tick: usize;
    Idle;
}

fun horizontal(e: Event) -> u8 {
    if e is (Event.Point { x, .. }) { return x; }
    return 0;
}
```

Construct these variants with `Event.Idle`, `Event.Tick(3)` and `Event.Point { x = 1, y = 2 }`. A local with the field's name permits shorthand such as `Event.Point { x, y }`. Parenthesize a literal in a condition or match scrutinee. Supply generic arguments before the selector when inference from context or payloads is insufficient.

In a pattern, `Event.Point(p)` binds the entire synthesized struct. A qualified pattern such as `Event.Point { x = col, y = _ }` renames or discards individual fields. List each field once or end with `..` to omit the rest. Enclose the whole pattern in parentheses for inline destructuring in `is`. A bare selector in `is` tests the tag. Discard-only patterns are invalid there. Alternatives separated by `|` must bind identical sets of names with matching types. See [enum ownership](MEMORY.md#enum-ownership-and-layout) for restrictions on linear values.

`@enum_tag(e)` reads an enum value or reference once and returns its declared tag type. Fieldless enums are copyable scalars ordered by unsigned discriminant. Payload enums do not support ordering or direct integer casts. Use `@cast(usize, @enum_tag(e))` for conversion. Equality checks tags first and compares only the active payload. Every single payload and each inline field must support equality. A named struct used as a single payload follows ordinary struct rules.

### Module paths and visibility

The entry file alone may declare `module name`. The default program namespace is `user`. A program module's qualified name starts with this namespace followed by its path relative to the source root, with dots between segments and no `.tin`. For example, `main.tin` under `module app` is `app.main`. Select the root with `--source-root <dir>` or the manifest's `source_root`. Without either, the compiler uses the entry file's directory.

An import loads one file. The colon selects a [library namespace](LIBRARIES.md#canonical-module-identity-and-import-resolution).

| Import | In a program with the default namespace | Qualified name |
| --- | --- | --- |
| `import "std:fs"` | Standard library | `std.fs` |
| `import png "image:png"` | Registered `image` library | `image.png` |
| `import local "image/png"` | Program module | `user.image.png` |

A bare path stays in the importing unit. Programs search [named modules](SANDBOX.md#3-named-modules), the source root, then each `--import-root` in order. Inside a library, a bare path starts at that library's source root, even in a nested file. A library may also name itself. For example, inside `std`, `"fs"` and `"std:fs"` load the same module. Libraries cannot import program files. Standard modules can only import standard modules. External libraries may also import `std` and their own declared dependencies.

A program can load both `"image/png"` and `"image:png"`. Their declarations have distinct identities. A local `"std/vec"` has ordinary program privileges. The program namespace itself cannot be `std` or the name of a library loaded by the program.

The same rules apply to `import`, `@test import` and legacy `@import`. At most one colon is allowed. The namespace must match `[a-z][a-z0-9_-]*`. The old `lib:` prefix is reserved and rejected. Migrate `"lib:std/io"` to `"std:io"` and `"ml/tensor"` to `"ml:tensor"` for library imports.

Paths are relative and use forward slashes. Repeated slashes and `.` segments collapse, and a single trailing `.tin` is optional. The stem must be nonempty and cannot end in `/` or `.tin`. Absolute paths, backslashes, `..` segments and symlinks escaping the selected root are invalid.

Import a dependency before using its qualified names. Use a local import binding or the canonical path. A shorthand import binds the last path segment without its namespace or suffix, so `import "std:http/client.tin"` binds `client`. An explicit binding can avoid a local name collision. The program namespace and `std` cannot be shadowed. A leading dot starts lookup at the outermost root. Quote non-identifier path segments with backticks, as in `` user.`00_empty` ``. A file module can also have children. A declaration and a child module cannot occupy the same name.

A nominal declaration has one identity in its file. `pub` exposes its original name; `pub fun` signatures cannot expose private types (`E0470`). Struct fields are public by default; marking a field `priv` restricts construction, reads, writes, and borrows of that field to the defining module (`E0469`). `pub alias parent.Name = target` publishes a declaration or module in the immediate parent to importers and adds no local binding; an unprefixed `alias` is private to its file. The target can be a private declaration in the same file or an accessible public declaration. Aliases preserve target identity and have their own visibility. An alias can precede its target declaration or the import that makes its target accessible. Direct imports expose the publishing module's public aliases. A transitive dependency needs an explicit forwarding alias. Duplicate publications, alias cycles, and declarations shadowing `std`, the program namespace, or built-in type names (`E0321`, `E0319`) are rejected.

Only standard-library modules can publish outermost aliases. The compiler loads core modules (`std:drop`, `std:iter` and `std:nullable`), so `.Drop`, `std.Drop`, `std.Iter`, `std.Iterable`, `std.RefIterable`, `std.Nullable` and `std.NullableRef` are available. Unqualified `Drop` can be shadowed. [Drop name resolution](MEMORY.md#drop-name-resolution)

During migration, public standard-library types still support bare names. Use qualified names for declarations in other files. A bare name means the type from a library module that the file imports, if there is one, whatever the rest of the program imports. In a program, a library module's private type never hides another module's public type. The compiler and standard library can resolve shared internal types through a transitional index. The compiler recognizes compiler source by layout: a `compiler/src` source root whose checkout also holds `runtime/tinfold-rt.c`. Any checkout can therefore build another.

### Legacy declaration forms

The original `<=` binding forms stay valid in both compilers, and `evals/bootstrap/modules/legacy_decls.tin` keeps them working. Write new code with `type` and `import`.

| Legacy | Same as |
| --- | --- |
| `Name <= struct { ... }`, `Name[T] <= struct { ... }` | `type Name struct { ... }`, `type Name[T] struct { ... }` |
| `Name <= enum[u8] { ... }`, `<= error` | `type Name enum[u8] { ... }`, and so on |
| `alias <= @import("path");` | `import alias "path"` |

## Types

A generic declaration can require a copyable type with `T: Copy`. The compiler derives copyability and rejects handwritten `Copy` implementations. [Copy bounds](LANGUAGE.md#copy)

- **Integers:** unsigned `u8`, `u16`, `u32`, `u64`, `usize` and signed `i8`, `i16`, `i32`, `i64`, `isize`, with checked arithmetic (and arithmetic right shift on signed types). Unary `-` negates signed integers (checked) and unary `~` computes bitwise NOT. Overflow, division by zero, and failed `@cast` conversions panic; `@cast(T, expr)` converts between any numeric types and from fieldless `enum` values to integers.
- **[Named bit fields](BIT-FIELDS.md)** pack fields into one unsigned word, low bits first. In `type Flags bits[u8] { ready: bool; lane: usize(3); }`, `lane` reads as `usize` and accepts values from 0 to 7. Any unsigned type or transparent unsigned alias can serve as the word or an integer field. A bare integer takes its full width. Individual fields cannot be borrowed. Cast to or from the exact backing type with `@cast`. Field updates preserve spare bits and equality compares the entire word.
- **Integer literals** use decimal digits, hexadecimal with `0x`, or binary with `0b`. Single underscores can separate digits of the same literal, as in `1_000`, `0xFF_00` and `0b1010_0101`. A separator cannot follow a prefix, precede a suffix or end a literal.
- **Integer suffixes** set the type directly. Use `u` for `usize`, `i` for `isize`, or a fixed width (`u8`, `u16`, `u32`, `u64`, `i8`, `i16`, `i32`, `i64`). Examples include `index := 0u;`, `delta := -10i;` and `mask := 0xffu8;`. Unsuffixed integers need a type from context. Both `n := 0;` and `n := 0 - 10;` fail with E0513. [Integer inference](langref/primitives.md#integers)
- **Floats:** IEEE-754 `f32` and `f64` with decimal literals (`3.14`, `1.5e-3`, defaulting to `f64`), `+`, `-`, `*`, `/`, `%`, unary `-`, comparisons, and `@cast` conversions. A cast to an integer drops the fraction, and panics if the integer type can't hold the result or the float is a NaN. `std:num` has `f64_bits`, `f64_from_bits` and the same for `f32`.
- **Type aliases & constants:** `type Name = Target;` (or `pub type Name = Target;`) declares a transparent type alias, and `const NAME: T = expr;` (or `pub const`) declares a top-level constant evaluated at compile time ([Comptime](COMPTIME.md)). Other modules write `module.NAME` for a `pub` one, wherever a constant can stand.
- **Characters:** `char` holds one Unicode scalar value (`0..=0x10FFFF` without the surrogates `0xD800..=0xDFFF`) in 4 bytes. `==`, `!=`, `<`, `<=`, `>` and `>=` compare scalar values. Arithmetic, indexing and range loops reject it. `@cast(u32, c)` gives the scalar value, and a cast to a narrower integer is checked. No cast produces a `char`: use `char.from_u32(n)`, which returns `?char`, or `char.from_u8(b)`. [Strings and characters](STRINGS.md)
- **Strings:** `&str` borrows valid UTF-8 text. It has the layout of `&Slice[u8]`, and the two never convert implicitly: `str.from_utf8(bytes)` checks bytes and `str.as_bytes(s)` returns them. `s.len` counts bytes. A `match` or `is` on a `&str` takes string literal patterns, as in `"build" | "check" -> { ... }`, and needs a wildcard arm. `s[lo..hi]` is a `&str` and panics when an end is out of range or inside a character (E0613), while `str.slice(s, lo, hi)` returns `none`. Indexing one element is E0593. `==`, `<` and the other comparisons work on the bytes, which is also scalar value order. `str` has no size, so it is always written behind `&` (E0594). `&!str` is text that can change in place: `str.from_utf8_mut(&!buf)` checks bytes and lends them, and `str.make_ascii_uppercase`, `str.reverse_in_place` and the like keep the text valid. It is move-only, passing it to a function lends it, and `text[..]` reads it as a `&str`. A write to the bytes under a live `&str` is rejected. Text types (`&str`, `&!str`, `String<s>`) are intentionally not `Iterable`, because UTF-8 has no single element unit; iterate with `str.chars`, `str.bytes`, `str.char_indices`, or `str.lines`. [Strings](STRINGS.md#42-trait-implementations-and-collections) · [Text borrows](MEMORY.md#text-borrows)
- **Character literals:** `'a'`, `'é'`, `'\n'`, `'\u{1F30D}'` hold exactly one scalar value. The escapes are `\n`, `\r`, `\t`, `\\`, `\'`, `\0` and `\u{HEX}`. An apostrophe that starts an identifier without a closing apostrophe is a loop label (`'outer:`).
- **String literals:** `"..."` is UTF-8 text of type `&<static>str`. The escapes are `\n`, `\r`, `\t`, `\\`, `\"`, `\0` and `\u{HEX}`, with one to six hex digits that name a scalar value.
- **Raw strings:** `r"C:\new"` is a `&<static>str` without escapes. Put `#`s around the quotes when the text holds a quote: `r#"say "hi""#` ends at `"#`. A raw string can span lines and keeps the line breaks. It works as a pattern too.
- **Byte literals:** `b'a'` is a `u8`, and `b"GET \xff"` is a `&<static>Slice[u8]`. A string literal never converts to bytes, so write `b"..."` where bytes are expected. Both hold printable ASCII. `\xHH` takes exactly two hex digits and writes any other byte.
- **Others:** `bool` and `void`.
- **Optionals:** `?T`, with `none`. Handle one with `if v := opt`, `if opt is Some(v)`, `match`, `!`, `or <expr>`, `or { ... }`, or propagate `none` with `?` in a `?R`-returning function.
- **Results:** `T ! E`, where `E` must be an `error` type (E0538). Flat `error` types are 2-byte `u16` codes (`0..65535`); payload `error` types may carry borrow-free (except `<static>`), `<heap>`-or-value, acyclic, `DropSafe` variant payloads ([Payload error types](ERROR-PAYLOADS.md)). Handle a result with `or (err) <expr>`, `or (err) { ... }`, `or <expr>`, `or { ... }`, `match`, `!`, or propagate it with `?`.
- **Tuples:** `(T1, T2, ...)` values constructed with `(e1, e2, ...)`, indexed by `.0`, `.1`, ..., and destructured with `let (a, b) = expr;`, supporting mutation, borrows, structural `==`/`!=`, generic inference, and automatic element `Drop`.
- **Fixed-size arrays:** `[T; N]` (where `N` is a compile-time `usize` expression, including literals, top-level `const`s, and const generic parameters) constructed with `[e0, e1, ...]` when typed as `[T; N]` or repeat `[v; N]` (requires `T: Copy` for `N > 1`), supporting `.len`, bounds-checked `a[i]`, mutation, `&a[i]`/`&!a[i]`, slicing `a[lo..hi]`/`a[..]`, structural `==`/`!=`, and automatic element `Drop`. [Comptime](COMPTIME.md)
- **Slices and buffers:** borrowed `&Slice[T]` and `&!Slice[T]`, and owned `VecBuffer[T]`, which is move-only and participates in consuming cleanup. `&VecBuffer[T]` coerces to `&Slice[T]` and `&!VecBuffer[T]` coerces to `&!Slice[T]`; to read a `&!VecBuffer[T]` as a shared `&Slice[T]`, slice it with `buf[..]`. [Ownership](MEMORY.md#ownership-and-drop)
- **Function values:** `fun(T1, T2) -> R`, non-capturing. [Function values](#function-values)
- **`any`:** a tagged borrow of a frame-backed copyable value. [`any`](#any)
- **Collection literals:** Use a type followed by braces, or brackets when the type follows from context or the entries. [Arrays and slices](#array-literals) · [Maps](#map-literals)

## Expressions and calls

### Array literals

For a local variable or a top-level constant, `[T; _]` infers the fixed length from an array literal. The compiler counts the elements in `[a, b, c]`, uses the repeat count in `[v; N]` and infers zero for `[]`. A signature or a nonliteral initializer cannot supply the count (E0513).

A type before braces fixes the type of the expression, including in a function argument. A fixed array owns its elements. Its length must match the initializer. Use `_` to count the elements or take the repeat count.

```tin
rgb := [u8; 3] { 32, 64, 128 };
samples := [u16; _] { 100, 200 };
zeros := [u8; _] { 0; 256 };
view := &Slice[u8] { 1, 2 };
scratch := &!Slice[u8] { 1, 2 };
scratch[0] = 3;
```

An expected `[T; N]`, `&Slice[T]` or `&!Slice[T]` supplies the type of `[a, b, c]`. Without context, a list produces a read-only slice of the first element's type and `[v; N]` produces a fixed array. An untyped integer defaults to `usize`. An empty `[]` needs context (E0523). Explicit empty forms include `[u8; 0] {}` and `&Slice[u8] {}`.

List elements evaluate left to right. Slice elements must be copyable (E0520). Re-evaluating a nonempty slice literal in a loop writes new elements into the same frame slots. A nonempty slice borrows the frame that built it. Returning it from that frame is rejected (E0418). Copy it into the selected arena with `slice.from` to return arena-backed storage. [Borrow rules](MEMORY.md#borrow-checking)

### Map literals

Import `std:map`. Write `Map[K, V] { key: value, ... }` or `[key: value, ...]`. The expected map type supplies both types when available. Otherwise the first key and value supply them independently, with untyped integers defaulting to `usize`.

```tin
scores := Map[&Slice[u8], i32] { b"alice": 100, b"bob": 85 }!;
counts := [1: 10, 2: 20]!;
empty: Map[u8, bool] = [:];
```

A nonempty literal reserves capacity for the entries and yields `Map[K, V] ! AllocErr`. Select a scope after the closing delimiter, as in `[1: 10]<scratch>?`. Empty `Map[K, V] {}` and contextual `[:]` use `map.new` and are infallible. Each key evaluates before its value in source order. Repeated literal integer, byte, character, boolean and text keys are rejected (E0599). Runtime collisions follow `map.insert` replacement semantics. Keys require `Copy + Hash + Eq` and a populated map needs values that can be dropped automatically.

A direct `comptime` map literal produces a shared `&<static>Map[K, V]`. Construction, lookup and iteration allocate nothing at runtime. Use the reference directly with readers such as `map.get`. The same reader accepts a shared borrow of an ordinary map. Mutation requires `&!Map`, which a static reference cannot provide.

```tin
const FLAGS: &<static>Map[u8, bool] = comptime [:];
codes := comptime [b"OK": 200, b"NotFound": 404];
small := comptime Map[u8, bool] { 1: true, 2: false };
```

All entries must be known at compile time. Supported keys are unsigned integers, booleans, characters, byte slices and text. Values must be `Copy` and [safe for static publication](COMPTIME.md#stage-1b--explicit-static-data-publication--relocations). Duplicate keys, including computed duplicates, fail compilation. Omit the allocation scope and any trailing `!` or `?`. A literal with just a `comptime` key or value still constructs an ordinary map.

### Trailing lexeme literals

A [lexeme literal](LEXEME-LITERALS.md#2-grammar) can follow a call as its final argument. When it is the only argument you can omit the parentheses.

```tin
n := count @[a + b];              // count(@[a + b])
v := parse(base) @[1 + 2]?;       // parse(base, @[1 + 2])?
```

Keep the `@` next to `[`. A call can have one trailing literal or one trailing closure. Put any allocation scope before the literal, as in `slice.from()<scratch> @[a b]!`.

### Function values

A non-generic top-level function name is a non-capturing function value. Use the module-qualified name for an imported function. Locals shadow bare function names. The value's `fun(T...) -> R` type records its parameter and result types. Omitting the result means `void`.

`callback(args)` calls a function-valued parameter, local, or field. Unwrap an optional function value before calling it. Function values support neither equality nor captures. Generic declarations cannot be used as function values. See [storage-tag restrictions](MEMORY.md#storage-tags-and-proofs) and [indirect call lowering](COMPILER.md#4-calls-and-functions).

### Closures

**Partly implemented** in the Tinfold compiler and the seed: literals and captures, the trailing form, the three function types and their conversions, calls through locals, fields and indexes, `closure.heap`, `&fun` callbacks in `std` (sorting, `col.fold`, `col.each`, the map `*_by` lookups, every `drop_with`, `chan.free_with` and `recovery.discard_pending`), and checks E0473–E0476, E0478, E0418, E0420 and E0539. Planned: precise effect summaries, result tags and the remaining checks, closures for `worker.run`, `thread.spawn`, `thread.spawn_in`, `map.new_with` and `set.new_with`, `std:inspect`, and inlining. [Decision](DECISIONS.md#10-closures)

A closure is a function value that captures values from where it's created. There are three function types, and a parameter's type says which values it accepts:

| Type | Holds | Copy | Environment |
| --- | --- | --- | --- |
| `fun(T) -> R` | a plain function: a named function, or a closure literal that captures nothing | yes | none |
| `&fun(T) -> R` | a non-escaping closure: a borrow of a callable object, such as a capturing literal, a plain function value, or `&c` of an escaping closure `c` | yes (an ordinary `&T`) | a frame slot of the creating function |
| `fun<heap>(T) -> R` | an escaping closure: a heap owner of a callable object | no, move-only; dropping it frees the object | a heap block |

A plain function converts implicitly to both closure types. Nothing converts back to `fun(T) -> R`. Closure types support no equality.

**Calls.** Every kind is called the same way, `f(args)`. Calling a closure held in a place only reads that place, so `s.cb(x)` and `v[i](x)` don't move the closure out. To call an optional closure, borrow its payload: `if cb := &s.maybe_cb { cb(x); }`.

**Literals.** `|a, b| a.n < b.n` has an expression body, and the body extends as far as possible. `|x: usize| -> usize { return x + 1; }` has a block body. A literal's kind comes from the expected type:
- a plain function if it captures nothing;
- an escaping closure where `fun<heap>` is expected;
- otherwise a non-escaping closure.

**Creating a closure never allocates.** A literal builds its callable object in a frame slot.
- **Keeping one.** Code that keeps a closure copies it with `closure.heap(f)` from `std:closure`, which returns `fun<heap>(T) -> R ! AllocErr`. It's backed by an intrinsic, because it works for every closure signature.
- **Writing a literal where `fun<heap>` is expected** performs that copy. The literal always has type `fun<heap>(T) -> R ! AllocErr`, even when it captures nothing and can't fail, so adding a capture never changes what compiles:

```tin
work: fun<heap>(usize) -> usize = (|x| x + base)?;
```

- **Functions that store a closure take `&fun` and copy it themselves**, reporting failure through their own error type. So callers never handle closure allocation:

```tin
t := thread.spawn_in(&!g, arg, |x| { return x + base; })?;   // spawn copies `work`; failure is ThreadErr
```

**Loops.** Each evaluation of a literal reuses its frame slot. A `&fun` kept past its loop iteration is an error (E0474). To keep one per iteration, store `fun<heap>`:

```tin
fs := vec.new[fun<heap>() -> usize]();
for i in 0..3 {
    vec.push(&!fs, (|| i)?)?;   // each iteration's closure is copied into fs
}
```

**Inference.** Parameter and result types may be left out only when the literal is passed or assigned where a function type is expected (E0539). In a generic call, the other arguments are typed first, so with `zero: usize = 0;`, `col.fold(&v, zero, |acc, x| acc + x)` fixes `A` from `init`. An untyped integer literal doesn't fix a type parameter (E0524). The literal's parameters come from the instantiated parameter type, and its body fixes any type parameter that appears only in the result, such as `R` in `thread.spawn`. The expected type reaches a literal through parentheses, `?` and `or`.

**Function types in a result.** `->` takes the longest result it can, including `! E`. In `fun make() -> fun<heap>(usize) -> usize ! AllocErr`, the `! AllocErr` belongs to the closure's result. Parentheses group a type, so when `make` itself is fallible, write `fun make() -> (fun<heap>(usize) -> usize) ! AllocErr`.

**Results.** Any closure result that can carry a borrow (a bare borrow, a struct holding one, an optional, `any`, or a closure) may borrow only:
- `<out>` storage, allocated in the caller's selected scope;
- `<static>` storage;
- storage named by a tag on one of the closure's own parameters.

A literal declares a parameter tag before its parameters: `|<src> s: &<src>Slice[u8]| -> &<src>Slice[u8] { return s[0..1]; }`. A closure's result never borrows captured memory (E0478), and closures can't return `&!T`. So calling a closure again can't invalidate an earlier result. Function types carry these tags, as in `&fun(usize) -> &<out>Slice[u8] ! AllocErr`. A function can't become a function value if its body uses `proven`, its signature has a `where` clause, or a parameter has a static-element tag (E0427). A call that would place an `<out>` borrow on the heap is E0438 at the call that selected the heap, including through callees that call the closure in the scope they inherited.

**Trailing closures.** A closure for a call's last parameter may follow the call's closing `)`, when its parameter list is followed by a block body:

```tin
sort.sort(&!items) |a, b| { return a.n < b.n; };
total := col.fold(&v, zero) |acc, x| { return acc + x; };
```

- **Same program.** `f(args) |x| { ... }` means exactly `f(args, |x| { ... })`, in any position. A `?` or `or` after the block applies to the call.
- **Parentheses and scope.** The parentheses are required even with no other arguments. An allocation-scope suffix comes first, as in `f(x)<scratch> |y| { ... }`.
- **Operators keep their meaning.** `f(x) | y` and `f() || g()` are still `|` and `||`, because no `{` follows. `{` never starts an operand, so this check is never ambiguous.
- **Only after a call.** The `)` must close a call's argument list. `(a) |x| { ... }` is not a trailing closure.

**Captures.** A closure captures every outer local its body reads, by value, when the closure is created. Reading `s.n` captures all of `s`. Copy the field into a local first to capture only it.
- **Read-only copies.** The captured copies are read-only in the body (E0476).
- **No move-only captures (E0473).** A closure never captures a move-only value. A non-escaping closure captures a borrow instead, through a local such as `b := &buf;`. Capturing a moved local is E0411.
- **A captured `&!` borrow is the pointer itself**, not a pointer to the local `b`. The outer `b` stays usable, and conflicts show up through the closure's effects.
- **Effects.** Calling a closure has the effects of its body on captured memory. A caller's view of memory the closure invalidates can't be used across a call to it (E0419). [Closure captures](MEMORY.md#closure-captures)
- **Escaping closures with borrowed captures** are bounded by those borrows, as any heap owner holding borrows is (E0418, E0420), and can't reach another thread (E0421).

**Control flow.** `return` leaves the closure, and `?` propagates the closure's own error type. `break` and `continue` can't reach a loop outside the closure, with or without a label (E0475). An `or` block or a `for` loop can still leave the enclosing loop or function. A closure can't refer to itself (E0401); recursion uses a named function.

**Generics.** Inside a generic function, a captured value of type `T` requires `T: Copy`. The literal itself isn't generic.

**Inlining.** When a closure literal is passed to a closure parameter of an `@inline` function, the compiler inlines the function and the closure body. It also specializes, once per literal, any functions the callee forwards that parameter to unchanged. So `col.each(&v) |x| { ... }` costs the same as a `for` loop, and `sort.sort` with a literal makes no indirect calls. Whether `@inline` is present never changes whether a program compiles.

**Standard library.**
- **`&fun` (called during the call):** `sort.sort`, `stable_sort`, `sort_range`, `col.fold`, `col.each`, the map `*_by` lookups, every `drop_with`, `chan.free_with`, `recovery.discard_pending`, `worker.run`, `thread.spawn_in`. A scoped thread borrows its closure until it's joined.
- **`&fun` (stored, copied with `closure.heap`):** `thread.spawn`, which maps a failed copy to `ThreadErr.SpawnFailed`; `map.new_with` and `set.new_with`, which return `! AllocErr`. `thread.spawn` keeps its `arg` parameter, which is still how move-only data reaches a thread.
- **Plain functions:** `map.new`, `map.with_cap`, `set.new`, `set.with_cap` (infallible), `mem.set_hook` and `panic.set_reporter`.

### Inspecting values: `std:inspect`

**Designed; not implemented yet.** [Decision](DECISIONS.md#10-closures) · [Runtime lookup](RUNTIME.md#allocation-hooks-and-profiling)

`std:inspect` shows a value's size and bytes and where memory lives. It's for tests, debugging and evals, and it's safe: every view it returns is a read-only borrow tied to its source.

```tin
import inspect "std:inspect"

pub type Storage enum { Static; Frame; Heap; LocalArena; ThreadArena; }

pub fun size_of[T]() -> usize
pub fun align_of[T]() -> usize
pub fun bytes[T]<src>(v: &<src>T) -> &<src>Slice[u8]
pub fun storage[T](v: &T) -> Storage
pub fun target_storage[T](v: &T) -> Storage
pub fun target_bytes[T]<src>(v: &<src>T) -> &<src>Slice[u8]
```

- **`size_of` and `align_of`** give `T`'s layout, the same numbers the compiler uses for frame slots and allocations.
- **`bytes(&v)`** views `v`'s own bytes, exactly `size_of[T]()` of them. For a pointer-like value, these are the pointer's bytes.
- **`storage(&v)`** reports where `v` itself lives.
- **`target_storage(&v)` and `target_bytes(&v)`** follow the pointer inside `v`. `T` must be pointer-like (E0540):

  | `T` | Target bytes |
  | --- | --- |
  | `&U`, `&!U` | `size_of[U]()` bytes |
  | `&Slice[U]`, `&!Slice[U]` | `len * size_of[U]()` bytes |
  | `VecBuffer[U]` | the backing storage's `len * size_of[U]()` live bytes |
  | `&fun(..)`, `fun<heap>(..)`, `fun(..)` | the callable object, as many bytes as its header says |

- **Storage is classified at run time.** In order:
  - **`Frame`:** inside the current thread's stack.
  - **`Static`:** inside the program's read-only or static data.
  - **`LocalArena`:** inside a chunk of a lexical arena open on this thread.
  - **`ThreadArena`:** inside a chunk of this thread's arena.
  - **`Heap`:** anything else.
- **Determinism.** Addresses change between runs, so evals don't print pointer bytes. They compare them, as in `bytes(&p) == bytes(&q)`, or they print sizes, `Storage` values and non-pointer bytes.

### `any`

An expression of a copyable type wraps implicitly where `any` is expected. The wrapper stores a type tag and a borrow of a frame-local copy. Copying the wrapper preserves that borrow. A `match` on `any` uses type arms such as `usize(n) -> { ... }` and requires a final wildcard.

Use `arena.any(value)<settings>!` to copy a concrete value into an arena.
The result is `any ! AllocErr`. A helper can return `any<out> ! AllocErr`
to use the caller's arena. Match the result exactly like an implicit `any`.
See [arena snapshots](analysis/SCOPED-ANY.md).

### Formatting text with `std:fmt`

`format(out: &!VecBuffer[u8], pattern: &Slice[u8], args: &Slice[any]) -> void ! FormatErr`
appends formatted bytes to `out`.

```tin
fmt.format(&!out, b"{1}: {} {{ok}}", [42, "count"])!; // count: 42 {ok}
```

- `{}` consumes the next sequential index, starting at zero. `{N}` selects a zero-based decimal index and leaves the sequential index unchanged.
- An integer placeholder can end with `:[0][width][b|x]`, as in `{:08b}` or `{0:4x}`. `width` is the minimum number of characters, including a minus sign. Padding uses spaces before the sign, or zeros after it with the leading `0`. `b` selects binary and `x` lowercase hexadecimal, both without a prefix. Negative values print as a minus sign and magnitude in every base. A width or base on any other type is `UnsupportedType`.
- Plain placeholders accept `f32` and `f64` at their original width. Finite values use shortest round-trip digits and preserve negative zero. Special values print as `NaN`, `inf` and `-inf`. JSON rejects non-finite values.
- `{{` and `}}` append literal braces.
- Signed and unsigned integers render in decimal by default in the native compiler. The seed supports `u8`, `u16`, `u32` and `usize`. Booleans render as `true` or `false`. A `char` and a `&str` append their UTF-8. Byte slices append their bytes unchanged. Extra arguments are allowed.
- The formatter keeps its state in local counters. If the output needs to grow, it uses the buffer’s allocator. Errors are `MalformedPattern`, `ArgumentOutOfRange`, `UnsupportedType`, and `OutOfMemory`. Bytes already appended stay in the buffer on error.

`format_str(out: &!String, pattern: &str, args)` appends to a `String`, and `format_string(pattern, args)` returns a new one. Both take the same patterns. They reject a byte slice with `UnsupportedType`, since its bytes may not be text. On error, `out` keeps the text written so far and is still valid UTF-8.

`fmt.debug(&!out, &value)` appends a diagnostic representation to a String. It prints `<opaque>` for enums with destructors, redacts private fields, limits traversal to 16 levels, 64 children per container and 1,024 nodes, and may expose public data. See [structural formatting](analysis/DYNAMIC-VALUES-INI.md#2-structural-debug-output).

For configuration files, [std:ini](analysis/DYNAMIC-VALUES-INI.md#3-typed-ini) can decode directly into a struct or build a searchable document. Both paths borrow strings from the input.

`std:io` prints text: `print`, `println`, `eprint` and `eprintln` take a `&str`, and the `printf` family formats with `format_str`. Use `write_stdout` and `write_stderr` for bytes. In `std:fs`, `read_to_string` and `write_string` read and write text files. Paths, program arguments and file contents can hold any bytes, so the other functions of `std:fs`, `std:env` and `std:process` take and return bytes.

For all-or-nothing formatting, format into a separate buffer and append it to the destination after formatting succeeds.

### Operators, struct literals, and unwrapping

From highest to lowest, infix precedence is `* / %`, `+ -`, `<< >>`, `&`, `^`, `|`, comparisons (`==`, `!=`, `<`, `<=`, `>`, `>=`) and `is`, `&&`, `||`, then `or`. Boolean conjunction and disjunction short-circuit. `+`, `-`, and `*` trap on unsigned overflow, and `/` and `%` trap on division by zero; `<<` and `>>` do not trap (the shift count is masked modulo 64 on `usize`, and bits shifted past the width of `u8`/`u16` are truncated).

- **Literals take the type of the other operand,** on either side: `n * 4`, `4 * n`, `3 < n`, `1 + 2 * n`. Two operands without a type, as in `3 < 4`, are E0513 unless the context gives a type.
- **Equality of structs:** `a == b` compares two structs or tuples field by field. The struct must be copyable, every field must be comparable, and a module can compare a struct with `priv` fields only if it declares it. Otherwise it is E0504. Enum payloads follow the same rule.
- **Pattern predicate (`is`):** `x is Pat` evaluates to `bool`, testing `x` against one or more `|`-separated patterns (variants, literals, integer/byte ranges, or `any` types), as in `op is Copy | PtrOffset`, `b is b'0'..=b'9' | b'a'..=b'f'`, or `!(x is Pat)`. Inside `is`, `|` separates pattern alternatives and binds tighter than `&&` and `||`. Standalone `is` expressions and `|`-patterns cannot bind payloads (E0542, E0543); payload bindings are allowed in `if` and `for` conditions (including `&&`-chains), as in `if expr is Expr.Call(call) { ... }` or `for tok is Ident(id) { ... }`. A non-binding `is` test on a move-only local inspects its tag without moving the local.
- **Contextual struct literals** omit the type name when a declaration, assignment, function argument, return type or enclosing literal supplies the struct type. For example, `p: Pair = { left = 1, right = 2 };` initializes by name. Without an expected struct type, use `Pair { ... }` (E0513).
- **Positional initialization** supplies exactly one expression per field in declaration order. `p: Pair = { 1, 2 };` and `p := Pair { 1, 2 };` have the same effect. Field visibility still applies. A wrong count is E0505. Mixing positional expressions and named assignments is E0506.
- **Bare identifiers** in a contextual `{ y, x }` are positional. With an explicit type name, `Pair { y, x }` keeps the existing named shorthand. An explicit field assignment selects named mode, so `{ left, right = 2 }` uses shorthand for `left`.
- **Struct literal shorthand:** `Pair { left, right }` is shorthand for `Pair { left = left, right = right }`, and can be mixed with explicit `field = expr` initializers.
- **Unwrapping and fallback:** Postfix `expr!` returns the success value of a result or the payload of an optional, panicking on error or `none`. Postfix `?` propagates a compatible failure to the enclosing function: `T ! E` in an `R ! E` function, or `?T` in a `?R` function. `or` handles `none` or `Err` with either a diverging block (`or { ... }`, `or (err) { ... }`) or a short-circuiting value-yielding fallback expression (`or <expr>`, `or (err) <expr>`). `or` is right-associative, and optional `or` cannot bind an error value (E0544). Follow the [owned error rules](#types) when the error carries a linear value.

## Statements and control flow

- **Locals and blocks:** `x := expr;`, `x: T = expr;`, `x: T;` (uninitialized local requiring definite whole-variable initialization on all paths before first use; `E0496` if used uninitialized or possibly uninitialized), and bare `{ ... }` blocks with their own local scope and cleanup.
- **Operand order:** operands are evaluated from left to right, and each keeps the value it had then, even when a later operand assigns to the same variable. In `n + set(&!n)`, the left operand is `n` before the call. This covers binary operators, call arguments, the elements of arrays and tuples, the bounds of a range, `s[i]`, `&s[i]`, and `s[lo..hi]`, which reads `s`, then `lo`, then `hi`. `s[i] = x` reads `s`, then `i`, then `x`.
- **Parallel assignment** accepts two or more writable targets with one expression each, as in `a, b = b, a;`. The native compiler evaluates destination addresses from left to right, then saves the values from left to right before storing them in target order. The last store wins for repeated destinations. Pending owners receive ordinary cleanup on early exit.
- **Assignment and dereference:** `x = expr;`, nested `a.b.c = expr;`, `b[i] = expr;`, `b[i].f = expr;`, `a.b[i] = expr;`, `*r = expr;`, and compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`) on any writable place. Unary `*r` reads a copyable value through `&T` or `&!T` (E0537 on non-references).
- **Slices:** `s[i..j]`, `s[i..]`, `s[..j]`, and `s[..]` produce a shared subslice (`&Slice[T]` or `&str`) of a slice, `VecBuffer`, array, `String`, or `&str`/`&!str`, with omitted bounds defaulting to `0` and `s.len`. Use `&!s[i..j]`, `&!s[i..]`, `&!s[..j]`, or `&!s[..]` (on a writable local, `.field`, or indexed element place) to obtain a mutable subslice (`&!Slice[T]` or `&!str`).
- **Shared borrows:** `&` takes a local, a constant, or a call's value, and a field or element of one: `&x.f`, `&a.b[i]`, `&LIMIT`, `&config.TABLE[i]`, `&f(x)`, `&f(x)?`, `&f(x).g[i]`. What follows a call belongs to the borrowed place. A constant has one place in read-only data, for the whole program. The value of a call gets a place in the enclosing block, [until the block ends](MEMORY.md#borrow-lifetimes-and-constraints). It must not own anything (E0415), so bind an owner to a local instead. `&!` takes neither a constant nor a call.
- **Feature selection.** At module scope, `comptime if @has_feature("nested_field_assignment") { ... } else { ... }` selects a group of function declarations. The `else` is optional. Only selected functions enter name resolution. The seed skips balanced tokens in the inactive arm, so newer syntax must still tokenize there. The self-hosted parser checks syntax in both arms. The same query is a boolean literal in expressions. Unknown features return `false`. Both compilers advertise `comptime_if`. The self-hosted compiler also advertises `if_clauses`, `ast_parameters`, `nested_field_assignment`, `fieldwise_drop` (automatic cleanup of owning struct fields), `floats`, `uninit_locals`, and [`flow`](FLOW.md). Test the capability required by the implementation, so a compiler that adds support can use it immediately.
- **Condition lists.** Both statement and expression forms of `if` and `comptime if` evaluate comma-separated clauses from left to right. In `if x := lookup(), y := plan(x), y.ready { ... }` or `if let (k, v) = str.split_once(line, "="), k != "" { ... }`, an optional binding (single or `let` destructuring) unwraps its payload or branches to the shared `else`. A plain binding always succeeds, even when it binds `false`. At least one clause must test a boolean or unwrap an optional (E0503). Bindings, including those introduced by `let`, `is`, and `&&`, are visible in later clauses and the success branch. Repeating a name within the chain gives E0402. If a later clause fails, owned bindings are cleaned up before `else`. A failed comptime test skips semantic checking of the remaining clauses, including in generated fields and match arms.
- **Branches and matching.** `if cond { ... } else if cond2 { ... } else { ... }` chains branches and can be used as an expression (`x := if cond { a } else { b };`); `if v := opt { ... }` binds a present optional payload, and `if x is Pat { ... }` (and `&&`-chained `is` conditions) binds a matched pattern payload in the `then` branch. `match` works as a statement or expression (`Pat -> expr,`) over enums, errors, optionals, results, `bool`, `char`, integer types (`u8`..`u64`, `usize`, `i8`..`i64`, `isize`), and `any`. Both `match` and `is` support `|` or-patterns (`A | B -> ...`), inclusive and half-open range patterns over integer, byte and character literals (`b'0'..=b'9'`, `0..10`, `'a'..='z'`; empty ranges are E0541), constants of these types, `bool` and `&str` in place of a literal (`LIMIT`, `limits.MAX`, `LOW..=HIGH`; a constant of another type is E0501), and scrutinee-inferred bare variant names (`Copy`, `Call(call)`, `Some(v)`, `None`, `Ok(v)`, `Err(e)`) alongside qualified `Type.Variant` names (unambiguous because `_` is the only wildcard and Tinfold has no bare variable-binding pattern). `match` arms also support `if cond` guards (`Pat if cond -> ...`); guarded arms do not count toward exhaustiveness. A wildcard cannot cover a linear payload; bind it in a named arm.
- **Loops.** Use `for i in a..b` for a half-open range or `for i in a..=b` for an overflow-free inclusive range over `u8`, `u16`, or `usize`; `for cond` for a condition (including `for x is Pat { ... }` with pattern bindings); and `for item in expr` for an iterable or iterator. Any loop may carry a `'label:` prefix (duplicate enclosing labels are E0472). [Iteration traits](LANGUAGE.md#container-iteration)
- **Range counters.** A range evaluates its bounds once. The loop variable is the writable counter. At the end of the body or on `continue`, the loop adds one to its current value. An inclusive loop exits before that addition if the counter has reached or passed the upper bound. Thus `i += 1;` skips one extra index. After a write, the loop's entry test alone no longer proves that `xs[i]` is in bounds. [Example](langref/control-flow.md#loops)
- **`break` and `continue`.** Both apply to the innermost loop by default, or to an enclosing `'label` (`break 'outer;`, `continue 'outer;`; unknown labels are E0471), and clean up all scopes they exit. A range `continue` advances the counter before checking the condition. An iterable `continue` requests the next item. An `or` fallback in a loop can use either statement to leave the current block.
- **`defer call(...);` and `defer { ... }`** register a call or block at the current scope. Pending defers and automatic destructors run in reverse registration order on scope exit, including on unwind. A deferred body can branch, loop, declare locals and register its own defers, but it can't leave: `return`, `?`, and `break` or `continue` to a loop outside it are `E0443`. [Ownership](MEMORY.md#ownership-and-drop) · [Panics](RUNTIME.md#panics-and-recovery)
- **Destructuring (`let`):** `let (a, b) = expr;` unpacks a tuple into flat bindings (with `_` holes allowed for non-linear elements; a 1-tuple uses a trailing comma `let (a,) = expr;`, and `let () = expr;` / `let (a) = expr;` are syntax errors), and `let Pair{left, right} = expr;` unpacks a struct in its defining module. Both forms evaluate any RHS expression, copy `Copy` values, and move move-only or linear owners without calling a struct's outer destructor. Patterns, `_` holes, and drop order are specified under [Destructuring](MEMORY.md#destructuring).

## Scoped storage

Use `with arena name { ... }`, `with arena name(chunk_size) { ... }`, or `with arena name(chunk_size, limit) { ... }` to open a lexical arena, `with heap { ... }` to select the heap, and `f(args)<scope>` to select a destination for one call. The [memory reference](MEMORY.md#allocation-scopes-on-calls) specifies storage tags, proof syntax, and escape rules.

## Declaration tags and intrinsics

Function declarations may carry `@` tags immediately before `pub fun` or `fun`:

- `@inline`: instructs the native backend to inline calls to the function (emits LLVM `alwaysinline` for zero-cost `std/` wrappers; panic stack traces preserve inlined frames via DWARF 4 `DW_TAG_inlined_subroutine` metadata).
- `@cold`: instructs the native backend to mark the function `cold noinline` so slow paths (growth, fallback sorts) stay out of hot loops.
- `@internal`: grants the function body permission to call restricted `@` intrinsics. Only valid in a standard library module (origin `Standard`) that declares `enable @internals` at the top of the file (`E0440`, `E0441`).

Struct declarations pack their fields by descending alignment by default (preserving declaration order among fields of equal alignment) to avoid unnecessary inter-field padding; inline enum variant structs and tuples pack by the same rule. Reflection (`@fields`, `meta.type_info`) keeps fields in declaration order while reporting each field's actual byte offset.

- `@c_layout`: placed immediately before `pub type` or `type` on a `struct` declaration, disables field reordering and lays out fields in exact declaration order matching the C ABI (for FFI and runtime-boundary structs such as `PanicReport`, `PanicSite`, `Frame`, and `MemEvent`). Applying `@c_layout` to any other declaration or repeating it is a parse error (`E0208`).

Platform and compiler primitives are `@name(...)` intrinsics (such as `@sys_*`, `@mem_*`, `@meta_*`, `@panic_*`, `@stack_capture`, `@buf_*`, `@checked_*`, `@wrapping_add`, `@wrapping_sub`, `@wrapping_mul`, `@mul_high`, `@ctz`, `@clz`, `@f32_bits`, `@f64_bits` and their inverses, `@f32_sqrt`, `@f64_sqrt`, `@atomic_*`, `@thread_*`, `@chan_*`, `@mutex_*`). Their names and signatures are rows of the builtin table (`compiler/src/tables.tin`). Except for `@cast`, `@panic`, and the compiler-level reflection forms in [Comptime](COMPTIME.md), calling an `@` intrinsic outside an `@internal` function is a compile error (`E0442`). User code uses the safe standard library modules (`std:buf`, `std:vec`, `std:num`, `std:fs`, `std:io`, `std:env`, `std:process`, `std:mem`, `std:random`, `std:meta`, `std:panic`, `std:worker`, `std:stack`, `std:atomic`, `std:thread`, `std:chan`, `std:mutex`). [LLVM lowering](COMPILER.md#llvm-lowering) · [Memory hooks](RUNTIME.md#allocation-hooks-and-profiling)

### Assembly

An `@internal` function may start with one `asm` block for each target. Native code for that target runs the block, and every other engine runs the rest of the body. [Assembly](ASSEMBLY.md) specifies the operands, the checks and the lowering.

```tin
@internal
fun mul_add(a: u64, b: u64, c: u64) -> (u64, u64) {
    asm macos-arm64 -> (low, high) {
        mul low, a, b;
        umulh high, a, b;
        adds low, low, c;
        adc high, high, xzr;
    }
    asm linux-x64 -> (low, high) {
        mov rax, a;
        mul b;
        add rax, c;
        adc rdx, 0;
        mov low, rax;
        mov high, rdx;
    }
    x := num.wrapping_add[u64](num.wrapping_mul[u64](a, b), c);
    return (x, num.wrapping_add[u64](num.mul_high[u64](a, b), if x < c { 1 } else { 0 }));
}
```

- **The block** names its target, its outputs (the function's result) and the instructions, in the target's own syntax and operand order, each ending with `;`. A label is a name and `:`.
- **Operands** are the function's parameters (64-bit integers, and slices of `u64` as `b` for the address and `b.len` for the length), the outputs, the target's fixed registers, numbers, addresses such as `[b, 8]`, conditions and labels.
- **The compiler checks** each instruction against the target's table: its operands, the names, registers read before they're written, flags read before they're set, and labels. A block can't call or return.
- **Only `@internal` functions** may hold blocks, and not generic ones, methods or closures.

[SIMD and tensor kernels](SIMD.md) describes the `std:simd` and `ml:tensor` interfaces over `@simd_*` intrinsics.

## Compile-time evaluation and reflection

**Designed** (staged across 1A–3B). `comptime` evaluates ordinary functions over checked, pre-optimization MIR at compile time with no `const fn` color, supports explicit static data publication (`std:meta`), `comptime if`/`comptime for`, `[const N: usize]` const generics, and nominal, `priv`-safe reflection (`@fields`, `@variants`, `@field`, `@field_mut`, `@variant`, `std:meta`). See [Comptime, const generics, and reflection](COMPTIME.md) for the complete specification, and [Lexeme literals](LEXEME-LITERALS.md) for the `@[...]` lexeme-literal design.

## Traits

### Custom nullable values

A wrapper can reserve a valid value of its own as a sentinel. Define `impl Nullable[T] for Wrapper` with `fun from_none() -> Self` and `fun into_opt(self: Self) -> ?T`. The type argument specifies the associated type `Item`. Each wrapper can have only one implementation. The standard library provides a four-byte unsigned index with a configurable sentinel.

```tin
import nullable "std:nullable"

fun parent(x: OptU32[0]) -> ?u32 {
    return x?;
}

fun main() {
    missing: OptU32[0] = none;
    index := nullable.some[0](42);
    if i := index, i == 42 && parent(missing) is None {
        return;
    }
    @panic("unexpected index");
}
```

The constructor rejects the reserved value. In a wrapper context, `none` calls `from_none`. Bindings (including `comptime if`), `!`, `or`, `?` and optional patterns in `match` or `is` call `into_opt` once. A failing `?` constructs absence for the enclosing return type, which can be a different wrapper or a built-in optional. Declared enum variants take precedence over optional patterns, including variants named `Some` or `None`. Use `wrapper.into_opt()` to match the converted value explicitly.

For a move-only wrapper these operations transfer ownership. Array repetition cannot copy such a wrapper, even when its initializer is `none`, since `from_none` may return an owned resource. To inspect a shared borrow instead, implement `NullableRef[T]` with `fun as_opt(self: &Self) -> ?&T` and use `if r := &wrapper`. The reference remains tied to its owner. An outer `?Wrapper` can represent both `none` and a present wrapper holding the sentinel.

### Trait declarations and implementations

```tin
type Iter trait {
    type Item;
    fun next(it: &!Self) -> ?Self.Item;
}

type Iterable trait {
    type Item;
    type Iter: Iter;
    fun iter(c: &Self) -> Self.Iter;
}

type Push trait {
    type Item;
    fun push(c: &!Self, value: Self.Item) -> void ! AllocErr;
}
```

- Traits share their module’s declaration namespace with structs, enums, and errors. Use `pub type` for qualified access from other modules. An alias preserves the trait’s identity. [Module paths and visibility](#module-paths-and-visibility)
- Each trait body contains zero or more associated type declarations (`type Name;` or `type Name: Bound;`) and one or more function signatures (`fun name(params) -> R;`).
- `Self` refers to the implementing type; `Self.Assoc` refers to an associated type of `Self`.

```tin
impl[T] Push for VecBuffer[T] {
    type Item = T;
    fun push(c: &!Self, value: T) -> void ! AllocErr {
        return vec.push(c, value);
    }
}
```

- Implementations are nominal: a type satisfies a trait only when an `impl Trait for Type` block exists.
- Generic impls declare type parameters on `impl[T, ...]` (with optional `: Bound` constraints) and bind them in the target type (`VecBuffer[T]`, `Slice[T]`, `Map[K, V]`, `Set[K]`, `Queue[T]`, or any user generic struct).
- Every associated type declared by the trait must be bound (`type Assoc = ConcreteType;`), and every trait function must be implemented with a matching signature (arity, parameter types, return type).

### Generic bounds and associated types

```tin
fun count[I: Iter](it: &!I) -> usize {
    n: usize = 0;
    for true {
        if _v := I.next(it) { n = n + 1; } else { break; }
    }
    return n;
}

fun extend_from[C: Push, I: Iter](dst: &!C, src: &!I) -> void ! AllocErr {
    for true {
        v := I.next(src) or { break; };
        C.push(dst, v)?;
    }
}
```

- A generic function's type parameters may carry one or more trait bounds separated by `+` (`C: Len + Push`).
- Inside a generic function, `C.Assoc` names an associated type of `C` (resolved at monomorphization from the concrete impl of `C`).
- Bounds are checked at every monomorphization site (whether type arguments are explicit or inferred). Unsatisfied bounds fail with `E0529`.

#### Copy

`Copy` is a compiler-provided bound for generic structs, functions, and implementations. A trait can also use it on an associated type, as in `type Item: Copy;`.

```tin
type Pair[T: Copy] struct { left: T; right: T; }

fun duplicate[T: Copy](item: T) -> Pair[T] {
    return Pair[T] { left = item, right = item };
}
```

The compiler determines copyability from the concrete type. Programs cannot declare or implement `Copy`. A linear type is move-only. A non-linear type can also be move-only, such as `Atomic[usize]`. Structs and tagged values can be copied when their fields or payloads permit it and the type has no destructor. Copying a shared reference preserves its referent and lifetime.

`Drop` supplies cleanup for an owner. A handwritten `Drop` makes an ordinary custom type linear. Other linear types require explicit consumption when they lack `Drop`.

### Calling trait operations

Tinfold keeps its free-function call style (avoiding ambiguity with function-pointer struct fields such as `m.hash` and `m.eq`):

- **Type-qualified call:** `C.op(args...)` (inside a generic function where `C` is a bounded type parameter, or on a concrete type `T.op(args...)`).
- **Trait-qualified call:** `Trait.op(args...)` (resolves `Self` from the first argument's type — unwrapping `&`/`&!` — or from an explicit `Trait.op[Self](args...)`, and dispatches statically to the unique `impl Trait for Self`).
- **Generic module wrappers:** a module may export thin generic wrappers such as `pub fun push[C: Push](c: &!C, v: C.Item) -> void ! AllocErr { return C.push(c, v); }`, callable as `col.push(&!v, x)` via call-site type-argument inference.

### Coherence and orphan rule

- **Strict orphan rule (`E0310`):** `impl Trait for Target` must be declared in either the module that declared `Trait` or the module that declared `Target`. Built-in types (`Slice`, `VecBuffer`, primitives) have no user module, so only the module that declared `Trait` may implement `Trait` for them.
- **Global uniqueness (`E0309`):** at most one `impl` for a given `(Trait, TargetHead)` pair may exist across the program.

### Trait dispatch

- All trait dispatch is static and monomorphized at compile time. Each `(impl, type_args, method)` instantiation is lowered into a normal monomorphic `MirFun`.
- `Type.method(...)` considers the traits declared in the calling module and the `pub` traits of the modules it imports, directly or through other modules. Two of them that both provide `method` for `Type` are ambiguous (`E0532`). Traits elsewhere in the program have no effect.
- Concrete layout, linearity (`VecBuffer[T]`), borrows (`&Self`, `&!Self`), and storage tags (`<S>`, `<out>`) are preserved with zero runtime overhead.
- Read-only container traits take `&Self`; allocating mutation traits (`Push`, `Insert`) return `... ! AllocErr`.

### Container iteration

Preloaded `std/iter.tin` defines `Iter`, `Iterable`, and `RefIterable` (`std.Iter`, `std.Iterable`, `std.RefIterable`) and implements `Iterable` and `RefIterable` for `Slice[T]` and `VecBuffer[T]`. Standard containers implement `Iterable` and `RefIterable` directly in their defining modules (`ChunkedBuffer[T]`, `Map[K, V]`, `Set[K]`, `Queue[T]`, `RingBuf[T, CAP]`) and `Iterable` on `DirEntries` / `PathList` (yielding zero-copy borrowed views) without importing `std:col`. `std/col.tin` defines the remaining container traits (`Len`, `Push`, `Insert`, `Contains`, `Index`) and generic algorithms (`len`, `is_empty`, `push`, `insert`, `contains`, `at`, `count`, `extend_from`, `fold`, `each`, `refs`, `to_vec`).

`for x in expr { body }` desugars through `Iterable` / `Iter` (while `for i in a..b { body }` retains range semantics):
- If `expr` (or its dereferenced target, array view, or non-text mutable slice `&!Slice[T]`) implements `Iterable`, the compiler borrows container places without moving or copying, calls `Iterable.iter(&expr)`, loops calling `Iter.next(&!it)` until `none`, and destroys owned iterators on loop exit.
- Otherwise, if `expr` is a direct `Iter` (or `&!Iter`, never `&Iter` or a mutable iterator weakened through a shared or constrained projection), the compiler loops calling `Iter.next(&!it)` directly.
- Otherwise, `E0529` is reported (including for `&str`, `&!str`, and `String<s>`, which require an explicit unit via `str.chars`, `str.bytes`, `str.char_indices`, or `str.lines`). `break`, `continue`, and `defer` work inside `for x in expr` loops just like other loops.

The standard containers' `Iterable` implementations yield values and require copyable items (except `DirEntries` and `PathList`, which yield borrowed views). To borrow elements without copying—including move-only or large items—use zero-import `RefIterable.refs(&container)` (`RefIterable.refs(slice)` for a slice, `RefIterable.refs(arr[..])` for an array; also available as `iter.refs` or `col.refs`). An item can remain live after the iterator goes out of scope if the container borrow still permits it, and cannot survive invalidation of that borrow. [Collection APIs](LANGUAGE.md#container-iteration) · [Borrow lifetimes](MEMORY.md#borrow-lifetimes-and-constraints)

## Standard collections

### Copy bounds

`Map[K: Copy, V]` and `Set[K: Copy]` require copyable keys. Vector, queue, and chunked-buffer element types can be move-only. By-value iteration over standard containers and slices requires `Copy` on the elements it reads. Borrowed traversal and operations that transfer owners, such as `pop` and `take_by`, support move-only elements.

Use `slice.copy(dst, src)` from `std:slice` to copy into an existing mutable slice, or `slice.copy(&!items[offset..], src)` to start at an offset. It copies `src.len` elements without allocating and leaves the rest of the destination unchanged. A shorter destination panics before any write. Use the same call for byte slices.

`vec.extend`, `vec.fill`, `chunked.extend`, `slice.copy`, and `slice.from` copy existing elements. `fmt.push_slice` inherits the requirement through `vec.extend`. `vec.clear` uses the same bound to discard elements in constant time. By-value lookup, indexing, comparison, sorting, and searching helpers require `Copy` when they read existing elements or pass an item to a comparator by value. [Copy and Drop](LANGUAGE.md#copy)

### Destruction

Owned collections with a valid destructor are cleaned up automatically. Use `Drop.drop(owner)` for early destruction. Use `drop_with` to provide explicit element cleanup. Destruction walks initialized slots through a local cursor before freeing backing.

### Recovering insertion

When insertion of a move-only item must preserve the item on allocation failure or duplicate key, use the `*_pending` entry points with a caller-owned `?T` slot (`! AllocErr`). On an allocation error or duplicate, the item remains in the caller's optional; on success, it is moved into the container. Use `recovery.discard_pending` to clean up a manual pending item. Preflight can grow backing storage even when the insert leaves the logical contents unchanged.

- `vec.push_pending` and `chunked.push_pending` borrow a caller-owned `&!?T` and return `void ! AllocErr`.
- `queue.push_front_pending` and `queue.push_back_pending` borrow a caller-owned `&!?T` and return `void ! AllocErr`.
- `map.insert_pending` prepares with a borrowed `&!?MapPair[K, V]` and returns `?MapReplaced[K, V] ! AllocErr` (on replacement it keeps the stored key and returns `MapReplaced[K, V]` with the incoming key and previous value). For maps built with `new_owned`, `map.insert_owned_pending` leaves the pair in the optional on a duplicate or allocation failure. `map.insert_owned` takes a copyable key and requires automatic cleanup for a linear value.
- `set.insert` requires `K: Copy`, so the caller retains the key on allocation failure or duplicate without a pending form.

### Hash maps

`Map[K: Copy, V]` stores keys by value and can own move-only values. A reference key preserves its referent and lifetime, so borrowed text must stay valid for the map's uses. Copy text into an enclosing arena with `slice.from` when the original bytes are too short-lived. See [ownership](MEMORY.md#ownership-and-drop) and [borrow invalidation](MEMORY.md#3-invalidations).

| Operation | Contract |
| --- | --- |
| `map.new[K, V]()`, `map.with_cap[K, V](cap)` | Construct a `Map[K: Copy + Hash + Eq, V]` in the selected scope. Dispatches hashing and equality statically through `Hash` and `Eq`. |
| `insert`, `insert_owned` | `insert` returns the previous value on replacement. `insert_owned` returns the incoming entry on a duplicate or allocation failure. See [recovering insertion](#recovering-insertion) for explicit ownership transfer. |
| `get_in_ref` | Borrow a nested value with two keys. Either missing key returns none. The borrow is tied to the outer map. |
| `get`, `entry_at` | Read by value, requiring `V: Copy`. |
| `get_ref`, `get_mut`, `get_ref_by`, `get_mut_by`, `entry_ref_at` | Borrow a value or entry from the map. A `*_by` query supplies the stored key's hash and an equality callback of type `fun(&K, Q) -> bool`. |
| `remove`, `take_by`, `take_entry_at` | Transfer a value or full entry out of the map. |
| `Drop.drop`, `drop_with` | Destroy live entries with their destructors or transfer them to an explicit cleanup callback. |

Map and set iteration visit live entries in arbitrary table order (not insertion order). Removal marks the slot empty when its 8-slot control group already contains an empty slot, or leaves a tombstone otherwise; tombstones are reused on subsequent inserts and cleared on in-place rehash or growth. The compiler rejects use of a borrow across operations that may move or remove its entry.

Maps and sets use a flat SwissTable-style open-addressed layout with a 7/8 (87.5%) maximum load factor. Control bytes are packed 8 per `usize` word (`0x00`..`0x7f` for the 7-bit `h2 = hash >> 57` tag of an occupied slot, `0x80` for empty, `0xfe` for deleted), and `entries` stores only `{key, value}` (or `{key}` for `Set`) directly at each slot index. Lookups probe 8-slot groups with triangular probing and overflow-free SWAR `h2` matching, touching `entries` only on `h2` matches. When remaining empty-slot budget reaches zero, insertion either rehashes in place (clearing tombstones when live occupancy is below half the maximum load) or doubles the table capacity and rehashes in place. [Map implementation](../std/map.tin)

#### Comparison, ordering, and hash traits

`std:cmp` defines `Eq` (`fun eq(a: Self, b: Self) -> bool`) and `Ord` (`fun less(a: Self, b: Self) -> bool`), and `std:hash` defines `Hash` (`fun hash(v: Self) -> usize`). All integer primitives (`u8`..`u64`, `usize`, `i8`..`i64`, `isize`), `bool`, `char`, `Slice[u8]` (including `&Slice[u8]`), and `&str` implement `Eq` and `Ord`; all unsigned integer primitives (`u8`..`u64`, `usize`), `bool`, `char`, `Slice[u8]`, and `&str` implement `Hash`.

`std:hash` also provides the 64-bit FNV-1a hash (`fnv1a`), the integer finalizer `mix`, and `Hashed[T]` for values with a precomputed hash. Use `of_bytes`, `of_usize`, or `wrap` to construct a hashed value. `Hashed[T]` implements `Hash` (returning the stored hash) and `Eq` (comparing the hash first, then `T.eq`, so collisions still store distinct keys).

```tin
import hash "std:hash"
import map "std:map"

fun counts() {
    m := map.new[hash.Hashed[&Slice[u8]], usize]();
    _previous := map.insert(&!m, hash.of_bytes(b"ready"), 1)!;
}
```

`std:set` (`Set[K: Copy + Hash + Eq]`), `std:sort` (`sort`, `sort_range`, `stable_sort`, `is_sorted` over `[T: Copy + Ord]`), and `std:search` (`lower_bound`, `upper_bound`, `binary_search`, `floor_index` over `[T: Copy + Ord]`) all specialize statically through `Hash`, `Eq`, and `Ord` with zero function-pointer overhead.

### Container construction

`vec.new`, `vec.with_cap`, and `vec.alloc` construct an empty, reserved, or zero-initialized vector in the selected scope. Initialized slots use `none` for optionals, including fields of the active zero-tag variant and the success payload of a result. Allocation rejects types without a valid initial value, including references, functions, non-null handles and enums with no zero variant (E0547). Use `vec.with_cap` and push valid elements, or allocate optional elements. Growth uses the vector's original allocator. It leaves the new spare capacity uninitialized, on the heap and in an arena: a slot is written before it counts as an element. `vec.clear` retains capacity and invalidates element views. Chunked buffers keep existing elements in place when allocating new chunks. Queues use ring buffers.

### Timing with `std:time`

`std:time` wraps `std.process.clock_ms` in typed monotonic measurement helpers: `Instant`, `Duration`, `Timed[T]`, `now`, `since`, `elapsed`, `elapsed_ms`, `from_ms`, `from_secs`, `as_ms`, `as_secs`, and `measure[T](work)`.

`time.unix_now()` gives the time of day as seconds since 1970. Someone can set that clock, so it can jump: use it for dates and expiry, never to measure. `time.date_of(unix)` turns it into a `Date` in UTC, and `time.unix_of(date)` turns a date back, or gives `none` for one that doesn't exist, such as April 31. Dates run from 1970 to 9999.

### Secrets

- **`random.fill(&!bytes)`** in `std:random` fills bytes with random ones from the system that are good enough for keys. After `RandomErr.NoRandomness`, don't use the bytes. In the [sandbox](SANDBOX.md#7-repeatable-runs) they are the same in each run.
- **`mem.wipe(&!bytes)`** in `std:mem` overwrites a key or password with zeros. Unlike an ordinary loop, no optimizer removes it when nothing reads the bytes again. It doesn't reach copies: reserve a vector's full size before a secret goes in, because growing leaves the old bytes behind.

See the standard-library source for the collection and utility APIs: [vectors](../std/vec.tin), [maps](../std/map.tin), [sets](../std/set.tin), [queues](../std/queue.tin), [chunked buffers](../std/chunked.tin), [sorting](../std/sort.tin), [binary search](../std/search.tin), [comparison traits](../std/cmp.tin), [hashing](../std/hash.tin), [characters](../std/char.tin), [strings](../std/str.tin), [timing](../std/time.tin), and [iteration adapters](../std/col.tin).
