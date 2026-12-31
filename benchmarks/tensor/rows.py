"""Build private before/after probes and uninstrumented size comparisons."""
from pathlib import Path
import csv
import os
import re
import shutil
import statistics
import subprocess
import sys

import attention
from expressions import HERE, instrument
from run import POLICIES, PREFIX

# FFN, hidden, head, rotary widths
WIDTHS = {"SmolLM2":(1536,576,64,64),"TinyMoE":(768,384,48,48),"NanoWhale":(640,320,96,32)}
BASE = ("loop","staged")
FUSION = ("separate","together","fused")
ATTN = ("staged","resident")


def attention_program(resident):
    src = attention.program(True)
    if not resident:
        return src
    start = src.index("    times[0]")
    setup = """
    q := r.upload(&query,1,h*w)!;
    raw: &Slice[f32] = &cache;
    k := r.upload(raw[..size],n,kv*w)!;
    v := r.upload(raw[size..],n*(1-shared),kv*w)!;
    scores := r.zeros(h,n)!;
    out := r.zeros(1,h*w)!;
    readback := vec.alloc[f32](h*w)!;
"""
    src = src[:start]+setup+src[start:]
    body = """        if shared == 1 {
            r.attention(shape,n-1,&q,&k,&k,&!scores,&!out)!;
        } else {
            r.attention(shape,n-1,&q,&k,&v,&!scores,&!out)!;
        }
        r.download(&out,&!readback)!;"""
    src = src.replace("        a.grouped(shape,n-1,&query,keys,values,&!y)!;",body)
    return 'import r "ml:tensor/resident"\n'+src.replace("if y[i]", "if readback[i]")


OUTPUTS = """
    normalized := vec.alloc[f32](m*hidden)!;
    probs := vec.alloc[f32](m*hidden)!;
    rotated := vec.alloc[f32](m*width)!;"""
LOOP = OUTPUTS+"""
    one := vec.alloc[f32](n)!;
    small := vec.alloc[f32](hidden)!;
    rot := vec.alloc[f32](rotary)!;"""
REPEAT = """
        for i in 0..m {
            base := i*n;
            x := data[base..base+hidden];
            d.rms_norm_into(x,data[..hidden],0.00001,&!small)!;
            for j in 0..hidden { normalized[i*hidden+j] = small[j]; }
            d.softmax_into(x,&!small)!;
            for j in 0..hidden { probs[i*hidden+j] = small[j]; }
            off := base+width-rotary;
            table := data[base..base+rotary/2];
            d.rope_into(data[off..off+rotary],table,table,&!rot)!;
            for j in 0..width-rotary { rotated[i*width+j] = data[base+j]; }
            for j in 0..rotary { rotated[i*width+width-rotary+j] = rot[j]; }
            row := data[base..base+n];
            d.swiglu_into(row,row,&!one)!;
            for j in 0..n { output[base+j] = one[j]; }
        }"""
BATCH = OUTPUTS+"""
    x := t.view2[f32](data,m,hidden,n)!;
    y := t.row_major_mut[f32](&!normalized,m,hidden)!;
    soft := t.row_major_mut[f32](&!probs,m,hidden)!;
    head := t.view2[f32](data,m,width,n)!;
    rot := t.row_major_mut[f32](&!rotated,m,width)!;
    table := t.view2[f32](data,m,rotary/2,n)!;
    gate := t.row_major[f32](data,m,n)!;
    out := t.row_major_mut[f32](&!output,m,n)!;"""
APPLY = """
        b.rms_norm_into(x,data[..hidden],0.00001,y)!;
        b.softmax_into(x,soft)!;
        b.rope_into(head,table,table,0,width-rotary,rot)!;
        b.swiglu_into(gate,gate,out)!;"""


def source(label):
    if label in ATTN:
        return attention_program(label=="resident")
    header = (HERE/"native.tin").read_text().split("fun product(")[0]
    header = re.sub(r"^import (r|bytes|p) .*\n","",header,flags=re.M)
    header += 'import d "ml:tensor/decoder"\nimport num "std:num"\n'
    read = """
    check := vec.alloc[f32](hidden)!;
    rotation := vec.alloc[f32](rotary)!;
    for i in 0..m {
        base := i*n;
        row := data[base..base+hidden];
        d.rms_norm_into(row,data[..hidden],0.00001,&!check)!;
        for j in 0..hidden { if normalized[i*hidden+j]!=check[j] { @panic("norm"); } }
        d.softmax_into(row,&!check)!;
        for j in 0..hidden { if probs[i*hidden+j]!=check[j] { @panic("softmax"); } }
        off := base+width-rotary;
        tab := data[base..base+rotary/2];
        d.rope_into(data[off..off+rotary],tab,tab,&!rotation)!;
        for j in 0..width-rotary { if rotated[i*width+j]!=data[base+j] { @panic("prefix"); } }
        for j in 0..rotary { if rotated[i*width+width-rotary+j]!=rotation[j] { @panic("rope"); } }
    }"""
    if label=="loop":
        setup,call = LOOP,REPEAT
    elif label=="batch":
        header += 'import b "ml:tensor/batch"\n'
        setup,call = BATCH,APPLY
    else:
        header += 'import r "ml:tensor/resident"\n'
        setup = "gate := r.upload(data,m,n)!;\n    dst := r.zeros(m,n)!;"
        call = "r.swiglu_into(&gate,&gate,&!dst)!;"
        read = "r.download(&dst,&!output)!;"
    body = (HERE/"rows.tin.inc").read_text()
    return header+body.replace("// SETUP",setup).replace("// CALL",call).replace("// READ",read)


