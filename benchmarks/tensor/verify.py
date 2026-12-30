"""Run from repository root with an optional compiler path."""
from pathlib import Path
import os
import subprocess
import sys

compiler = Path(sys.argv[1] if len(sys.argv) > 1 else "build/release2/tinfold").resolve()
out = Path("build/tensor-verify")
out.parent.mkdir(exist_ok=True)
prefix = "TINFOLD_TEST_TENSOR_"
clean = {k: v for k, v in os.environ.items() if not k.startswith(prefix)}
example = Path("examples/tensor_matmul.tin")


def build(source, *flags):
    subprocess.run([compiler, "build", "--release", *flags, "-o", out, source], check=True)


def run(**policy):
    env = {**clean, **{prefix + k: v for k, v in policy.items()}}
    return subprocess.run([out.resolve()], env=env, text=True, capture_output=True)


def expect(name, **policy):
    result = run(**policy)
    assert result.returncode == 0, result
    assert result.stderr.endswith(f"tensor completed={name}\n"), result


def call_site():
    lines = subprocess.check_output(["otool", "-tvV", out], text=True).splitlines()
    calls = [i for i, line in enumerate(lines) if "bl\t_tf_tensor_product" in line]
    assert len(calls) == 1, calls
    index = calls[0]
    return lines[index - 12:index + 4]


build(example, "--tensor-test")
available = set()
for name in ["scalar", "vector", "sme2", "gpu"]:
    result = run(FORCE=name)
    if name in ["sme2", "gpu"] and result.returncode == 2:
        print(name, "unavailable", result.stderr.strip())
        continue
    assert result.returncode == 0 and result.stderr == f"tensor completed={name}\n", result
    available.add(name)
    print(name, "passed")
assert run(ALLOW="scalar", FORCE="gpu").returncode == 2
assert run(DENY="sme", FORCE="sme2").returncode == 2
assert run(DENY="misspelled").returncode == 2

if "gpu" in available:
    build("benchmarks/tensor/staging_budget.tin", "--tensor-test")
    result = run(DENY="sme2")
    assert result.returncode == 0, result
    print("GPU staging limits and eviction passed")
    build("benchmarks/tensor/shared_budget.tin")
    result = run()
    assert result.returncode == 0 and "tensor shared=11" in result.stderr, result
    build("evals/ml/tensor/resident_worker.tin", "--tensor-test")
    expect("gpu", FORCE="gpu")
    print("zero staging and first worker dispatch passed")

build("evals/ml/tensor/memory_window.tin", "--tensor-test")
for name in sorted(available - {"gpu"}):
    expect(name, FORCE=name)
print("partial decoded windows passed")

# A production executable can set the same policy without reading env.
build("benchmarks/tensor/policy.tin")
for name in sorted(available):
    result = subprocess.run([out.resolve(), name], env=clean, text=True, capture_output=True)
    assert result.returncode == 0, result
    assert result.stderr.count(f"tensor completed={name}") == 2, result
    if name == "gpu":
        assert "tensor shared=" in result.stderr, result
print("production configuration, tracing and strict plans passed")

build("benchmarks/tensor/dispatch.tin", "--tensor-test")
cpu = "sme2" if "sme2" in available else "vector"
no_matrix = "gpu" if "gpu" in available else "vector"
expect("sme2" if "sme2" in available else no_matrix)
expect(cpu, DENY="gpu")
expect(no_matrix, DENY="sme")
expect("vector", DENY="gpu,sme")
expect("scalar", ALLOW="scalar")
print("automatic selection and masks passed")

build("benchmarks/tensor/plan_dispatch.tin", "--tensor-test")
for name in sorted(available):
    result = run(FORCE=name)
    assert result.returncode == 0, result
    assert result.stderr == f"tensor completed={name}\n" * 2, result
expect(cpu, DENY="gpu")
expect(no_matrix, DENY="sme")
expect("vector", DENY="gpu,sme")
expect("scalar", ALLOW="scalar")
print("dynamic warmup, explicit plans and masks passed")

build("examples/tensor_automatic.tin", "--tensor-test")
for name in sorted(available):
    result = run(FORCE=name, BINDINGS="1")
    assert result.returncode == 0, result
    lines = result.stderr.splitlines()
    assert lines.count(f"tensor completed={name}") == 3, result
    if name == "gpu":
        assert lines[::2] == ["tensor shared=11", "tensor shared=11",
                              "tensor shared=3"], result
print("automatic storage, mutation and padded output passed")

build("benchmarks/tensor/precision.tin", "--tensor-test")
expect("vector", DENY="sme")
print("subnormal fallback passed")

build("examples/tensor_resident.tin", "--tensor-test")
for name in sorted(available):
    result = run(FORCE=name)
    assert result.returncode == 0, result
    assert result.stderr == f"tensor completed={name}\n" * 2, result
