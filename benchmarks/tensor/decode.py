"""Run from the repo root with baseline std/, runtime/ and compiler in build/decode-before."""
import csv
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys

from expressions import HERE, instrument
from run import POLICIES, PREFIX

# Input width, output width. Shared Q/O, K/V and gate/up shapes run once.
SHAPES = {
    "SmolLM2": [(576,576),(576,192),(576,1536),(1536,576),(576,49152)],
    "TinyMoE": [(384,384),(384,192),(384,8),(384,768),(768,384),(384,32000)],
    "NanoWhale": [(1280,24),(1280,4),(320,160),(160,768),(320,96),(384,80),
                  (160,320),(320,4),(320,640),(640,320),(320,129280)],
}


def source(after, bf16):
    header = (HERE/"native.tin").read_text().split("fun product(")[0]
    header = re.sub(r'^import (r|bytes) .*\n', '', header, flags=re.M)
    setup = ("b := p.projection[t.Block](&w)!;" if after else """
    owner := p.pack_lhs[t.Block](&w)!;
    view := p.lhs_view[t.Block](&owner);
    b := p.borrow_rhs[t.Block](p.lhs_blocks[t.Block](view), k, n)!;""")
    init = """
    data := vec.alloc[f32](n*k)!;
    for i in 0..n {
        for j in 0..k { data[i*k+j] = @cast(f32, (i+j)%7); }
    }
    w := t.row_major[f32](&data,n,k)!;"""
    if bf16:
        init = """
    codes: [u16;7] = [0,16256,16384,16448,16512,16544,16576];
    words := vec.alloc[u16](n*k)!;
    for i in 0..n {
        for j in 0..k { words[i*k+j] = codes[(i+j)%7]; }
    }"""
        if after:
            setup = "b := p.projection_bf16(&words,n,k)!;"
        else:
            header += 'import s "std:simd"\n'
            setup = """
    data := vec.alloc[f32](n*k)!;
    for i in 0..words.len {
        bits := @cast(u32, words[i]) << 16;
        data[i] = s.to_array(s.from_bits([bits;4]))[0];
    }
    w := t.row_major[f32](&data,n,k)!;
    """ + setup
    return header + '''import num "std:num"

fun workload(k: usize, n: usize, m: usize) {
    ''' + init + '''
    oracle := vec.alloc[f32](m*7)!;
    for i in 0..m {
        for r in 0..7 {
            expected: f32 = 0.0;
            for j in 0..k {
                x := @cast(f32, (i*k+j)%11) / 7.0;
                expected = t.fused(x, @cast(f32, (r+j)%7), expected);
            }
            oracle[i*7+r] = expected;
        }
    }
    times: [usize;17] = [0;17];
    begin := proc.clock_ms();
    ''' + setup + '''
    input := vec.alloc[f32](m*k)!;
    for i in 0..input.len { input[i] = @cast(f32, i%11) / 7.0; }
    a := t.row_major[f32](&input,m,k)!;
    out := vec.alloc[f32](m*n)!;
    c := t.row_major_mut[f32](&!out,m,n)!;
    times[0] = proc.clock_ms() - begin;
    for rep in 1..17 {
        start := proc.clock_ms();
        tensor c[i,j] { dot(d) { a[i,d], b[d,j] } }!;
        times[rep] = proc.clock_ms() - start;
        for i in 0..m {
            for j in 0..n {
                if t.read(t.shared(&c), i, j) != oracle[i*7+j%7] { @panic("projection mismatch"); }
            }
        }
    }
    report(times);
}

fun dimension(i: usize) -> usize {
    arg := env.arg(i)!;
    return num.parse_uint[usize](&arg, 10) or { return 0; };
}

fun main() {
    workload(dimension(0),dimension(1),dimension(2));
    _retained := proc.clock_ms();
}
'''


def directory(label, probe):
    return Path("build") / ("projection-"+label+("-probe" if probe else "-release"))


def build(label):
    bf16 = label.endswith("-bf16")
    root = Path("build/decode-before") if label.startswith("before") else Path(".")
    for probe in (True, False):
        base = directory(label, probe)
        base.mkdir(exist_ok=True)
        for tree in ("std", "runtime"):
            shutil.copytree(root / tree, base / tree, dirs_exist_ok=True)
        shutil.copy2(root/"tinfold" if label.startswith("before") else "build/tinfold",base/"tinfold")
        if probe:
            instrument(base/"runtime/tinfold-rt.c")
        src = base/"projection.tin"
        src.write_text(source(label.startswith("after"), bf16))
        flags = ["--tensor-test"] if probe else []
        subprocess.run([base/"tinfold","build","--release",*flags,"-o",base/"run",src],check=True)


def measure(label, policy, k, n, m):
    key, value = POLICIES[policy]
    env = {k:v for k,v in os.environ.items() if not k.startswith(PREFIX)}
    env[PREFIX+key] = value
    exe = directory(label,True)/"run"
    res = subprocess.run([exe,str(k),str(n),str(m)],env=env,capture_output=True,text=True)
    assert res.returncode == 0, res
    paths = re.findall(r"tensor completed=(\w+)",res.stderr)
    assert len(paths) == 16 and (key != "FORCE" or set(paths) == {value}), res
    samples = re.findall(r"sample (\d+) (\d+)",res.stderr)
    times = list(map(int,res.stdout.split()))
    assert len(samples) == 4 and len(times) == 17, res
    return [paths[0],paths[-1],times[0],times[1],statistics.median(times[-5:]),
            *(s[0] for s in samples),samples[-1][1],(directory(label,False)/"run").stat().st_size]


def run(trials):
    with open("build/projections.csv","w") as f:
        writer = csv.writer(f,lineterminator="\n")
        writer.writerow("trial,model,m,k,n,policy,version,first_path,last_path,init_ns,first_ns,repeat_ns,init_rss,first_rss,repeat_rss,retained_rss,peak_rss,binary_bytes".split(","))
        for trial in range(trials):
            for model, shapes in SHAPES.items():
                for k,n in shapes:
                    for m in (1,4):
                        for policy in POLICIES:
                            for label in (("before","after") if trial%2 == 0 else ("after","before")):
                                writer.writerow([trial,model,m,k,n,policy,label,*measure(label + ("-bf16" if model == "SmolLM2" else ""),policy,k,n,m)])
                                f.flush()


if __name__ == "__main__":
    if sys.argv[1] in ("before","after"):
        build(sys.argv[1])
        build(sys.argv[1]+"-bf16")
    else:
        run(int(sys.argv[1]))
