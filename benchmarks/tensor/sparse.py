"""Build and compare individual and grouped expert projection pipelines."""
import csv
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys

from attention import deferred_trace
from expressions import HERE, instrument
from run import POLICIES, PREFIX

ROUTED = [(model,m,k,n,e,skew)
          for model,k,n,e in (("TinyMoE",384,768,8),("NanoWhale",320,640,4))
          for m,skew in ((1,0),(16,0),(16,1))]

BEFORE = dict(IMPORTS="", SETUP="temp := vec.alloc[f32](m*n)!;", SELECT="""
            pair[0] = 0;
            pair[1] = 1;
            if row[1] > row[0] { pair[0] = 1; pair[1] = 0; }
            for e in 2..count {
                if row[e] > row[pair[0]] {
                    pair[1] = pair[0];
                    pair[0] = e;
                } else if row[e] > row[pair[1]] { pair[1] = e; }
            }""", BUCKET="""
            if rows == 0 { continue; }
            for i in 0..rows {
                for j in 0..k { input[i*k+j] = tokens[ids[offset+i]*k+j]; }
            }
            a := t.row_major[f32](&input,rows,k)!;
            b := p.rhs_view[t.Block](&weights[e]);
            c := t.row_major_mut[f32](&!temp,rows,n)!;
            tensor c[i,j] { dot(d) { a[i,d], b[d,j] } }!;
            for i in 0..rows {
                for j in 0..n {
                    target := ids[offset+i]*n+j;
                    output[target] = output[target]+scales[offset+i]*temp[i*n+j];
                }
            }""", RUN="")

AFTER = dict(IMPORTS='''import sel "ml:tensor/select"
import ix "ml:tensor/indexed"
import g "ml:tensor/grouped"''', SETUP="""
    jobs := vec.alloc[g.Job](count)!;
    temp := vec.alloc[f32](m*2*n)!;
    src := t.row_major[f32](&tokens,m,k)!;
    x := t.row_major_mut[f32](&!input,m*2,k)!;
    y := t.row_major_mut[f32](&!temp,m*2,n)!;
    dst := t.row_major_mut[f32](&!output,m,n)!;""",
             SELECT="sel.top_k_into(row,&!pair)!;",
             BUCKET="jobs[e] = g.Job {weight=e,input=offset,output=offset,rows};",
             RUN="""ix.gather(src,&ids,x)!;
        g.product(t.shared(&x),&weights,&jobs,y)!;
        ix.scatter_add(t.shared(&y),&ids,&scales,dst)!;""")


def directory(label, probe):
    return Path("build") / ("sparse-"+label+("-probe" if probe else "-release"))


def source(label):
    src = (HERE/"sparse.tin.inc").read_text()
    for key, code in (BEFORE if label == "before" else AFTER).items():
        src = src.replace("// "+key,code)
    if label in ("copy","packed"):
        src = src.split("fun expert(")[0] + (HERE/"embedding.tin.inc").read_text()
        src = 'import fs "std:fs"\nimport s "std:simd"\n'+src
        copy = """
    data := vec.alloc[f32](k*n)!;
    for i in 0..words.len {
        bits := @cast(u32,words[i]) << 16;
        data[i] = s.to_array(s.from_bits([bits;4]))[0];
    }
    table := t.row_major[f32](&data,n,k)!;"""
        lookup = "ix.gather_projection(&weights,&ids,dst)!;"
        if label == "copy":
            lookup = "ix.gather(table,&ids,dst)!;"
        src = src.replace("// COPY",copy if label=="copy" else "").replace("// LOOKUP",lookup)
    return src


def build(label):
    src = source(label)
    for probe in (True, False):
        base = directory(label,probe)
        base.mkdir(exist_ok=True)
        root = Path("build/sparse-base/lib" if label == "before" else ".")
        for tree in ("std", "runtime"):
            shutil.copytree(root / tree, base / tree, dirs_exist_ok=True)
        shutil.copy2("build/tinfold",base/"tinfold")
        if label == "control":
            # Isolate the grouped selector from direct output and routing changes.
            header = base/"runtime/tensor-panels.h"
            code = header.read_text()
            assert code.count("if (grouped &&") == 1
            header.write_text(code.replace("if (grouped &&","if (false && grouped &&"))
        if probe:
            deferred_trace(base/"runtime/tensor-policy.h")
            runtime = base/"runtime/tinfold-rt.c"
            instrument(runtime)
            # CLOCK_MONOTONIC rounds short lookups to whole microseconds here.
            runtime.write_text(runtime.read_text().replace(
                "CLOCK_MONOTONIC); measure_pools()", "CLOCK_UPTIME_RAW); measure_pools()"))
            if label in ("copy","packed"):
                text = runtime.read_text()
                for tick in (35,34,4,2):
                    text = text.replace(f"tick != {tick} ",f"tick != {tick+3} ").replace(
                        f"tick != {tick})",f"tick != {tick+3})")
                runtime.write_text(text)
        path = base/"run.tin"
        path.write_text(src)
        flags = ["--tensor-test"] if probe else []
        subprocess.run([base/"tinfold","build","--release",*flags,"-o",base/"run",path],check=True)


