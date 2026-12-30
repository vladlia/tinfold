#!/usr/bin/env python3
"""Prints 1 if compiler, runtime, seed, or compiler-imported stdlib inputs changed
since the merge base with origin/main (including uncommitted and untracked files),
else 0. Fails closed to 1 if git history or dependency discovery is unavailable.
"""

import importlib.util
from pathlib import Path
import subprocess
import sys

ALWAYS_PREFIXES = ("compiler/src/", "lib/runtime/", "bootstrap/")
ALWAYS_FILES = ("tinfold.json", "scripts/clang-debug-compiler.sh")


def git(*args: str) -> str | None:
    res = subprocess.run(["git", *args], capture_output=True, text=True)
    return res.stdout if res.returncode == 0 else None


def changed_files() -> list[str] | None:
    base = git("merge-base", "HEAD", "origin/main")
    if base is None:
        return None
    tracked = git("diff", "--name-only", "--no-renames", "-z", base.strip())
    untracked = git("ls-files", "--others", "--exclude-standard", "-z")
    if tracked is None or untracked is None:
        return None
    return [p for p in (tracked + untracked).split("\0") if p]


def compiler_closure(repo: Path) -> tuple[set[str], bool]:
    spec = importlib.util.spec_from_file_location("module_deps", repo / "scripts/module-deps.py")
    if spec is None or spec.loader is None:
        return set(), True
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    files, fallback = mod.discover(repo / "lib", [], [repo / "compiler/src"], [])
    rel: set[str] = set()
    for f in files:
        try:
            rel.add(f.resolve().relative_to(repo.resolve()).as_posix())
        except ValueError:
            return set(), True
    return rel, fallback


def main() -> None:
    repo = Path(__file__).resolve().parent.parent
    changed = changed_files()
    if changed is None:
        print("1")
        return
    if not changed:
        print("0")
        return
    closure, fallback = compiler_closure(repo)
    for path in changed:
        if path in ALWAYS_FILES or path.startswith(ALWAYS_PREFIXES):
            print("1")
            return
        if fallback and path.startswith("lib/"):
            print("1")
            return
        if path in closure:
            print("1")
            return
    print("0")


if __name__ == "__main__":
    main()
