#!/usr/bin/env python3
"""Standalone front end. The main controller uses the same direct_verify API."""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import sys

sys.dont_write_bytecode = True
from direct_plan import MAC, LINUX, inventory
from direct_inputs import Tree, snapshot
from direct_verify import verify, revision, tree_of


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("run", "plan", "inventory"))
    parser.add_argument("--target", choices=(MAC, LINUX, "both"), default="both")
    parser.add_argument("--jobs", type=int, help="set a per-target job budget and run targets serially")
    parser.add_argument("--ref", help="committed candidate, default clean HEAD")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--base", help="replay a comparison without publishing success")
    group.add_argument("--full", action="store_true")
    group.add_argument("--shadow", action="store_true", help="show the proposed selection and run full verification")
    args = parser.parse_args()
    os.chdir(Path(__file__).resolve().parents[1])
    if args.action == "inventory":
        missing = inventory(Tree(snapshot(tree_of(revision(args.ref or "HEAD"))), {}))
        print(json.dumps({"unowned": missing, "count": len(missing)}, indent=2))
        return
    targets = [MAC, LINUX] if args.target == "both" else [args.target]
    requests = verify(targets, ref=args.ref, force=args.full, jobs=args.jobs,
                      base=args.base, shadow=args.shadow, dry=args.action == "plan")
    if args.action == "plan":
        print(json.dumps(requests, indent=2, sort_keys=True))


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"direct verification: {error}")