def replace_once(src, old, new):
    if src.count(old)!=1:
        raise ValueError(f"expected one benchmark patch site for {old!r}")
    return src.replace(old,new)


def split_pass(base, separate):
    shader=base/"runtime/tensor-rows.metal"
    patched=replace_once(shader.read_text(),
        "    uint op=d[0], n=d[1];", "    uint op=d[0], n=d[1];\n    if (op==281) { out[i]=x[i]*b[i]; return; }"
    )
    shader.write_text(replace_once(patched,"out[i]=gate*b[i];","out[i]=op==280 ? gate : gate*b[i];"))
    header = base/"runtime/tensor-rows-metal.h"
    src = header.read_text()
    a = src.index("  if (!encode_rows(cmd, plan")
    b = src.index("  if (bound && !publish",a)
    wait = "if (!row_submit(cmd)) return false; cmd=[queue commandBuffer];" if separate else ""
    split = """
  if (!encode_rows(cmd,plan,280,inputs[0],inputs[1],nil,buffers[0])) return false;
  WAIT
  if (!encode_rows(cmd,plan,281,buffers[0],inputs[1],nil,buffers[3])) return false;
""".replace("WAIT",wait)
    header.write_text(replace_once(src[:a]+split+src[b:],"bound ? 0 : count, bound ? 0 : side","count, bound ? 0 : side"))


def directory(label,probe):
    return Path("build")/("rows-"+label+("-probe" if probe else "-release"))


def build(label):
    for probe in (True,False):
        base=directory(label,probe)
        base.mkdir(exist_ok=True)
        root=Path("build/rows-base/lib") if label in BASE else Path(".")
        for tree in ("std", "runtime"):
            shutil.copytree(root / tree, base / tree, dirs_exist_ok=True)
        shutil.copy2("build/tinfold",base/"tinfold")
        if label in FUSION[:2]:
            split_pass(base,label=="separate")
        if probe:
            attention.deferred_trace(base/"runtime/tensor-policy.h")
            rt=base/"runtime/tinfold-rt.c"
            instrument(rt)
            rt.write_text(rt.read_text().replace("CLOCK_MONOTONIC); measure_pools()","CLOCK_UPTIME_RAW); measure_pools()"))
        path=base/"run.tin"
        path.write_text(source(label))
        subprocess.run([base/"tinfold","build","--release",*(["--tensor-test"] if probe else []),
                        "-o",base/"run",path],check=True)


def cases(kind):
    for model,(_,h,kv,w,n,shared) in attention.MODELS.items():
        if kind=="attention":
            yield model,n,(1,h,kv,w,n,shared)
        else:
            for m in (1,128,n):
                yield model,m,(m,*WIDTHS[model])


def measure(label,args,policy):
    clean={k:v for k,v in os.environ.items() if not k.startswith(PREFIX)}
    key,value=POLICIES[policy]
    res=subprocess.run([directory(label,True)/"run",*map(str,args)],
                       env={**clean,PREFIX+key:value},capture_output=True,text=True)
    assert res.returncode==0,(label,args,policy,res.stderr[-600:])
    paths=re.findall(r"tensor completed=(\w+)",res.stderr)
    samples=re.findall(r"sample (\d+) (\d+)",res.stderr)
    times=list(map(int,res.stdout.split()))
    assert len(samples)==4 and len(times)==17,res
    if label in ATTN or (policy=="gpu" and label!="loop"):
        assert len(paths)==(64 if label=="batch" else 16),res
        if key=="FORCE": assert set(paths)=={value},res
    return ["+".join(sorted(set(paths))) or "host",times[0],times[1],statistics.median(times[2:]),
            *(s[0] for s in samples),samples[-1][1],(directory(label,False)/"run").stat().st_size]


def sweep(kind):
    labels={"attention":ATTN,"batch":("loop","batch"),"fusion":FUSION}[kind]
    with (HERE/"results"/("rows-"+kind+".csv")).open("w") as f:
        writer=csv.writer(f,lineterminator="\n")
        writer.writerow("trial,model,rows,policy,version,path,init_ns,first_ns,repeat_ns,init_rss,first_rss,repeat_rss,retained_rss,peak_rss,binary_bytes".split(","))
        for trial in range(3):
            for model,m,args in cases(kind):
                for policy in POLICIES:
                    for label in (labels if trial%2==0 else labels[::-1]):
                        if kind=="fusion" and policy!="gpu" and label!="fused":
                            continue
                        writer.writerow([trial,model,m,policy,label,*measure(label,args,policy)])
                        f.flush()


if __name__=="__main__":
    action=sys.argv[1]
    if action=="run":
        sweep(sys.argv[2])
    else:
        build(action)
