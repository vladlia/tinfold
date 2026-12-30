#!/usr/bin/env python3
"""Checks the ELF files a linux-x64 compiler produces.

    scripts/inspect-elf.py <compiler>

Builds small programs in every mode with GNU ld and with LLD, and checks the file type, the libraries
they load, DWARF, unwind tables, function alignment and the instruction set.
"""

from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
SUITE = ROOT / "evals/mainline"
PROGRAMS = {
    "plain": SUITE / "runtime/diag_panic_div_zero.tin",
    "threads": SUITE / "concurrency/chan_mutex.tin",
    "tensor": ROOT / "evals/ml/tensor/review.tin",
}
MODES = {"debug": (), "release": ("--release",), "small": ("--release-small",)}
LINKERS = ("bfd", "lld")
LINKING_CC = """#!/bin/sh
exec clang -fuse-ld={linker} -Wno-unused-command-line-argument "$@"
"""
LIBRARIES = {"libc.so.6", "libm.so.6", "libgcc_s.so.1", "ld-linux-x86-64.so.2"}
TENSOR_LIBRARIES = LIBRARIES | {"libstdc++.so.6"}
# Registers wider than the SSE2 baseline.
WIDE = re.compile(r"%[yz]mm\d")
# Functions the runtime calls only after it has checked the processor.
DISPATCHED = re.compile(r"avx2|avx512")


def output(*command):
    return subprocess.run(command, check=True, capture_output=True, text=True).stdout


def check(condition, message):
    if not condition:
        raise SystemExit(f"inspect-elf: {message}")


def check_file(path, allowed):
    header = output("readelf", "-hW", path)
    for text in ("ELF64", "DYN (Position-Independent Executable file)", "X86-64"):
        check(text in header, f"{path.name}: no `{text}` in the ELF header")
    needed = set(re.findall(r"\(NEEDED\).*\[(.*?)\]", output("readelf", "-dW", path)))
    check(needed <= allowed, f"{path.name}: unexpected libraries {needed - allowed}")


def check_debug(path):
    lines = output("llvm-dwarfdump-18", "--debug-info", "--recurse-depth=0", path)
    versions = set(re.findall(r"version = 0x(\w+)", lines))
    check(versions == {"0004"}, f"{path.name}: DWARF versions {versions}")
    verified = subprocess.run(["llvm-dwarfdump-18", "--verify", path], capture_output=True, text=True)
    check(verified.returncode == 0, f"{path.name}: DWARF does not verify\n{verified.stdout[-2000:]}")
    check("FDE" in output("readelf", "-wf", path), f"{path.name}: no unwind tables")


def check_alignment(path):
    """Callable headers use the low two bits of a function's address."""
    for line in output("nm", "--defined-only", path).splitlines():
        address, kind, name = line.split(maxsplit=2)
        if kind in "tT" and re.fullmatch(r"f\d+", name):
            check(int(address, 16) % 4 == 0, f"{path.name}: `{name}` is at {address}")


def wide_functions(path):
    """Returns the functions that use registers above the baseline."""
    found, name = set(), ""
    for line in output("objdump", "-d", "--no-show-raw-insn", path).splitlines():
        if line.endswith(">:"):
            name = line[line.index("<") + 1 : -2]
        elif WIDE.search(line):
            found.add(name)
    return found


def check_program(path, program, linker):
    check_file(path, TENSOR_LIBRARIES if program == "tensor" else LIBRARIES)
    linked_by_lld = "LLD" in output("readelf", "-p", ".comment", path)
    check(linked_by_lld == (linker == "lld"), f"{path.name}: not linked by {linker}")
    check_debug(path)
    check_alignment(path)
    wide = wide_functions(path)
    undetected = {name for name in wide if not DISPATCHED.search(name)}
    check(not undetected, f"{path.name}: wide registers outside dispatched kernels: {undetected}")
    check(program != "tensor" or wide, f"{path.name}: no wide kernels")


def main(compiler):
    with tempfile.TemporaryDirectory() as directory:
        for linker in LINKERS:
            script = Path(directory) / f"cc-{linker}"
            script.write_text(LINKING_CC.replace("{linker}", linker))
            script.chmod(0o755)
            build = [compiler, "build", f"--cc={script}"]
            for program, source in PROGRAMS.items():
                for mode, flags in MODES.items():
                    path = Path(directory) / f"{program}-{mode}-{linker}"
                    output(*build, "--source-root", source.parents[1], *flags, "-o", path, source)
                    check_program(path, program, linker)
        print("ELF files ok")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
