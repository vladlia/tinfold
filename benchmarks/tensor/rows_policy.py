"""Compare production runtime controls with the seven test masks."""
import os
import re
import subprocess
from pathlib import Path

from rows import HERE, POLICIES, PREFIX, cases, source


def run(exe,args,env):
    result=subprocess.run([exe,*map(str,args)],env=env,text=True,capture_output=True,check=True)
    return re.findall(r"tensor (?:completed=|path=(?=rows-host-))([\w-]+)",result.stderr)


def check(label,kind):
    count=6 if kind=="attention" else 5
    header='import bytes "std:bytes"\nimport cfg "ml:tensor/config"\n'
    program=source(label).replace("fun main() {", f"fun main() {{\n    name := env.arg({count})!;\n    set_policy(&name);")
    src=Path("build/rows-policy.tin")
    probe=Path("build/rows-mask")
    src.write_text(source(label))
    subprocess.run(["build/tinfold","build","--release","--tensor-test","-o",probe,src],check=True)
    controls=(HERE/"native_policy.tin.inc").read_text().replace("cfg.Trace.Backend","cfg.Trace.Bindings")
    src.write_text(header+program+controls)
    exe=Path("build/rows-policy")
    subprocess.run(["build/tinfold","build","--release","-o",exe,src],check=True)
    clean={k:v for k,v in os.environ.items() if not k.startswith(PREFIX)}
    for model,m,args in cases(kind):
        if kind!="attention" and m!=128:
            continue
        for policy,(key,value) in POLICIES.items():
            by_env=run(probe,args,{**clean,PREFIX+"BINDINGS":"1",PREFIX+key:value})
            by_api=run(exe,(*args,policy),clean)
            assert by_api and by_env==by_api,(label,model,policy,by_env,by_api)
            assert len(by_api)==(64 if label=="batch" else 16)
            if policy=="gpu":
                assert set(by_api)=={"gpu"}
            elif kind!="attention":
                workers=[int(p.split("-")[-1]) for p in by_api if p.startswith("rows-host-")]
                assert len(workers)==len(by_api), (label,policy,workers)
                assert (max(workers)==1)==(policy=="scalar"), (label,policy,workers)
            print(label,model,policy,by_api[0])


if __name__=="__main__":
    check("resident","attention")
    check("batch","batch")
    check("fused","fusion")
