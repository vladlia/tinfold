"""Build one release executable per operation family and measure fresh processes."""
import argparse
import csv
from pathlib import Path
import re
import shutil
import subprocess
import sys

from memory import FIELDS, PHASES, HERE, run
from native import POLICIES

FAMILIES = {"product": ("small","square","large","row"), "chain": ("fusion",),
            "epilogue": ("epilogue",), "pair": ("pair","pair512")}
SHADERS = {"product": b"panel_product", "chain": b"scale_bias_relu",
           "pair": b"check_intermediate"}


def program(family, instrument):
    source = (HERE / "native.tin").read_text()
    # Use identical ordinary calls on both sides of the comparison.
    source = source.replace("r.matmul_pair(&a, &b, &b, &!tmp, &!out)!;",
                            "r.matmul(&a, &b, &!tmp)!;\n        r.matmul(&tmp, &b, &!out)!;")
    assert "r.matmul_pair(" not in source
    header = source[:source.index("fun product(")]
    body = source[source.index("fun "+family+"("):]
    body = body[:body.index("\nfun ", 1)]
    main = {
        "product": source[source.index("fun main()"):source.index('    } else if bytes.same[u8](&name, "pair")')]
                   + "    } else {product(64,64,64);}",
        "chain": "fun main() {chain(1048576);",
        "epilogue": "fun main() {epilogue(128);",
        "pair": """fun main() {
    name:=env.arg(0)!;
    if bytes.same[u8](&name,"pair512"){pair(512);}else{pair(256);}""",
    }[family]
    for alias in ("r","p","t","env","bytes"):
        if alias+"." not in body+main:
            header = re.sub(r"^import "+alias+r" .*\n", "", header, flags=re.M)
    if instrument:
        header = 'import cfg "ml:tensor/config"\n' + header
        main += "\n    _retained:=proc.clock_ms(); cfg.trim(); _trim:=proc.clock_ms();"
    return header+body+main+"\n}\n"


def prepare(root, label, compiler, instrument):
    base = Path("build") / ("special-"+label+("-probe" if instrument else "-release"))
    base.mkdir(exist_ok=True)
    for tree in ("std", "runtime"):
        shutil.copytree(root / tree, base / tree, dirs_exist_ok=True)
    shutil.copy2(compiler, base / "tinfold")
    if instrument:
        rt = base / "runtime/tinfold-rt.c"
        clock = "clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000"
        source = rt.read_text()
        assert source.count(clock) == 1
        rt.write_text(source.replace(clock, "clock_gettime_nsec_np(CLOCK_MONOTONIC);\n"
                                    "    extern void measure_pools(void); measure_pools()"))
        with (base / "runtime/tensor.mm").open("a") as f:
            f.write("\n" + (HERE / "memory_probe.mm.inc").read_text())
    for family in FAMILIES:
        src = base / (family + ".tin")
        src.write_text(program(family, instrument))
        exe = base / family
        flags = ["--tensor-test"] if instrument else []
        subprocess.run([base/"tinfold","build","--release",*flags,"-o",exe,src],check=True)
        print("built",exe,file=sys.stderr,flush=True)


def size(label, family):
    exe = Path("build")/("special-"+label+"-release")/family
    segments = subprocess.check_output(["otool","-l",exe],text=True)
    shader = re.search(r"sectname __tfmetal\s+segname __TEXT\s+addr \w+\s+size (\w+)\s+offset (\d+)",segments)
    assert shader, exe
    offset=int(shader.group(2))
    data=exe.read_bytes()[offset:offset+int(shader.group(1),16)]
    for key,symbol in SHADERS.items():
        assert (symbol in data) == (label=="before" or key==family), (exe,symbol)
    return exe.stat().st_size,int(shader.group(1),16)


def benchmark(trials):
    out=csv.writer(sys.stdout,lineterminator="\n")
    out.writerow(["trial","case","policy","version","binary_bytes","metal_bytes",
                  "first_backend","last_backend","kernel","init_ms","first_ms","repeat_ms",
                  *(p+"_"+f for p in PHASES for f in FIELDS)])
    labels=["before","after"]
    sizes={(v,f):size(v,f) for v in labels for f in FAMILIES}
    for trial in range(trials):
        for family,cases in FAMILIES.items():
            for case in cases:
                for policy in POLICIES:
                    for label in labels:
                        exe=Path("build")/("special-"+label+"-probe")/family
                        row=run(exe,case,policy,label)
                        if family=="pair" and policy=="gpu":
                            assert (row[2]=="automatic-batch")== (label=="after"),row
                        out.writerow([trial,case,policy,label,*sizes[label,family],*row])
                        sys.stdout.flush()
        labels.reverse()


if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("--build",choices=["before","after"])
    parser.add_argument("--compiler",type=Path,default=Path("build/release2/tinfold"))
    parser.add_argument("--trials",type=int,default=5)
    args=parser.parse_args()
    if args.build:
        root=Path("build/special-before") if args.build=="before" else Path(".")
        compiler=root/"tinfold" if args.build=="before" else args.compiler
        for instrument in (False,True):
            prepare(root,args.build,compiler,instrument)
    else:
        benchmark(args.trials)
