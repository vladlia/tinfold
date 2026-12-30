#!/usr/bin/env python3
"""Exercise format writes only on temporary copies of repository sources."""

from hashlib import sha256
from pathlib import Path
import os
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parent.parent
SUITE = REPO / "evals/mainline"


def check(cond, msg=""):
    if not cond:
        raise AssertionError(msg)


def file_sha256(path: Path) -> str:
    return sha256(path.read_bytes()).hexdigest()


def invoke(compiler, cwd, *args, status=0, stderr=b""):
    result = subprocess.run(
        [compiler, "fmt", *args], cwd=cwd, capture_output=True, check=False
    )
    check(result.returncode == status, (args, result.returncode, result.stderr))
    check(not result.stdout, result.stdout)
    check(result.stderr == stderr, (args, result.stderr))


def check_writes(compiler, scratch):
    expected = (SUITE / "tooling/fmt_canonical.tin").read_bytes()
    unformatted = (SUITE / "support/fmt_unformatted.tin").read_bytes().replace(b"\n", b"\r\n")
    source = scratch / "-input.tin"
    source.write_bytes(unformatted)
    source.chmod(0o640)
    link = scratch / "link.tin"
    link.symlink_to(source.name)
    empty = scratch / "empty.tin"
    empty.write_bytes(b"\t \r\n")
    invoke(compiler, scratch, "--check", "--", source.name, status=1,
           stderr=b"error[E0814]: `-input.tin` needs formatting\n")
    check(source.read_bytes() == unformatted)
    invoke(compiler, scratch, link.name, empty.name)
    check(link.is_symlink())
    check(source.read_bytes() == expected)
    check(source.stat().st_mode & 0o777 == 0o640)
    check(empty.read_bytes() == b"")
    unchanged = source.stat()
    invoke(compiler, scratch, "--", source.name, empty.name)
    current = source.stat()
    check(source.read_bytes() == expected)
    check((unchanged.st_ino, unchanged.st_mtime_ns) == (current.st_ino, current.st_mtime_ns))

    invalid = scratch / "invalid.tin"
    invalid_bytes = (SUITE / "tooling/diag_fmt_parse.tin").read_bytes()
    invalid.write_bytes(invalid_bytes)
    empty.write_bytes(b" ")
    invoke(
        compiler, scratch, invalid.name, "missing.tin", empty.name, status=2,
        stderr=(b"error[E0201]: expected an expression, found `}` at invalid.tin:1:21\n"
                b" 1 | fun main() { return }\n"
                b"   |                     ^\n"
                b"error[E0902]: could not read `missing.tin`\n"),
    )
    check(invalid.read_bytes() == invalid_bytes)
    check(empty.read_bytes() == b"")
    check(not list(scratch.glob(".tinfold-fmt-*")))


def check_width(compiler, scratch):
    name = b"a" * 108
    path = scratch / "width.tin"
    path.write_bytes(b"fun main() {x:=f(" + name + b");}")
    expected = b"fun main() {\n    x := f(\n        " + name + b"\n    );\n}\n"
    invoke(compiler, scratch, path.name)
    check(path.read_bytes() == expected)
    invoke(compiler, scratch, "--check", path.name)


def check_lexemes(compiler, scratch):
    path = scratch / "lexemes.tin"
    literal = b'@[-5  - 5/*gap*/a+b // ]\r\n\t @["]"]   ]'
    path.write_bytes(b"fun main(){x:=" + literal + b"[0].text;y:=count   " + literal
                     + b"!;z:=dsl.parse[usize](x)   @[a  b]?;}")
    expected = (b"fun main() {\n    x := " + literal + b"[0].text;\n    y := count " + literal
                + b"!;\n    z := dsl.parse[usize](x) @[a  b]?;\n}\n")
    invoke(compiler, scratch, path.name)
    check(path.read_bytes() == expected, path.read_bytes())
    invoke(compiler, scratch, "--check", path.name)


