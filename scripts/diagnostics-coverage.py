"""Check the diagnostics catalog against its evals and the compiler's codes."""

from collections import defaultdict
from pathlib import Path
import re
import sys

REPO = Path(__file__).resolve().parent.parent
SUITES = (REPO / "evals/mainline", REPO / "evals/ml", REPO / "evals/data")
GROUPS = "lex|parse|decl|enum|names|types|panic|lint|fmt|driver|render|closures|ast|flow|tensor"
SOURCE = re.compile(r"^\s*file\s*=\s*\S", re.M)
EXACT = re.compile(r"^\s*stderr(\s*<<|_hex\s*=)", re.M)
# A stack trace has variable parts, so its case may match fragments.
FRAGMENTS = re.compile(r"^\s*stderr(\s*<<|(_hex|_contains)\s*=)", re.M)


def fixtures():
    found = defaultdict(list)
    for suite in SUITES:
        if not suite.is_dir():
            continue
        for path in sorted(suite.rglob("diag_*.expect")):
            if "support" not in path.relative_to(suite).parts[:-1]:
                found[path.name].append(path)
    return found


def check_case(case, found):
    name = f"diag_{case.replace('/', '_')}.expect"
    if name not in found:
        yield f"missing case {case} ({name})"
        return
    path = found[name][0]
    text = path.read_text()
    if not path.with_suffix(".tin").is_file() and not SOURCE.search(text):
        yield f"missing source or file= override for {case}"
    if case.startswith("panic/stack_"):
        if not FRAGMENTS.search(text):
            yield f"missing stderr expectation for {case}"
    elif not EXACT.search(text):
        yield f"missing exact stderr expectation for {case}"


def problems():
    doc = (REPO / "docs/DIAGNOSTICS.md").read_text()
    found = fixtures()
    for name, paths in found.items():
        if len(paths) > 1:
            yield f"duplicate diagnostic case name: {name}"
    for case in sorted(set(re.findall(rf"`((?:{GROUPS})/[a-z0-9_]+)`", doc))):
        yield from check_case(case, found)
    codes = set()
    for path in (REPO / "compiler/src").rglob("*"):
        if path.is_file():
            codes.update(re.findall(rb'"(E[0-9]{4})"', path.read_bytes()))
    for code in sorted(codes):
        if f"| {code.decode()} |" not in doc:
            yield f"code {code.decode()} is used in compiler/src but not documented"


def main():
    found = list(problems())
    for problem in found:
        print(problem)
    if found:
        sys.exit(1)
    print("diagnostics coverage ok")


if __name__ == "__main__":
    main()
