"""Prints one key for the contents of the given files and directories, and for
the C compiler, host platform, and settings that the gate builds with."""

from hashlib import sha256
from pathlib import Path
import os
import platform
import shutil
import subprocess
import sys


def files(path):
    return sorted(found for found in path.rglob("*") if found.is_file()) if path.is_dir() else [path]


def stream_sha256(path: Path) -> bytes:
    h = sha256()
    with path.open("rb") as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.digest()


def main(argv):
    base = None
    paths = []
    from_stdin = False
    i = 0
    while i < len(argv):
        if argv[i] == "--base" and i + 1 < len(argv):
            base = Path(argv[i + 1]).resolve()
            i += 2
        elif argv[i] == "--stdin":
            from_stdin = True
            paths.extend(line for line in sys.stdin.read().splitlines() if line)
            i += 1
        else:
            paths.append(argv[i])
            i += 1
    if from_stdin and not paths:
        sys.exit("input-key.py: --stdin received no paths")

    cc = os.environ.get("TINFOLD_CC") or "clang"
    version = subprocess.run([cc, "--version"], capture_output=True, check=True).stdout
    cc_resolved = shutil.which(cc)
    cc_digest = stream_sha256(Path(cc_resolved)).hex() if cc_resolved and Path(cc_resolved).is_file() else ""
    host = (platform.system(), platform.machine())
    unrelated = (
        "TINFOLD_TEMP_DIR",
        "TINFOLD_CACHE_DIR",
        "TINFOLD_JOBS",
        "TINFOLD_EVAL_",
        "TINFOLD_GATE_",
        "TINFOLD_SHARED_CACHE",
        "TINFOLD_DOCKER_",
    )
    settings = sorted(
        f"{name}={value}"
        for name, value in os.environ.items()
        if name == "SDKROOT" or name.startswith("TINFOLD_") and not name.startswith(unrelated)
    )
    key = sha256(repr((host, version, cc_digest, settings)).encode())
    seen = set()
    for path in (file for path in paths for file in files(Path(path))):
        resolved = path.resolve()
        if resolved in seen:
            continue
        seen.add(resolved)
        if base is not None:
            try:
                label = resolved.relative_to(base).as_posix()
            except ValueError:
                label = path.as_posix()
        else:
            label = path.as_posix()
        key.update(f"{label}\0".encode() + stream_sha256(resolved))
    print(key.hexdigest())


main(sys.argv[1:])
