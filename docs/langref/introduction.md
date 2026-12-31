<a id="introduction"></a>
# Introduction

A Tinfold program starts at `fun main()` in an entry `.tin` file. Top-level declarations are ordered freely; imports bind module namespaces explicitly.

<a id="hello-world"></a>
## Hello World

```tin run name=hello_world
import io "std:io"

fun main() {
    io.println("Hello, Tinfold!")!;
}
```

```output
Hello, Tinfold!
```

`io.println` writes a UTF-8 `&str` followed by a newline to standard output and returns `void ! IoErr`. The postfix `!` unwraps the result, panicking if the write fails. See [Optionals and Errors](optionals-and-errors.md#optionals-and-errors) and [`std.io.println`](../../lib/std/io.tin#sym:println).

<a id="toolchain-commands"></a>
## Toolchain Commands

| Command | Purpose |
| --- | --- |
| `tinfold run <file.tin>` | Compile and execute a program. |
| `tinfold build [-o <out>] [--release] <file.tin>` | Compile a standalone native executable. |
| `tinfold check <file.tin>` | Parse, typecheck, and borrow-check without emitting a binary. |
| `tinfold fmt [--check] <file.tin>` | Format source code in canonical Tinfold style. |
| `tinfold lint <file.tin>` | Run static lint checks over source files. |

Formatted output uses `std:fmt` (also wrapped by `io.printf`):

```tin run name=formatted_intro
import io "std:io"

fun main() {
    version: usize = 1;
    io.printf("tinfold {}\n", [version])!;
}
```

```output
tinfold 1
```
