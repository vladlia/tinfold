#!/usr/bin/env python3
"""Test `--prove-checks` with random programs (compiler/src/mir/prove.tin).

Each program has many small functions that index, slice, count, cast, call and
write through references. It runs each of them with several arguments, in a
worker, so that one panic doesn't hide the next. A build without proofs, one
that removes the proved checks and one that audits them must print the same
results and the same panics. The checker must accept every proof that the search
finds.

Usage: random-proofs.py <compiler> [--programs <n>] [--seed <n>] [--jobs <n>] [--keep <directory>]

`--keep` saves the programs that fail.
"""
import argparse
import random
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

FUNCTIONS = 40
MODES = {"plain": ["--prove-checks=off"], "remove": ["--prove-checks=remove"], "audit": ["--prove-checks=audit"]}
WORDS = ["a", "b", "c", "p.at", "p.n"]
BIG = 18446744073709551615
U32_MAX = (1 << 32) - 1
ARGUMENTS = [(0, 0), (1, 3), (3, 1), (4, 2), (2, 5), (0, BIG), (BIG, 1),
             (U32_MAX, U32_MAX), (U32_MAX + 1, U32_MAX + 1), (BIG, 2)]

PRELUDE = """import io "std/io"
import mem "std/mem"
import vec "std/vec"
import worker "std/worker"

type Pair struct {
    at: usize;
    n: usize;
    ok: bool;
}

type Input struct {
    f: usize;
    n: usize;
    m: usize;
}

fun shrink(v: &!VecBuffer[usize]) {
    _x := vec.pop[usize](v);
}

fun bump(p: &!Pair, by: usize) {
    p.at = p.at + by;
}

fun decide(p: &!Pair, ok: bool) {
    p.ok = ok;
}

fun set(x: &!usize, y: usize) {
    _old := mem.replace[usize](x, y);
}

fun size(v: &VecBuffer[usize]) -> usize {
    return v.len;
}

fun put_dec(value: usize) {
    if value >= 10 {
        put_dec(value / 10);
    }
    digit := @cast(u8, value % 10) + b'0';
    io.print_bytes(&digit);
}
"""


