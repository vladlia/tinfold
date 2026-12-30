#!/usr/bin/env python3
"""Simple content-addressed stamp helper for deterministic top-level gate steps.

Usage:
    python3 scripts/step-cache.py check <stamp_file> <key>
    python3 scripts/step-cache.py write <stamp_file> <key>
"""

import os
from pathlib import Path
import sys


def main():
    if len(sys.argv) != 4 or sys.argv[1] not in ("check", "write"):
        sys.exit("usage: step-cache.py <check|write> <stamp_file> <key>")
    action, stamp, key = sys.argv[1:]
    p = Path(stamp)
    if action == "check":
        try:
            if p.is_file() and p.read_text().strip() == key:
                sys.exit(0)
        except (OSError, UnicodeDecodeError):
            pass
        sys.exit(1)
    p.parent.mkdir(parents=True, exist_ok=True)
    tmp = p.parent / f".{p.name}.{os.getpid()}.tmp"
    tmp.write_text(f"{key}\n")
    os.replace(tmp, p)


if __name__ == "__main__":
    main()
