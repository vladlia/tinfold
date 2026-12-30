"""Run the initialization matrix from the repository root."""
import argparse
import os
import subprocess
from run import POLICIES, PREFIX, build


def measure(shape, fused, mode, policy):
    key, value = POLICIES[policy]
    env = {k: v for k, v in os.environ.items() if not k.startswith(PREFIX)}
    env[PREFIX + key] = value
    args = ["build/modes", *map(str, shape), str(fused), mode]
    proc = subprocess.run(args, env=env, text=True, stdout=subprocess.PIPE)
    if proc.returncode == 2 and key == "FORCE":
        return "unavailable,unavailable,,,,,,"
    proc.check_returncode()
    return proc.stdout.strip()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--startup", action="store_true",
                        help="Repeat fused auto-policy cases in rotated order")
    args = parser.parse_args()
    build("modes")
    print("m,n,k,fused,policy,mode,first_backend,warm_backend,submit_ms,"
          "ready_ms,first_ms,total_first_ms,median_ms,p95_ms", flush=True)
    shapes = [(65, 71, 83), (512, 512, 512), (1024, 1024, 1024),
              (1536, 1536, 1536), (2048, 2048, 2048)]
    modes = ["auto", "prepared", "prepared_ready", "plan"]
    if args.startup:
        for trial in range(7):
            for shape in shapes[2:]:
                for mode in modes:
                    result = measure(shape, 1, mode, "auto")
                    print(*shape, 1, "auto", mode, result, sep=",", flush=True)
            modes = modes[1:] + modes[:1]
    else:
        for fused in (0, 1):
            for shape in shapes:
                for policy in POLICIES:
                    if policy == "scalar" and shape[0] > 512:
                        continue
                    for mode in modes:
                        result = measure(shape, fused, mode, policy)
                        print(*shape, fused, policy, mode, result, sep=",", flush=True)