class Function:
    """Writes one random function."""

    def __init__(self, rng, name):
        self.rng = rng
        self.name = name
        self.lines = []

    def word(self):
        return self.rng.choice(WORDS)

    def small(self):
        return self.rng.choice([0, 1, 1, 1, 2, 3, 4])

    def length(self):
        return self.rng.choice(["s.len", "s.len", "v.len", "v.len", "size(v)"])

    def operand(self):
        return self.rng.choice([self.word, self.length, lambda: str(self.small())])()

    def test(self):
        left = self.word()
        op = self.rng.choice(["<", "<", "<", "<=", ">", ">=", "==", "!="])
        return f"{left} {op} {self.operand()}"

    def condition(self):
        kind = self.rng.random()
        if kind < 0.15:
            return self.rng.choice(["yes", "p.ok", "!yes", "!p.ok"])
        if kind < 0.65:
            return self.test()
        joined = f"{self.test()} {self.rng.choice(['&&', '&&', '||'])} {self.test()}"
        return joined if kind < 0.9 else f"!({joined})"

    def condition_at_start(self):
        return self.rng.choice(["true", "false", "a != 0", "a < s.len", "b < v.len", "a <= b"])

    def value(self):
        word, op = self.word(), self.rng.choice(["+", "+", "-", "-", "*", "/", "%", "&", ">>"])
        right = self.rng.choice([str(self.small()), str(self.small()), self.operand()])
        return self.rng.choice([word, self.operand(), f"{word} {op} {right}", f"{self.length()} - {self.small()}"])

    def simple(self):
        a, b = self.word(), self.word()
        return self.rng.choice(
            [
                f"{a} = {self.value()};",
                f"{a} = {self.value()};",
                f"{a} = {self.value()};",
                f"sum = sum ^ s[{a}];",
                f"sum = sum ^ s[{a}];",
                f"sum = sum ^ v[{a}];",
                f"sum = sum ^ v[{a}];",
                f"v[{a}] = {b};",
                f"{a} = v[{b}];",
                f"s = s[{a}..{self.rng.choice([b, 's.len'])}];",
                f"s = s[{self.small()}..s.len];",
                f"sum = sum ^ @cast(usize, @cast(u8, {a}));",
                "shrink(v);",
                f"vec.push[usize](v, {a})!;",
                f"bump(&!p, {self.small()});",
                f"set(&!a, {b});",
                f"yes = {self.condition()};",
                f"p.ok = {self.condition()};",
                "yes = p.ok;",
                f"decide(&!p, {self.condition()});",
            ]
        )

    def guard(self, indent):
        """Names a condition, may disturb it, and then relies on it."""
        pad, word, items = "    " * indent, self.word(), self.rng.choice(["s", "v"])
        test, use = self.rng.choice(
            [
                (f"{word} < {items}.len", f"sum = sum ^ {items}[{word}];"),
                (f"{word} != 0", f"sum = sum ^ (100 / {word});"),
                (f"{word} <= {items}.len", f"sum = sum ^ ({items}.len - {word});"),
            ]
        )
        name = self.rng.choice(["yes", "p.ok"])
        self.lines.append(f"{pad}{name} = {test};")
        if self.rng.random() < 0.6:
            self.lines.append(pad + self.rng.choice([self.simple(), f"decide(&!p, {self.condition()});", "decide(&!p, true);"]))
        if self.rng.random() < 0.5:
            self.lines.append(f"{pad}yes = {name};")
            name = "yes"
        self.lines += [f"{pad}if {name} {{", f"{pad}    {use}", f"{pad}}}"]

    def bounded_arithmetic(self, indent):
        """Force two operand proofs, sometimes invalidating one before the use."""
        pad = "    " * indent
        left, right = self.word(), self.word()
        limit = self.rng.choice([255, 32767, U32_MAX, U32_MAX + 1])
        self.lines.append(f"{pad}if {left} <= {limit} && {right} <= {limit} {{")
        if self.rng.random() < 0.5:
            self.lines.append(f"{pad}    set(&!{right}, {self.rng.choice([BIG, 'a', 'b'])});")
        expr = self.rng.choice([f"{left} * {right}", f"{left} + {right}",
                                f"({left} + {right}) * ({right} + 1)"])
        self.lines.extend([f"{pad}    sum = sum ^ ({expr});", f"{pad}}}"])

    def loop(self, indent, depth):
        pad = "    " * indent
        word = self.word()
        self.lines.append(f"{pad}for {self.rng.choice([self.condition(), f'{word} < {self.length()}', f'{word} > 0'])} {{")
        self.lines += [f"{pad}    if fuel == 0 {{", f"{pad}        return sum;", f"{pad}    }}", f"{pad}    fuel = fuel - 1;"]
        self.block(indent + 1, depth + 1)
        self.lines += [f"{pad}    {word} = {word} {self.rng.choice(['+', '+', '-'])} 1;", f"{pad}}}"]

    def branch(self, indent, depth):
        pad = "    " * indent
        self.lines.append(f"{pad}if {self.condition()} {{")
        self.block(indent + 1, depth + 1)
        if self.rng.random() < 0.3:
            self.lines.append(f"{pad}    return sum;")
        elif self.rng.random() < 0.4:
            self.lines.append(f"{pad}}} else {{")
            self.block(indent + 1, depth + 1)
        self.lines.append(f"{pad}}}")

    def block(self, indent, depth):
        for _ in range(self.rng.randint(1, 4 if depth else 7)):
            kind = self.rng.random()
            if depth < 3 and kind < 0.2:
                self.loop(indent, depth)
            elif depth < 3 and kind < 0.45:
                self.branch(indent, depth)
            elif kind < 0.6:
                self.guard(indent)
            elif kind < 0.7:
                self.bounded_arithmetic(indent)
            else:
                self.lines.append("    " * indent + self.simple())

    def text(self):
        self.block(1, 0)
        head = [
            f"fun {self.name}(s: &Slice[usize], v: &!VecBuffer[usize], a: usize, b: usize) -> usize {{",
            f"    c: usize = {self.small()};",
            f"    p := Pair {{ at = {self.rng.choice(['a', 'b', '0'])}, n = {self.rng.choice(['a', 'b', 's.len'])}, ok = {self.condition_at_start()} }};",
            f"    yes := {self.condition_at_start()};",
            "    sum: usize = 0;",
            "    fuel: usize = 20;",
        ]
        return "\n".join(head + self.lines + ["    return sum ^ a ^ b ^ c ^ p.at ^ p.n;", "}", ""])