print("resident chain and full warmup passed")

build("benchmarks/tensor/resident_precision.tin", "--tensor-test")
result = run(DENY="sme")
assert result.returncode == 0, result
assert result.stderr.endswith("tensor completed=vector\n"), result
if "gpu" in available:
    assert result.stderr.startswith("tensor completed=gpu\n"), result
print("resident intermediate range check passed")

build("benchmarks/tensor/batch_precision.tin", "--tensor-test")
result = run(DENY="sme", BINDINGS="1")
assert result.returncode == 0, result
assert "resident-batch" not in result.stderr and result.stderr.endswith("tensor completed=vector\n"), result
print("batch range fallback passed")

for source, gpu_path in [
    ("benchmarks/tensor/panel_bits.tin", "packed-metal"),
    ("examples/tensor_batch.tin", "resident-batch"),
    ("evals/ml/tensor/automatic_batch.tin", "automatic-batch"),
    ("examples/tensor_packed.tin", "packed-metal"),
    ("examples/tensor_fusion.tin", "scale-bias-relu"),
    ("evals/ml/tensor/native_fusion.tin", None),
]:
    build(source, "--tensor-test")
    for name in sorted(available):
        result = run(FORCE=name, BINDINGS="1")
        assert result.returncode == 0, result
        assert f"tensor completed={name}" in result.stderr, result
        if name == "gpu" and gpu_path:
            assert f"tensor path={gpu_path}" in result.stderr, result
    print(source, "passed")

# Barriers and explicit opt-out must preserve two independent completions.
if "gpu" in available:
    build("benchmarks/tensor/deferred_pair.tin")
    result = run()
    assert result.returncode == 0 and "tensor path=automatic-batch" in result.stderr, result
    print("resident binding after policy change passed")
    template = Path("evals/ml/tensor/automatic_batch.tin").read_text()
    for mode in ("optout", "observation"):
        source = Path("build/batch-" + mode + ".tin")
        if mode == "optout":
            text = 'import cfg "ml/tensor/config"\n' + template.replace(
                "fun main() {", "fun main() { cfg.batching(false);")
        else:
            text = template.replace("    r.matmul(&tmp,",
                '    r.download(&tmp, &!data)!; if data[0]!=7.0 {@panic("read");}\n    r.matmul(&tmp,')
        source.write_text(text)
        build(source, "--tensor-test")
        result = run(FORCE="gpu", BINDINGS="1")
        assert result.returncode == 0 and result.stderr.count("tensor completed=gpu") == 2, result
        assert "automatic-batch" not in result.stderr, result
    print("batch opt-out and host observation passed")

# Keep lanes(1) in the regular eval. Here both variants must use the forced backend.
pairs = Path("build/forced-pairs.tin")
pairs.write_text(Path("evals/ml/tensor/packed_pairs.tin").read_text().replace("with lanes(1)!", "!"))
build(pairs, "--tensor-test")
for name in sorted(available):
    result = run(FORCE=name)
    assert result.returncode == 0, result
    assert result.stderr.count(f"tensor completed={name}") == 32, result
print("16 owned and borrowed panel pairs passed")

# Hold all other source and build options fixed for the code generation check.
source = example.read_text()
direct = Path("build/direct.tin")
direct.write_text(source[:source.index("tensor c")] +
                  "t.product(c, a, b, bias, 3, 0, 0, 0)!;" +
                  source[source.index("    if buf"):])
build(direct)
assert run().returncode == 0
baseline = call_site()
print("direct bytes", out.stat().st_size)
build(example)
assert call_site() == baseline
print("same call site, comprehension bytes", out.stat().st_size)
assert prefix.encode() not in out.read_bytes()
assert b"newLibraryWithSource" not in out.read_bytes()
result = run(FORCE="invalid")
assert result.returncode == 0 and not result.stderr, result
print("production binary ignores test controls")

# Programs using only the checked loops have no dependency on Metal.
build("examples/tensor_ops.tin")
assert run().returncode == 0
assert b"__tfmetal" not in out.read_bytes()
assert b"Metal.framework" not in subprocess.check_output(["otool", "-L", out])
print("non-product binary omits Metal")

# The same source calls the ordinary syntax once enabled and once disabled.
# Only the two products should dispatch. Pointwise passes stay in CPU loops.
build("evals/ml/tensor/expression_batch.tin", "--tensor-test")
for name in sorted(available):
    result = run(FORCE=name, BINDINGS="1")
    assert result.returncode == 0, result
    assert "tensor path=scale-bias-relu" not in result.stderr, result
    assert result.stderr.count(f"tensor completed={name}") == 2, result
print("ordinary expression batching and runtime opt-out passed")
