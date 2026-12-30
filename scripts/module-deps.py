#!/usr/bin/env python3
"""Conservative transitive Tinfold module dependency discovery (fail-closed).

Usage:
    python3 scripts/module-deps.py --lib <lib_dir> [--lib-overlay <dir> ...] [--root <dir> ...] [--extra <path> ...] <entry_or_dir ...>

Always includes implicit core modules (`std/drop`, `std/iter`, `std/nullable`,
plus `std/meta` on lexeme literals and `libs/data`/`libs/ml` when referenced)
and their transitive imports. Falls back to all files under <lib_dir> and every
`--root <dir>` on any unparseable import or unresolved module.
"""

import argparse
from pathlib import Path
import re

TOKEN_RE = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*.*?\*/|//[^\n]*', re.S)
IMPORT_KW = re.compile(r"\bimport\b")
IMPORT_AFTER = re.compile(r'\s+(?:[A-Za-z_][A-Za-z0-9_]*\s+)?"([^"\n]+)"')
IMPLICIT_CORE_STD = ("std/drop", "std/iter", "std/nullable")


def iter_files(path: Path):
    if path.is_dir():
        return sorted(p for p in path.rglob("*") if p.is_file())
    if path.is_file():
        return [path]
    return []


def strip_comments_and_strings(text: str) -> str:
    """Strip comments, and mask string literals outside import statements only when checking keywords."""
    def repl(m: re.Match) -> str:
        s = m.group(0)
        return s if s[0] in ('"', "'") else (" " if s.startswith("/*") else "")
    return TOKEN_RE.sub(repl, text)


def parse_imports(path: Path):
    """Token-aware import scanner. Returns (imports_list, optional, ok); ok=False triggers fail-closed fallback."""
    try:
        raw = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return [], [], False
    return parse_text(raw)


def parse_text(raw):
    text = strip_comments_and_strings(raw)
    # Build a masked copy where string literal interiors are spaces so `import` inside strings is ignored.
    masked = TOKEN_RE.sub(
        lambda m: (m.group(0)[0] + " " * (len(m.group(0)) - 2) + m.group(0)[0]) if m.group(0)[0] in ('"', "'") else m.group(0),
        text,
    )
    found = []
    for m in IMPORT_KW.finditer(masked):
        # Reject `pub import` conservatively (fail closed).
        before = masked[max(0, m.start() - 16) : m.start()]
        if re.search(r"\bpub\s+$", before):
            return [], [], False
        after = IMPORT_AFTER.match(text, m.end())
        if not after:
            return [], [], False
        found.append(after.group(1))
    # Scan implicit edges once, so repeated walks can cache just the names.
    if "@[" in text:
        found.append("std/meta")
    optional = []
    if re.search(r"\bflow\b", text):
        optional.append("data/flow")
    if re.search(r"\btensor\b", text):
        optional.append("ml/tensor")
    return found, optional, True


def discover(lib_dir: Path, roots: list[Path], entries: list[Path], extras: list[Path], lib_overlays: list[Path] | None = None):
    result: set[Path] = set()
    queue: list[Path] = []
    visited: set[Path] = set()
    libs_dir = lib_dir.parent / "libs"
    overlays = lib_overlays or []

    def add_file(p: Path):
        if p.is_file():
            result.add(p)
            if p.suffix == ".tin" and p not in visited:
                visited.add(p)
                queue.append(p)

    for e in entries:
        for f in iter_files(e):
            add_file(f)
    for x in extras:
        for f in iter_files(x):
            result.add(f)
    for ov in overlays:
        for f in iter_files(ov):
            result.add(f)
    rt_dir = lib_dir / "runtime"
    if rt_dir.is_dir():
        for f in iter_files(rt_dir):
            result.add(f)

    search_roots = [e if e.is_dir() else e.parent for e in entries] + roots
    if libs_dir.is_dir():
        search_roots.append(libs_dir)
    fallback = walk(lib_dir, search_roots, overlays, queue, add_file, Path.is_file, parse_imports)
    if fallback:
        for f in iter_files(lib_dir):
            result.add(f)
        for r in roots:
            for f in iter_files(r):
                result.add(f)

    return sorted(result), fallback


def walk(lib_dir, search_roots, overlays, queue, add_file, is_file, parse):
    """Walk the same import edges in a checkout or an immutable Git tree."""
    libs_dir = lib_dir.parent / "libs"
    # Always include implicit compiler core modules (`tables.core_modules`).
    fallback = False
    for core in IMPLICIT_CORE_STD:
        cand = lib_dir / f"{core}.tin"
        if is_file(cand):
            add_file(cand)
        else:
            fallback = True

    while queue and not fallback:
        cur = queue.pop()
        imports, optional, ok = parse(cur)
        if not ok:
            fallback = True
            break
        if optional:
            imports = imports + [mod for mod in optional if is_file(libs_dir / f"{mod}.tin")]

        for mod in imports:
            if mod.startswith("std/"):
                matched_std = False
                for base in (*overlays, lib_dir):
                    cand = base / f"{mod}.tin"
                    if is_file(cand):
                        add_file(cand)
                        matched_std = True
                        break
                if not matched_std:
                    fallback = True
                    break
            else:
                resolved = False
                for r in search_roots:
                    cand = r / f"{mod}.tin"
                    if is_file(cand):
                        add_file(cand)
                        resolved = True
                        break
                if not resolved:
                    cand = cur.parent / f"{mod}.tin"
                    if is_file(cand):
                        add_file(cand)
                    else:
                        fallback = True
                        break

    return fallback


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--lib", required=True, help="Path to lib/ directory")
    p.add_argument("--lib-overlay", action="append", default=[], help="Overlay directory checked before lib/ for std/ imports")
    p.add_argument("--root", action="append", default=[], help="Additional import root")
    p.add_argument("--extra", action="append", default=[], help="Extra files/dirs to include")
    p.add_argument("entries", nargs="+", help="Entry files or source directories")
    args = p.parse_args()

    files, _fallback = discover(
        Path(args.lib),
        [Path(r) for r in args.root],
        [Path(e) for e in args.entries],
        [Path(x) for x in args.extra],
        [Path(o) for o in args.lib_overlay],
    )
    for f in files:
        print(f)


if __name__ == "__main__":
    main()
