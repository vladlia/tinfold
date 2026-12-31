"""Run from the repository root. See ATTENTION.md."""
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

# Layers, query heads, KV heads, width, maximum positions, shared KV.
MODELS = {"SmolLM2": (30,9,3,64,8192,0), "TinyMoE": (10,8,4,48,1024,0),
          "NanoWhale": (8,8,1,96,2048,1)}
BEFORE = """
    qt := vec.alloc[f32](group*w)!;
    scores := vec.alloc[f32](n*group)!;
    probs := vec.alloc[f32](n*group)!;
    result := vec.alloc[f32](group*w)!;
    y := vec.alloc[f32](h*w)!;
"""
COMPOSED = """
        for g in 0..kv {
            for i in 0..group {
                for j in 0..w { qt[j*group+i] = query[(g*group+i)*w+j]; }
            }
            kview := t.view2[f32](keys[g*w..],n,w,kv*w)!;
            qview := t.row_major[f32](&qt,w,group)!;
            logits := t.row_major_mut[f32](&!scores,n,group)!;
            t.product(logits,kview,qview,[],0,0,0,0)!;
            for i in 0..group {
                high := scores[i]*scale;
                for j in 1..n { high = t.maximum(high,scores[j*group+i]*scale); }
                sum: f32 = 0.0;
                for j in 0..n {
                    e := norm.exp(scores[j*group+i]*scale-high);
                    probs[i*n+j] = e;
                    sum = sum + e;
                }
                for j in 0..n { probs[i*n+j] = probs[i*n+j]/sum; }
            }
            vview := t.view2[f32](values[g*w..],n,w,kv*w)!;
            weights := t.row_major[f32](&probs,group,n)!;
            target := t.row_major_mut[f32](&!result,group,w)!;
            t.product(target,weights,vview,[],0,0,0,0)!;
            for j in 0..result.len { y[g*group*w+j] = result[j]; }
        }
"""
AFTER = """
    shape := a.Shape {heads=h,kv_heads=kv,width=w};
    y := vec.alloc[f32](a.workspace(shape,1,n)!)!;
"""


def program(after):
    header = (HERE/"native.tin").read_text().split("fun product(")[0]
    header = re.sub(r'^import (r|bytes|p) .*\n', '', header, flags=re.M)
    if after:
        header += 'import a "ml:tensor/attention"\n'
    body = '        a.grouped(shape,n-1,&query,keys,values,&!y)!;' if after else COMPOSED
    return header + """
import num "std:num"
import norm "ml:tensor/normalize"

fun dimension(i: usize) -> usize {
    arg := env.arg(i)!;
    return num.parse_uint[usize](&arg,10) or { return 0; };
}

fun main() {
    workload(dimension(0),dimension(1),dimension(2),dimension(3),dimension(4),dimension(5));
    _retained := proc.clock_ms();
}

fun workload(layers: usize,h: usize,kv: usize,w: usize,n: usize,shared: usize) {
    group := h/kv;
    size := n*kv*w;
    scale: f32 = 1.0/t.root(@cast(f32,w));
    times: [usize;17] = [0;17];
    begin := proc.clock_ms();
    query := vec.alloc[f32](h*w)!;
    for i in 0..query.len { query[i] = @cast(f32,i%13)/13.0-0.5; }
    copies: usize = 2;
    copies = copies-shared;
    cache := vec.alloc[f32](layers*size*copies)!;
    for l in 0..layers*copies {
        for i in 0..size {
            cache[l*size+i] = @cast(f32,(i*17+i/47+(l/layers)*7)%101)/101.0-0.5;
        }
    }
    """ + (AFTER if after else BEFORE) + """
    times[0] = proc.clock_ms()-begin;
    oracle := vec.alloc[f32](h*w)!;
    row := vec.alloc[f32](n)!;
    off := (copies-1)*layers*size;
    for i in 0..h {
        g := i/group;
        for j in 0..n {
            score: f32 = 0.0;
            for d in 0..w {
                score = t.fused(query[i*w+d],cache[(j*kv+g)*w+d],score);
            }
            row[j] = score*scale;
        }
        high := row[0];
        for j in 1..n { high = t.maximum(high,row[j]); }
        sum: f32 = 0.0;
        for j in 0..n {
            row[j] = norm.exp(row[j]-high);
            sum = sum + row[j];
        }
        for d in 0..w {
            value: f32 = 0.0;
            for j in 0..n {
                value = t.fused(row[j]/sum,cache[off+(j*kv+g)*w+d],value);
            }
            oracle[i*w+d] = value;
        }
    }
    data: &Slice[f32] = &cache;
    for rep in 1..17 {
        base := (rep-1)%layers*size;
        keys := data[base..base+size];
        values := data[off+base..off+base+size];
        start := proc.clock_ms();
""" + body + """
        times[rep] = proc.clock_ms()-start;
        for i in 0..oracle.len {
            if y[i] != oracle[i] { @panic("attention mismatch"); }
        }
    }
    report(times);
}
"""


