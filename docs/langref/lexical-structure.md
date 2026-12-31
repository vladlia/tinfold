<a id="lexical-structure"></a>
# Lexical Structure

Tinfold source files are valid UTF-8. The compiler's token table lives in [`compiler/src/tables.tin`](../../compiler/src/tables.tin) and the lexer in [`compiler/src/syntax/lexer.tin`](../../compiler/src/syntax/lexer.tin#sym:lex_source).

<a id="comments"></a>
## Comments

Line comments start with `//` and extend to the end of the line. Block comments `/* ... */` **nest**, so commenting out a region that already contains a block comment works cleanly.

```tin run name=comments_example
import io "std:io"

fun main() {
    // Line comment
    /* Outer block comment
       /* Nested block comment */
       still inside outer comment */
    io.println("comments ok")!;
}
```

```output
comments ok
```

<a id="identifiers-and-keywords"></a>
## Identifiers and Keywords

Identifiers start with an ASCII letter or `_` followed by ASCII letters, digits, or `_`. Keywords are reserved:

| Category | Keywords |
| --- | --- |
| Declarations | `module`, `import`, `alias`, `pub`, `priv`, `type`, `struct`, `enum`, `error`, `trait`, `impl`, `fun`, `const`, `let` |
| Control flow | `if`, `else`, `match`, `for`, `in`, `break`, `continue`, `return`, `defer`, `or`, `is` |
| Scopes & comptime | `with`, `comptime` |
| Literals | `true`, `false`, `none` |

Non-identifier module path segments may be quoted with backticks, as in `` user.`00_empty` ``.

<a id="literals"></a>
## Literals

| Kind | Examples | Type |
| --- | --- | --- |
| Integer | `42`, `1_000`, `0xFF_00`, `0b1010_0101` | [Contextual or suffixed integer](primitives.md#integers) |
| Float | `3.14`, `1.5e-3` | `f64` (or contextual `f32`/`f64`) |
| Character | `'a'`, `'é'`, `'\n'`, `'\u{1F30D}'` | `char` |
| String | `"hello\n"`, `r#"raw "text""#` | `&<static>str` |
| Byte | `b'a'`, `b'\x7f'` | `u8` |
| Byte string | `b"GET \xff"` | `&<static>Slice[u8]` |
| Lexeme literal | `@[a + b]` | `&<static>Slice[meta.Lexeme]` |

Single underscores may separate digits within an integer literal, never immediately after a base prefix (`0x`, `0b`), before a suffix or at the end. Decimal, binary and hexadecimal integers accept the same suffixes, as in `42i`, `0b1010u8` and `0xFF_00u16`. An apostrophe followed by an identifier with no closing apostrophe is a loop label (`'outer:`).

```tin run name=literals_demo
import io "std:io"

fun main() {
    dec: usize = 1_000;
    hex: u16 = 0x00_FF;
    bin: u8 = 0b1010_0101;
    byte: u8 = b'A';
    io.printf("{} {} {} {}\n", [dec, hex, bin, byte])!;
}
```

```output
1000 255 165 65
```
