"""Prints the optional eval suites that a change touches.

`bootstrap` and `mainline` always run. Optional suites listed in evals/suites.txt
run only when a change since the merge base with origin/main (including
uncommitted and untracked files) touches the suite or one of its trigger
patterns. Without a base, every suite is selected.
TINFOLD_EVAL_SUITES=all (or legacy TINFOLD_EVAL_LIBRARIES=all) selects all
optional suites, =none selects none, and a comma-separated list selects those
named suites from evals/suites.txt.
"""

from fnmatch import fnmatchcase
from pathlib import Path
import os
import subprocess
import sys

SUITES_FILE = "evals/suites.txt"
# Files that decide what runs or how. A change to one selects every suite.
SHARED = (SUITES_FILE, "scripts/select-suites.py", "eval-runner/*", "tools/runner/*")


def read_suites(text, sources=None):
    suites = {}
    for line in text.splitlines():
        if line.strip() and not line.startswith("#"):
            suite, patterns = line.split(":", 1)
            suite = suite.strip()
            suites[suite] = [f"evals/{suite}/*", *(sources or eval_sources)(suite), *patterns.split()]
    return suites


def eval_sources(suite):
    """Returns sources outside evals/<suite> that its evals name with file=."""
    sources = set()
    suite_dir = Path("evals", suite)
    if not suite_dir.is_dir():
        return []
    for expectation in suite_dir.rglob("*.expect"):
        for line in expectation.read_text().splitlines():
            if line.startswith("file="):
                sources.add(os.path.normpath(f"evals/{suite}/{line.removeprefix('file=')}"))
    return sorted(sources)


def selected(suites, changed):
    def touches(patterns):
        return any(fnmatchcase(path, pattern) for path in changed for pattern in patterns)

    if touches(SHARED):
        return list(suites)
    return [suite for suite, patterns in suites.items() if touches(patterns)]


def git(*args):
    result = subprocess.run(["git", *args], capture_output=True, text=True)
    return result.stdout if result.returncode == 0 else None


def changed_files():
    base = git("merge-base", "HEAD", "origin/main")
    if base is None:
        return None
    tracked = git("diff", "--name-only", "--no-renames", "-z", base.strip())
    untracked = git("ls-files", "--others", "--exclude-standard", "-z")
    if tracked is None or untracked is None:
        return None
    return [path for path in (tracked + untracked).split("\0") if path]


def main():
    suites = read_suites(Path(SUITES_FILE).read_text())
    choice = os.environ.get("TINFOLD_EVAL_SUITES", os.environ.get("TINFOLD_EVAL_LIBRARIES", "changed"))
    if choice == "none":
        return
    if choice == "all":
        print(" ".join(suites))
        return
    if choice == "changed":
        changed = changed_files()
        if changed is None:
            print("no merge base with origin/main; running every optional suite", file=sys.stderr)
            print(" ".join(suites))
            return
        print(" ".join(selected(suites, changed)))
        return
    explicit = choice.split(",")
    unknown = [name for name in explicit if name not in suites]
    if not choice or unknown:
        sys.exit(f"TINFOLD_EVAL_SUITES must be changed, all, none, or suites from {SUITES_FILE}, not {choice!r}")
    picked = [name for name in suites if name in explicit]
    print(" ".join(picked))


if __name__ == "__main__":
    main()