def measure(label, policy, args):
    key,value = POLICIES[policy]
    env = {k:v for k,v in os.environ.items() if not k.startswith(PREFIX)}
    env[PREFIX+key] = value
    res = subprocess.run([directory(label,True)/"run",*map(str,args)],env=env,capture_output=True,text=True)
    assert res.returncode == 0, (label,policy,args,res.stderr[-500:])
    paths = re.findall(r"tensor completed=(\w+)",res.stderr)
    if label in ("before","after","control"):
        assert paths and len(paths)%16==0 and (key!="FORCE" or set(paths)=={value}),res
    samples = re.findall(r"sample (\d+) (\d+)",res.stderr)
    times = list(map(int,res.stdout.split()))
    assert len(samples)==4 and len(times)==(20 if label in ("copy","packed") else 17),res
    return ["+".join(sorted(set(paths))) or "host",times[0],times[1],statistics.median(times[2:17]),
            *(s[0] for s in samples),samples[-1][1],(directory(label,False)/"run").stat().st_size,*times[17:]]


def run(embedding):
    name = "embedding" if embedding else "sparse"
    cases = [("SmolLM2",m,576,49152,0,0) for m in (1,16)] if embedding else ROUTED
    if embedding:
        pattern = b"".join((0x3f80+i).to_bytes(2,"little") for i in range(127))
        length = 576*49152*2
        Path("build/sparse-embedding.bf16").write_bytes((pattern*(length//len(pattern)+1))[:length])
    labels = ("copy","packed") if embedding else ("before","after")
    with (HERE/"results"/(name+".csv")).open("w") as f:
        writer = csv.writer(f,lineterminator="\n")
        columns = "trial,model,m,k,n,experts,skew,policy,version,path,init_ns,first_ns,repeat_ns,init_rss,first_rss,repeat_rss,retained_rss,peak_rss,binary_bytes"
        if embedding:
            columns += ",read_ns,decode_ns,pack_ns"
        writer.writerow(columns.split(","))
        for trial in range(3):
            for model,m,k,n,e,skew in cases:
                args = (m,k,n) if embedding else (m,k,n,e,skew)
                for policy in POLICIES:
                    for label in (labels if trial%2==0 else labels[::-1]):
                        writer.writerow([trial,model,m,k,n,e,skew,policy,label,*measure(label,policy,args)])
                        f.flush()


def policies():
    src = Path("build/sparse-policy.tin")
    program = source("after").replace("fun main() {", "fun main() {\n    name := env.arg(5)!;\n    set_policy(&name);")
    src.write_text('import bytes "std:bytes"\nimport cfg "ml:tensor/config"\n' +
                   program + (HERE/"native_policy.tin.inc").read_text())
    subprocess.run(["build/tinfold","build","--release","-o","build/sparse-policy",src],check=True)
    clean = {k:v for k,v in os.environ.items() if not k.startswith(PREFIX)}
    for _,m,k,n,e,skew in ROUTED:
        args = list(map(str,(m,k,n,e,skew)))
        for policy,(key,value) in POLICIES.items():
            paths = []
            for exe,extra,env in ((directory("after",True)/"run",[],{**clean,PREFIX+key:value}),
                                  ("build/sparse-policy",[policy],clean)):
                res = subprocess.run([exe,*args,*extra],env=env,check=True,capture_output=True,text=True)
                paths.append(re.findall(r"tensor completed=(\w+)",res.stderr))
            assert paths[0] and paths[0]==paths[1],(args,policy,paths)
            print(k,m,skew,policy,paths[0][0])


def boundaries():
    # Two active experts give each bucket exactly m rows. The control is
    # the same grouped binary with the short-bucket selector disabled.
    cases = [(m,k,n,e,skew) for _,m,k,n,e,skew in ROUTED]
    for m,k,n in ((2,255,512),(2,256,512),(2,512,255),(2,512,256),
                  (1,511,512),(1,512,512),(2,1024,1024),(2,1024,1025),
                  (15,320,640),(16,320,640)):
        cases.append((m,k,n,2,0))
    with (HERE/"results/sparse-dispatch.csv").open("w") as f:
        writer = csv.writer(f,lineterminator="\n")
        writer.writerow("trial,m,k,n,experts,skew,version,path,first_ns,repeat_ns".split(","))
        for trial in range(5):
            for args in cases:
                for label in (("after","control") if trial%2 else ("control","after")):
                    path,_,first,repeat,*_ = measure(label,"auto",args)
                    writer.writerow([trial,*args,label,path,first,repeat])


if __name__ == "__main__":
    action = sys.argv[1]
    if action == "boundaries":
        boundaries()
    elif action == "policies":
        policies()
    elif action in ("run","embedding"):
        run(action=="embedding")
    else:
        build(action)
