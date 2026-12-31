<a id="grammar-and-diagnostics"></a>
# Grammar, Build Targets, and Diagnostics

<a id="grammar-summary"></a>
## Concise Grammar Summary

```tin syntax name=grammar_summary
// File structure
module <name>
import [alias] "[<namespace>:]<path>"
[pub] alias parent.<Name> = <target>

// Declarations
[pub] const <NAME>: <Type> = <const_expr>;
[@c_layout] [pub] type <Name>[<T: Bound>][<s, ...>] struct { [priv] <field>: <Type>; ... }
[pub] type <Name>[<T>][enum[<Tag>]] { <Unit>; <Payload>: <Type>; <Inline> { ... } }
[pub] type <Name> error { <Variant>; ... }
[pub] type <Name> trait { type <Assoc>[: <Bound>]; fun <op>(...) -> <R>; }
impl[<T>][<s>] <Trait> for <Target> { ... }
[@inline|@cold|@internal] [pub] fun <name>[<T>]<s, ...>(<params>) -> <R> [! <Err>] { ... }
```

<a id="build-modes-and-targets"></a>
## Build Modes and Targets

| Target | Link contract | Debug info |
| --- | --- | --- |
| `macos-arm64` | `libSystem` (plus Metal/Foundation/libc++ only when native tensor backend is enabled) | DWARF 4 (`<bin>.dSYM` on `build`; `N_OSO` `.o` on `run`) |
| `linux-x64` | `glibc` (`libm`, `libdl`, `libgcc_s`) | DWARF 4 in ELF |

Emitted LLVM IR is byte-identical across both targets. Safety checks remain active in `--release` builds (integer overflow checks may be disabled explicitly with `--no-overflow-checks`). See [Compiler](../COMPILER.md) and [Linux x86_64 target](../LINUX-X64.md).

<a id="diagnostics-families"></a>
## Diagnostic Code Families and Exit Codes

| Exit code | Meaning |
| --- | --- |
| `0` | Success |
| `1` | Rejected source (compile-time diagnostic) |
| `2` | Driver, host, or internal error |
| `3` | Unrecovered runtime panic |

| Family | Domain |
| --- | --- |
| `E01xx` | Lexical errors (invalid UTF-8, literals, escapes) |
| `E02xx` | Parse errors and declaration tag errors |
| `E03xx` | Module, import, visibility, alias, and trait coherence errors |
| `E04xx` | Ownership, move, borrow, storage scope, closure capture, and `@internal` errors |
| `E05xx` | Type checking, inference, pattern, trait bound, and operator errors |
| `E06xx` | Runtime panics (overflow, division by zero, bounds, UTF-8 slice, explicit `@panic`) |
| `E07xx` | Comptime evaluation, budgets, reflection, and lexeme diagnostics |
| `E08xx` | Static lint diagnostics (e.g. `E0816` large copy warning) |

See [Diagnostics](../DIAGNOSTICS.md) for the complete catalog and rendering rules.