def check_prefix_loans(compiler, scratch):
    path = scratch / "loans.tin"
    long_name = b"a" * 105
    path.write_bytes(
        b"fun f<owner, a, b>(x: & < owner > Index<a,b>, y: &<owner> ?usize) -> ? & <owner> Slice[u8] {\n"
        b"    return none;\n"
        b"}\n"
        b"fun g() -> &! <out> Point ! AllocErr {\n"
        b"    return arena.box(Point { x = 1 });\n"
        b"}\n"
        b"fun h<owner>(x: &<owner> /* keep */ usize, p: &<owner> .pkg.T, q: &<owner> (T)) -> &<owner> usize {\n"
        b"    return x;\n"
        b"}\n"
        b"fun nested<a, b>(x: &<a> &<b> usize, y: & &usize) {}\n"
        b"fun long_sig<owner>(" + long_name + b": &<owner> usize) -> &<owner> usize {\n"
        b"    return " + long_name + b";\n"
        b"}\n"
    )
    expected = (
        b"fun f<owner, a, b>(x: &<owner>Index<a, b>, y: &<owner>?usize) -> ?&<owner>Slice[u8] {\n"
        b"    return none;\n"
        b"}\n\n"
        b"fun g() -> &!<out>Point ! AllocErr {\n"
        b"    return arena.box(\n"
        b"        Point {\n"
        b"            x = 1,\n"
        b"        }\n"
        b"    );\n"
        b"}\n\n"
        b"fun h<owner>(x: &<owner> /* keep */ usize, p: &<owner>.pkg.T, q: &<owner>(T)) -> &<owner>usize {\n"
        b"    return x;\n"
        b"}\n\n"
        b"fun nested<a, b>(x: &<a>&<b>usize, y: & &usize) {}\n\n"
        b"fun long_sig<owner>(\n"
        b"    " + long_name + b": &<owner>usize\n"
        b") -> &<owner>usize {\n"
        b"    return " + long_name + b";\n"
        b"}\n"
    )
    invoke(compiler, scratch, path.name)
    check(path.read_bytes() == expected, path.read_bytes())
    invoke(compiler, scratch, "--check", path.name)


def check_parallel_assignment(compiler, scratch):
    path = scratch / "parallel.tin"
    long_name = b"a" * 100
    path.write_bytes(
        b"fun swap(b: &!Slice[u8], l: usize, r: usize) {\n"
        b"b[l],\nb[r]=b[r],\nb[l];\n"
        b"l,r=r,l;\n"
        b"if l<r{p.x,p.y,b[f(l,r)]=1,2,3;}\n"
        b"l,r=f(" + long_name + b",second_argument),Pair{x=1,y=2};\n"
        b"}\n"
    )
    expected = (
        b"fun swap(b: &!Slice[u8], l: usize, r: usize) {\n"
        b"    b[l], b[r] = b[r], b[l];\n"
        b"    l, r = r, l;\n"
        b"    if l < r {\n"
        b"        p.x, p.y, b[f(l, r)] = 1, 2, 3;\n"
        b"    }\n"
        b"    l, r = f(\n"
        b"        " + long_name + b",\n"
        b"        second_argument\n"
        b"    ), Pair {\n"
        b"        x = 1,\n"
        b"        y = 2,\n"
        b"    };\n"
        b"}\n"
    )
    invoke(compiler, scratch, path.name)
    check(path.read_bytes() == expected, path.read_bytes())
    invoke(compiler, scratch, "--check", path.name)


