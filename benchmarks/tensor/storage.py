"""Compare host and resident products, rotating modes for the startup sweep."""
import argparse
import itertools
import os
import subprocess

from run import POLICIES, PREFIX, build


def measure(n, policy, level, storage):
    key, value = POLICIES[policy]
    env = {k: v for k, v in os.environ.items() if not k.startswith(PREFIX)}
    env[PREFIX + key] = value
    proc = subprocess.run(["build/storage", str(n), str(level), str(storage)],
                          env=env, text=True, stdout=subprocess.PIPE)
    if proc.returncode == 2 and key == "FORCE":
        return "unavailable,unavailable,,,,,,,,,,"
    proc.check_returncode()
    return proc.stdout.strip()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--startup", action="store_true")
    args = parser.parse_args()
    build("storage")
    print("n,policy,warmup,storage,first_backend,warm_backend,submit_ms,ready_ms,"
          "upload_ms,first_ms,readback_ms,total_ms,median_ms,batches,allocation_ms,direct_mask", flush=True)
    modes = list(itertools.product(range(3), range(3)))
    for trial in range(7 if args.startup else 1):
        for n in ((1536, 2048) if args.startup else (65, 512, 1024, 1536, 2048)):
            for policy in (["auto"] if args.startup else POLICIES):
                if policy == "scalar" and n > 1024:
                    continue
                for level, storage in modes:
                    result = measure(n, policy, level, storage)
                    print(n, policy, ["none", "light", "full"][level],
                          ["staged", "explicit", "automatic"][storage], result, sep=",", flush=True)
        modes = modes[4:] + modes[:4]
