#!/usr/bin/env python3
"""Conservative transitive Tinfold module dependency discovery (fail-closed).

Usage:
    python3 scripts/module-deps.py --home <home> [--lib-overlay <dir> ...] [--root <dir> ...] [--extra <path> ...] <entry_or_dir ...>

Always includes implicit core modules (`std:drop`, `std:iter`, `std:nullable`,
plus `std:meta` on lexeme literals and `libs/data`/`libs/ml` when referenced)
and their transitive imports. Falls back to all files under the program,
standard, and library roots on any unparseable import or unresolved module.
"""

import argparse
from pathlib import Path
import re

TOKEN_RE = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*.*?\*/|//[^\n]*', re.S)
IMPORT_KW = re.compile(r"\bimport\b")
IMPORT_AFTER = re.compile(r'\s+(?:[A-Za-z_][A-Za-z0-9_]*\s+)?"([^"\n]+)"')
LEGACY_IMPORT = re.compile(r'\s*\(\s*"([^"\n]+)"\s*\)')
IMPLICIT_CORE_STD = ("std:drop", "std:iter", "std:nullable")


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


def parse_text(raw, *, explicit_only=False):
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
            return found if explicit_only else [], [], False
        pattern = LEGACY_IMPORT if before.endswith("@") else IMPORT_AFTER
        after = pattern.match(text, m.end())
        if not after:
            return found if explicit_only else [], [], False
        found.append(after.group(1))
    if explicit_only:
        return found, [], True
    # Scan implicit edges once, so repeated walks can cache just the names.
    if "@[" in text:
        found.append("std:meta")
    optional = []
    if re.search(r"\bflow\b", text):
        optional.append("data:flow")
    if re.search(r"\btensor\b", text):
        optional.append("ml:tensor")
    return found, optional, True


def discover(home: Path, roots: list[Path], entries: list[Path], extras: list[Path], lib_overlays: list[Path] | None = None):
    std_dir = home / "std"
    libs_dir = home / "libs"
    overlays = lib_overlays or []
    std_roots = tuple([ov / "std" for ov in overlays] + [std_dir])
    result = set()
    for extra in [*extras, *overlays, home / "runtime"]:
        result.update(iter_files(extra))

    # Each queued module carries its unit's complete bare-import search path.
    # A physical file can occur in more than one unit.
    queue = []
    visited = set()

    def add_file(path, unit):
        result.add(path)
        key = (path, unit)
        if path.suffix == ".tin" and key not in visited:
            visited.add(key)
            queue.append(key)

    program_dirs = set(roots)
    for entry in entries:
        source = entry if entry.is_dir() else entry.parent
        primary = next((root for root in roots if source.is_relative_to(root)), source)
        program = (primary, *(root for root in roots if root != primary))
        for path in iter_files(entry):
            if any(root in path.parents for root in std_roots):
                unit = std_roots
            elif libs_dir in path.parents and len(path.relative_to(libs_dir).parts) > 1:
                unit = (libs_dir / path.relative_to(libs_dir).parts[0],)
            else:
                unit = program
                program_dirs.add(primary)
            add_file(path, unit)

    fallback = walk(std_roots, libs_dir, queue, add_file)
    if fallback:
        for root in [std_dir, libs_dir, *program_dirs]:
            result.update(iter_files(root))
    return sorted(result), fallback


def walk(std_roots, libs_dir, queue, add_file):
    def resolve(spec, unit):
        name, sep, rel = spec.partition(":")
        if sep:
            if not re.fullmatch("[a-z][a-z0-9_-]*", name) or name == "lib":
                return False
            unit = std_roots if name == "std" else (libs_dir / name,)
        else:
            rel = name
        if rel.startswith("/") or "\\" in rel or ":" in rel:
            return False
        stem = "/".join(part for part in rel.split("/") if part not in ("", ".")).removesuffix(".tin")
        if stem.endswith(".tin") or any(p in ("", ".", "..") for p in stem.split("/")):
            return False
        for base in unit:
            candidate = base / f"{stem}.tin"
            if candidate.is_file():
                add_file(candidate, unit)
                return True
        return False

    if not all(resolve(core, std_roots) for core in IMPLICIT_CORE_STD):
        return True
    while queue:
        path, unit = queue.pop()
        imports, optional, ok = parse_imports(path)
        if not ok or not all(resolve(spec, unit) for spec in imports):
            return True
        for spec in optional:
            resolve(spec, unit)
    return False


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--home", required=True, help="Toolchain root containing std/ and runtime/")
    p.add_argument("--lib-overlay", action="append", default=[], help="Toolchain overlay checked before the home for std: imports")
    p.add_argument("--root", action="append", default=[], help="Additional import root")
    p.add_argument("--extra", action="append", default=[], help="Extra files/dirs to include")
    p.add_argument("entries", nargs="+", help="Entry files or source directories")
    args = p.parse_args()

    files, _fallback = discover(
        Path(args.home),
        [Path(r) for r in args.root],
        [Path(e) for e in args.entries],
        [Path(x) for x in args.extra],
        [Path(o) for o in args.lib_overlay],
    )
    for f in files:
        print(f)


if __name__ == "__main__":
    main()