def directory(label,probe):
    return Path("build")/("attention-"+label+("-probe" if probe else "-release"))


def deferred_trace(path):
    # Console I/O would disproportionately charge the decomposed baseline.
    src = path.read_text()
    line = r'fprintf(stderr, "tensor completed=%s\n", names[__builtin_ctz(b)]);'
    assert src.count(line) == 1
    code = """
static struct CompletionLog {
  unsigned entries[256], count = 0;
  ~CompletionLog() {
    for (unsigned i = 0; i < count; ++i) {
      unsigned b = entries[i];
      TRACE
    }
  }
  void add(unsigned b) {
    if (count == 256) abort();
    entries[count++] = b;
  }
} logbook;
""".replace("TRACE", line)
    path.write_text(src.replace(line, "logbook.add(b);").replace(
        "static void report_kernel", code+"static void report_kernel"))


def build(label):
    for probe in (True,False):
        base = directory(label,probe)
        base.mkdir(exist_ok=True)
        root = Path("." if label == "after" else "build/attention-base/lib")
        for tree in ("std", "runtime"):
            shutil.copytree(root / tree, base / tree, dirs_exist_ok=True)
        shutil.copy2("build/tinfold",base/"tinfold")
        src = base/"attention.tin"
        src.write_text(program(label == "after"))
        if probe:
            deferred_trace(base/"runtime/tensor-policy.h")
            instrument(base/"runtime/tinfold-rt.c")
        flags = ["--tensor-test"] if probe else []
        subprocess.run([base/"tinfold","build","--release",*flags,"-o",base/"run",src],check=True)


def measure(label,policy,model,n):
    key,value = POLICIES[policy]
    env = {k:v for k,v in os.environ.items() if not k.startswith(PREFIX)}
    env[PREFIX+key] = value
    layers,h,kv,w,_,shared = MODELS[model]
    args = [str(i) for i in (layers,h,kv,w,n,shared)]
    res = subprocess.run([directory(label,True)/"run",*args],env=env,capture_output=True,text=True)
    assert not res.returncode, (args,policy,label,res.stderr[-500:])
    paths = re.findall(r"tensor completed=(\w+)",res.stderr)
    assert len(paths) == 16*(1 if label == "after" else 2*kv), (args,label,paths)
    if key == "FORCE":
        assert set(paths) == {value}
    samples = re.findall(r"sample (\d+) (\d+)",res.stderr)
    times = list(map(int,res.stdout.split()))
    assert len(samples) == 4 and len(times) == 17
    return ["+".join(sorted(set(paths))),*times[:2],statistics.median(times[2:]),
            max(times[2:]),*(s[0] for s in samples),samples[-1][1],
            (directory(label,False)/"run").stat().st_size]


def run():
    with open("build/attention.csv","w") as f:
        writer = csv.writer(f,lineterminator="\n")
        writer.writerow("trial,model,positions,policy,version,paths,init_ns,first_ns,p50_ns,p95_ns,init_rss,first_rss,repeat_rss,retained_rss,peak_rss,binary_bytes".split(","))
        for trial in range(3):
            for model, dims in MODELS.items():
                for n in (128,dims[4]//2,dims[4]):
                    for policy in POLICIES:
                        for label in (("before","after") if trial%2 == 0 else ("after","before")):
                            writer.writerow([trial,model,n,policy,label,*measure(label,policy,model,n)])
                            f.flush()


if __name__ == "__main__":
    if sys.argv[1] == "run":
        run()
    else:
        build(sys.argv[1])
