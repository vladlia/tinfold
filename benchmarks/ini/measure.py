"""Run from build/ after compiling the matching executables."""
import os
import random
from statistics import median
import subprocess
import sys


def run(program, args):
    with subprocess.Popen(["./" + program, *args], stdout=subprocess.PIPE) as proc:
        output = proc.stdout.read().decode().strip().split()
        _, status, usage = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
        if proc.returncode or not output:
            raise RuntimeError(program)
    cpu = 1000 * (usage.ru_utime + usage.ru_stime)
    rss = usage.ru_maxrss / (1048576 if sys.platform == 'darwin' else 1024)
    return output[0], [cpu, rss, *map(float, output[1:])]


def compare(programs, args):
    samples = {name: [] for name in programs}
    rng = random.Random(21)
    expected = None
    for iteration in range(11):
        rng.shuffle(programs)
        for name in programs:
            checksum, stats = run(name, args)
            if expected is None:
                expected = checksum
            if checksum != expected:
                raise ValueError((name, args, expected, checksum))
            if iteration:
                samples[name].append(stats)
    for name, values in samples.items():
        print(name, *args, expected, *(f"{median(v):.3f} [{min(v):.3f},{max(v):.3f}]"
                                      for v in zip(*values)), flush=True)


if __name__ == "__main__":
    if len(sys.argv) == 1:
        with open("keys", "w") as out:
            out.write("".join(f"k{i:07d}" for i in range(1024)))
        compare(["maps-" + lang for lang in ("tin", "tin-heap", "rust", "odin", "zig")], [])
    else:
        compare(["ini-tin", "ini-rust"], sys.argv[1:])
