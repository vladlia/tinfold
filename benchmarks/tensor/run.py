"""Run from repository root. Each row is a fresh process."""
import os
import subprocess
from pathlib import Path

PREFIX = "TINFOLD_TEST_TENSOR_"
POLICIES = {
    "scalar": ("ALLOW", "scalar"),
    "vector": ("DENY", "gpu,sme"),
    "cpu": ("DENY", "gpu"),
    "no_sme": ("DENY", "sme2"),
    "auto": ("ALLOW", "all"),
    "sme2": ("FORCE", "sme2"),
    "gpu": ("FORCE", "gpu"),
}


def build(target="tbench"):
    source = "bench" if target == "tbench" else target
    Path("build").mkdir(exist_ok=True)
    subprocess.run([
        "xcrun", "metal", "-fno-fast-math", "lib/runtime/product.metal",
        "-o", "build/product.metallib",
    ], check=True)
    subprocess.run([
        "clang++", "-O3", "-std=c++17", "-fobjc-arc",
        "-framework", "Foundation", "-framework", "Metal",
        "-Wl,-sectcreate,__TEXT,__tfmetal,build/product.metallib",
        f"benchmarks/tensor/{source}.mm",
        "-o", "build/" + target,
    ], check=True)


def measure(shape, fused, policy):
    key, value = POLICIES[policy]
    env = {k: v for k, v in os.environ.items() if not k.startswith(PREFIX)}
    env[PREFIX + key] = value
    args = ["build/tbench", *map(str, shape)]
    if fused:
        args.append("relu")
    proc = subprocess.run(args, env=env, stdout=subprocess.PIPE, text=True)
    if proc.returncode == 2 and key == "FORCE":
        return "unavailable,,,"
    proc.check_returncode()
    return proc.stdout.strip()


if __name__ == "__main__":
    build()
    print("m,n,k,fused,policy,backend,first_ms,median_ms,p95_ms", flush=True)
    shapes = [(5, 6, 7), (65, 71, 83)]
    shapes += [(n, n, n) for n in (128, 256, 512, 1024, 1536, 2048)]
    for fused in (False, True):
        for shape in shapes:
            for policy in POLICIES:
                if shape[0] > 1024 and policy in ("scalar", "vector"):
                    continue
                result = measure(shape, fused, policy)
                print(*shape, int(fused), policy, result, sep=",", flush=True)
