"""Lint compiler and library sources with per-file ceilings after reformatting."""

from collections import defaultdict
from hashlib import sha256
import os
from pathlib import Path
import subprocess
import sys


def file_sha256(path: Path) -> str:
    return sha256(path.read_bytes()).hexdigest()


def main(compiler: Path, cache_path: Path | None = None, only: set[Path] | None = None):
    limits = {}
    flags = ("max-cc", "max-lines", "max-line-len", "max-file-lines")
    for line in Path("scripts/lint-limits.txt").read_text().splitlines():
        if line.startswith("#") or not line.strip():
            continue
        path, cc, lines, width, size = line.split()
        limits[Path(path)] = (cc, lines, width, size)

    header = f"{file_sha256(compiler)} {file_sha256(Path(__file__).resolve())}"
    cached = {}
    if cache_path and only is None and cache_path.is_file():
        try:
            lines = cache_path.read_text().splitlines()
            if lines and lines[0] == header:
                for line in lines[1:]:
                    if " " in line:
                        dig, rel = line.split(" ", 1)
                        cached[rel] = dig
        except (OSError, UnicodeDecodeError):
            cached = {}

    groups = defaultdict(list)
    new_entries = []
    total = 0
    changed = 0
    for root in ("compiler/src", "lib/std", "libs"):
        for path in sorted(Path(root).rglob("*.tin")):
            if only is not None and path not in only:
                continue
            total += 1
            cwd = Path(root) if root == "compiler/src" else Path(".")
            rel_cwd = path.relative_to(cwd)
            lim = limits.get(path, ())
            dig = sha256(f"{cwd}\0{rel_cwd}\0{lim}\0".encode() + path.read_bytes()).hexdigest()
            rel_key = path.as_posix()
            new_entries.append((dig, rel_key))
            if cached.get(rel_key) != dig:
                changed += 1
                groups[cwd, lim].append(rel_cwd)

    for (cwd, values), files in groups.items():
        options = [f"--{key}={value}" for key, value in zip(flags, values)]
        subprocess.run([compiler, "lint", *options, *files], cwd=cwd, check=True)

    if cache_path and only is None and (changed > 0 or not cache_path.is_file()):
        cache_path.parent.mkdir(parents=True, exist_ok=True)
        tmp = cache_path.parent / f".{cache_path.name}.{os.getpid()}.tmp"
        body = [header, *(f"{dig} {rel}" for dig, rel in new_entries)]
        tmp.write_text("\n".join(body) + "\n")
        os.replace(tmp, cache_path)

    print(f"lint passed ({total} files, {total - changed} unchanged)")


if __name__ == "__main__":
    comp = Path(sys.argv[1]).resolve()
    args = sys.argv[2:]
    cpath = None
    only = None
    if "--" in args:
        sep = args.index("--")
        only = {Path(p) for p in args[sep + 1 :]}
        args = args[:sep]
    if "--cache" in args:
        idx = args.index("--cache")
        if idx + 1 >= len(args):
            sys.exit("lint-sources.py: --cache requires a path")
        cpath = Path(args[idx + 1]).resolve()
    main(comp, cpath, only)
