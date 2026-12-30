#!/usr/bin/env python3
"""Write evals/mainline/tooling/scale.tin with 2,000 functions and 500 struct types.

A correctness case at scale for the compiler's symbol tables (docs/COMPILER.md#source-layout):
every function, type and field is looked up by name. Run this only to change it.
"""
import os

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "evals", "mainline", "tooling")
TYPES, FUNS = 500, 2000

out = ['import io "std/io"', ""]
for t in range(TYPES):
    out += [f"type Rec{t} struct {{", f"    a{t}: usize;", f"    b{t}: usize;", "}", ""]
for f in range(FUNS):
    t = f % TYPES
    out += [
        f"fun f{f}(x: usize) -> usize {{",
        f"    r := Rec{t} {{",
        f"        a{t} = x,",
        f"        b{t} = {f % 7},",
        "    };",
        f"    return r.a{t} + r.b{t};",
        "}",
        "",
    ]
# Group calls to keep the generated function bodies small.
for g in range(FUNS // 100):
    out += [f"fun group{g}() -> usize {{", "    total: usize = 0;"]
    out += [f"    total = total + f{f}(1);" for f in range(g * 100, g * 100 + 100)]
    out += ["    return total;", "}", ""]
out += ["fun main() {", "    total: usize = 0;"]
out += [f"    total = total + group{g}();" for g in range(FUNS // 100)]
out += [
    "    lo := @cast(u8, total & 0xff);",
    "    hi := @cast(u8, (total >> 8) & 0xff);",
    "    io.print_bytes(&lo);",
    "    io.print_bytes(&hi);",
    "}",
    "",
]
total = sum(1 + f % 7 for f in range(FUNS))
with open(os.path.join(ROOT, "scale.tin"), "w") as fh:
    fh.write("\n".join(out))
with open(os.path.join(ROOT, "scale.expect"), "w") as fh:
    fh.write(f"exit=0\nstdout_hex={total & 0xff:02x} {(total >> 8) & 0xff:02x}\n")