def check_corpus(compiler, scratch, cache_path=None):
    header = f"{file_sha256(compiler)} {file_sha256(Path(__file__).resolve())}"
    cached = {}
    if cache_path and cache_path.is_file():
        try:
            lines = cache_path.read_text().splitlines()
            if lines and lines[0] == header:
                for line in lines[1:]:
                    if " " in line:
                        dig, rel = line.split(" ", 1)
                        cached[rel] = dig
        except (OSError, UnicodeDecodeError):
            cached = {}

    all_sources = []
    to_check = []
    new_digests = {}
    for root in ("compiler/src", "lib/std", "libs", "examples"):
        for source in sorted((REPO / root).rglob("*.tin")):
            rel = os.fspath(source.relative_to(REPO))
            raw = source.read_bytes()
            dig = sha256(raw).hexdigest()
            all_sources.append(rel)
            new_digests[rel] = dig
            if cached.get(rel) != dig:
                target = scratch / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(raw)
                to_check.append(rel)

    if to_check:
        invoke(compiler, scratch, *to_check)
        before = [(scratch / path).read_bytes() for path in to_check]
        invoke(compiler, scratch, "--check", *to_check)
        invoke(compiler, scratch, *to_check)
        check(before == [(scratch / path).read_bytes() for path in to_check], "formatter not idempotent")

    if cache_path and (to_check or not cache_path.is_file()):
        cache_path.parent.mkdir(parents=True, exist_ok=True)
        tmp = cache_path.parent / f".{cache_path.name}.{os.getpid()}.tmp"
        body = [header, *(f"{new_digests[rel]} {rel}" for rel in all_sources)]
        tmp.write_text("\n".join(body) + "\n")
        os.replace(tmp, cache_path)

    reused = len(all_sources) - len(to_check)
    print(f"formatter rewrites and idempotence passed ({len(all_sources)} corpus files, {reused} unchanged)")


def check_unused_imports(compiler, scratch):
    path = scratch / "unused_imports.tin"
    path.write_bytes(
        b'import io "std/io"\n'
        b'import "std/num.tin"\n'
        b'import keep_canon "std/vec"\n'
        b'import keep_alias "std/bytes"\n'
        b'import keep_test "std/fmt"\n'
        b'import comment_me "std/io" // keep this note\n'
        b'import _drop "std/drop"\n'
        b'// lint-allow: unused-import\n'
        b'import keep_allow "std/str"\n\n'
        b'pub alias user.eq = keep_alias.same\n\n'
        b'@test\n'
        b'fun test_only() {\n'
        b'    _s := keep_test.format_string("{}", [1]);\n'
        b'}\n\n'
        b'fun main() {\n'
        b'    _v := std.vec.new[u8]();\n'
        b'}\n'
    )
    expected = (
        b'import keep_canon "std/vec"\n'
        b'import keep_alias "std/bytes"\n'
        b'import keep_test "std/fmt"\n'
        b'// keep this note\n'
        b'import _drop "std/drop"\n'
        b'// lint-allow: unused-import\n'
        b'import keep_allow "std/str"\n\n'
        b'pub alias user.eq = keep_alias.same\n\n'
        b'@test\n'
        b'fun test_only() {\n'
        b'    _s := keep_test.format_string("{}", [1]);\n'
        b'}\n\n'
        b'fun main() {\n'
        b'    _v := std.vec.new[u8]();\n'
        b'}\n'
    )
    invoke(compiler, scratch, "--check", path.name, status=1,
           stderr=b"error[E0814]: `unused_imports.tin` needs formatting\n")
    invoke(compiler, scratch, path.name)
    check(path.read_bytes() == expected, path.read_bytes())
    invoke(compiler, scratch, "--check", path.name)

    # More than 64 unused imports must all be removed in one pass (no truncation).
    many = scratch / "many_unused.tin"
    many.write_bytes(
        b"".join(f'import u{i} "std/io"\n'.encode() for i in range(70)) + b"\nfun main() {}\n"
    )
    invoke(compiler, scratch, many.name)
    check(many.read_bytes() == b"fun main() {}\n", many.read_bytes())
    invoke(compiler, scratch, "--check", many.name)


if __name__ == "__main__":
    compiler = Path(sys.argv[1]).resolve()
    args = sys.argv[2:]
    do_corpus = "--corpus" in args
    cache_path = None
    if "--cache" in args:
        idx = args.index("--cache")
        if idx + 1 >= len(args):
            sys.exit("fmt-evals.py: --cache requires a path")
        cache_path = Path(args[idx + 1]).resolve()
    with tempfile.TemporaryDirectory(prefix="tinfold-fmt-evals-") as path:
        scratch = Path(path)
        check_writes(compiler, scratch)
        check_width(compiler, scratch)
        check_lexemes(compiler, scratch)
        check_prefix_loans(compiler, scratch)
        check_parallel_assignment(compiler, scratch)
        check_unused_imports(compiler, scratch)
        if do_corpus:
            check_corpus(compiler, scratch, cache_path)