def program(seed):
    rng = random.Random(seed)
    parts = [PRELUDE]
    parts += [Function(rng, f"f{i}").text() for i in range(FUNCTIONS)]
    parts.append("fun call(x: Input) -> usize {")
    parts.append("    v := vec.new[usize]();\n    w := vec.new[usize]();")
    parts.append("    for i in 0..4 {\n        vec.push[usize](&!v, i)!;\n        vec.push[usize](&!w, 3 - i)!;\n    }")
    parts += [f"    if x.f == {i} {{\n        return f{i}(&w, &!v, x.n, x.m);\n    }}" for i in range(FUNCTIONS)]
    parts.append("    return 0;\n}\n")
    parts.append("fun try(f: usize, n: usize, m: usize) {")
    parts.append('    site := PanicSite { file = b"", line = 0, column = 0 };')
    parts.append("    r := worker.run[Input, usize](Input { f, n, m }, &!site, call) or (_p) {")
    parts.append('        io.println("panic")!;\n        return;\n    };\n    put_dec(r);\n    io.println("")!;\n}\n')
    calls = "".join(f"        try(f, {n}, {m});\n" for n, m in ARGUMENTS)
    parts.append(f"fun main() {{\n    for f in 0..{FUNCTIONS} {{\n{calls}    }}\n}}\n")
    return "\n".join(parts)


def observe(compiler, source, name, flags):
    """What one build prints: its results, its panics, and how it ends."""
    exe = source.with_name(name)
    build = [compiler, "build", "--release", "--verbose", *flags, "-o", exe, source]
    built = subprocess.run(build, capture_output=True, text=True)
    if built.returncode != 0:
        return "doesn't build:\n" + built.stderr[:2000], 0
    if refused := re.search(r"rejected \d+ proofs", built.stderr):
        return "the search and the checker disagree: " + refused.group(0), 0
    try:
        ran = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return "the program ran for a minute without ending", 0
    errors = [line for line in ran.stderr.splitlines() if line.startswith(("error", "compiler bug"))]
    proved = re.search(r"proved (\d+) checks", built.stderr)
    return (ran.returncode, ran.stdout, errors), int(proved.group(1)) if proved else 0


def explain(seen):
    """The first difference from the plain build, or None."""
    plain = seen["plain"][0]
    if isinstance(plain, str):
        return "plain: " + plain
    code, printed, _ = plain
    if code != 0 or len(printed.splitlines()) != FUNCTIONS * len(ARGUMENTS):
        return f"the plain program ended early, with status {code}"
    for name, (result, _) in seen.items():
        if isinstance(result, str):
            return f"{name}: {result}"
        if result[2] and result[2][-1].startswith("compiler bug"):
            return f"{name}: a proof is wrong: {result[2][-2]}"
        if result != plain:
            return f"{name} gives a different result"
    return None


def run(compiler, seed, keep):
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "random.tin"
        source.write_text(program(seed))
        seen = {name: observe(compiler, source, name, flags) for name, flags in MODES.items()}
        problem = explain(seen)
        if problem and keep:
            keep.mkdir(parents=True, exist_ok=True)
            (keep / f"random-{seed}.tin").write_text(source.read_text())
        plain = seen["plain"][0]
        results = plain[1].splitlines() if not isinstance(plain, str) else []
        return seed, problem, seen["remove"][1], results


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--programs", type=int, default=40)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--keep", type=Path)
    options = parser.parse_args()
    compiler = options.compiler.resolve()
    seeds = range(options.seed, options.seed + options.programs)
    failed = proved = calls = panics = 0
    with ThreadPoolExecutor(options.jobs) as pool:
        for seed, problem, count, results in pool.map(lambda seed: run(compiler, seed, options.keep), seeds):
            proved += count
            calls += len(results)
            panics += results.count("panic")
            if problem:
                failed += 1
                print(f"FAIL seed {seed}: {problem}", flush=True)
    print(f"{options.programs - failed}/{options.programs} programs agree: {proved} checks proved, {calls} calls, {panics} panics")
    if proved == 0:
        print("no check was proved, so this tested nothing")
    return 1 if failed or proved == 0 else 0


if __name__ == "__main__":
    sys.exit(main())
