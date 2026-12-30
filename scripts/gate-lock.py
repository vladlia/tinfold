#!/usr/bin/env python3
"""Run a command under an exclusive N-slot OS advisory lock (CLOEXEC, signal-safe).

Usage:
    python3 scripts/gate-lock.py [--slots N] <lockfile> <label> -- <command...>

Coordination protocol (kernel-managed fcntl.flock, O_CLOEXEC, never unlinked):
- N == 1: acquires LOCK_EX on <lockfile> (excludes both N == 1 and N > 1 callers).
- N > 1:  acquires LOCK_SH on <lockfile> AND LOCK_EX on one free slot file
          <lockfile>.0 .. <lockfile>.{N-1}, without head-of-line blocking.
"""

import fcntl
import os
from pathlib import Path
import signal
import subprocess
import sys
import time


def parse_args(argv: list[str]) -> tuple[int, Path, str, list[str]]:
    if "--" not in argv:
        sys.exit("usage: gate-lock.py [--slots N] <lockfile> <label> -- <command...>")
    sep = argv.index("--")
    opts = argv[:sep]
    cmd = argv[sep + 1 :]
    if not cmd:
        sys.exit("usage: gate-lock.py [--slots N] <lockfile> <label> -- <command...>")

    slots_str = os.environ.get("TINFOLD_GATE_SLOTS", "1")
    pos: list[str] = []
    i = 0
    while i < len(opts):
        if opts[i] == "--slots":
            if i + 1 >= len(opts):
                sys.exit("gate-lock.py: --slots requires a positive integer")
            slots_str = opts[i + 1]
            i += 2
        elif opts[i].startswith("--slots="):
            slots_str = opts[i].split("=", 1)[1]
            i += 1
        else:
            pos.append(opts[i])
            i += 1

    if len(pos) != 2:
        sys.exit("usage: gate-lock.py [--slots N] <lockfile> <label> -- <command...>")
    try:
        slots = int(slots_str)
    except ValueError:
        sys.exit(f"gate-lock.py: slots must be a positive integer, not '{slots_str}'")
    if slots < 1:
        sys.exit(f"gate-lock.py: slots must be a positive integer, not '{slots_str}'")

    return slots, Path(pos[0]), pos[1], cmd


def try_acquire_multi(lock_path: Path, slots: int) -> tuple[int, int, int] | None:
    """Atomically try LOCK_SH on coordinator + LOCK_EX on any free slot."""
    coord_fd = os.open(lock_path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o644)
    try:
        fcntl.flock(coord_fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
    except BlockingIOError:
        os.close(coord_fd)
        return None
    except BaseException:
        os.close(coord_fd)
        raise

    for idx in range(slots):
        slot_fd = os.open(Path(f"{lock_path}.{idx}"), os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o644)
        try:
            fcntl.flock(slot_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return coord_fd, slot_fd, idx
        except BlockingIOError:
            os.close(slot_fd)
        except BaseException:
            os.close(slot_fd)
            os.close(coord_fd)
            raise

    os.close(coord_fd)
    return None


def acquire(lock_path: Path, slots: int, label: str) -> tuple[list[int], int, int]:
    """Returns (fds_to_close, metadata_fd, slot_idx)."""
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    if slots == 1:
        fd = os.open(lock_path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o644)
        try:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                t0 = time.monotonic()
                print(f"== waiting for {label} lock ({lock_path})...", file=sys.stderr, flush=True)
                fcntl.flock(fd, fcntl.LOCK_EX)
                waited = int(time.monotonic() - t0)
                print(f"== acquired {label} lock after {waited}s", file=sys.stderr, flush=True)
            return [fd], fd, 0
        except BaseException:
            os.close(fd)
            raise

    got = try_acquire_multi(lock_path, slots)
    if got is not None:
        coord_fd, slot_fd, idx = got
        return [coord_fd, slot_fd], slot_fd, idx

    t0 = time.monotonic()
    print(
        f"== waiting for {label} lock (all {slots} slots busy: {lock_path}.*)...",
        file=sys.stderr,
        flush=True,
    )
    while True:
        time.sleep(0.25)
        got = try_acquire_multi(lock_path, slots)
        if got is not None:
            coord_fd, slot_fd, idx = got
            waited = int(time.monotonic() - t0)
            print(
                f"== acquired {label} lock (slot {idx + 1}/{slots}) after {waited}s",
                file=sys.stderr,
                flush=True,
            )
            return [coord_fd, slot_fd], slot_fd, idx


def main() -> None:
    slots, lock_path, label, cmd = parse_args(sys.argv[1:])
    fds, meta_fd, slot_idx = acquire(lock_path, slots, label)
    proc = None
    # The main verifier owns the entire process group, including nested locks.
    supervised = os.environ.get("TINFOLD_GATE_SUPERVISED") == "1"

    def forward_signal(signum, _frame):
        if proc is not None and proc.poll() is None:
            try:
                if supervised:
                    proc.send_signal(signum)
                else:
                    os.killpg(proc.pid, signum)
            except ProcessLookupError:
                pass

    try:
        os.ftruncate(meta_fd, 0)
        os.lseek(meta_fd, 0, os.SEEK_SET)
        slot_note = f" slot={slot_idx + 1}/{slots}" if slots > 1 else ""
        os.write(meta_fd, f"pid={os.getpid()}{slot_note} cwd={os.getcwd()}\n".encode())

        signal.signal(signal.SIGTERM, forward_signal)
        signal.signal(signal.SIGINT, forward_signal)
        proc = subprocess.Popen(cmd, start_new_session=not supervised)
        while True:
            try:
                rc = proc.wait()
                break
            except KeyboardInterrupt:
                forward_signal(signal.SIGINT, None)
        sys.exit(128 - rc if rc < 0 else rc)
    finally:
        for fd in fds:
            os.close(fd)


if __name__ == "__main__":
    main()
