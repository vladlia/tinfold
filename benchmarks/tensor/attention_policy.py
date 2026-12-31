"""Check runtime masks against the seven environment policies on the same host."""
import os
import re
import subprocess
from pathlib import Path

from attention import MODELS, POLICIES, PREFIX, program


def policy_source():
    names = {"gpu":"Gpu","scalar":"Scalar","sme":"Sme2","sme2":"Sme2","all":"Auto"}
    calls = []
    for i,(key,value) in enumerate(POLICIES.values()):
        paths = ", ".join("t.Backend."+names[v] for v in value.split(","))
        allow = "["+paths+"]" if key == "ALLOW" else "[t.Backend.Auto]"
        deny = "["+paths+"]" if key == "DENY" else "[]"
        force = paths if key == "FORCE" else "t.Backend.Auto"
        calls.append(f"    if mode == {i} {{ cfg.configure({allow},{deny},{force},cfg.Trace.Backend)!; }}")
    return 'import cfg "ml:tensor/config"\n'+program(True).replace(
        "fun main() {","fun main() {\n    mode := dimension(6);\n"+"\n".join(calls))


def run(args,mode,env):
    result = subprocess.run(["build/attention-policy",*args,str(mode)],env=env,
                            capture_output=True,text=True,check=True)
    paths = re.findall(r"tensor completed=(\w+)",result.stderr)
    assert len(paths)==16
    return paths


if __name__ == "__main__":
    src = Path("build/attention-policy.tin")
    src.write_text(policy_source())
    subprocess.run(["build/tinfold","build","--release","--tensor-test",
                    "-o","build/attention-policy",src],check=True)
    clean = {k:v for k,v in os.environ.items() if not k.startswith(PREFIX)}
    for model,(layers,h,kv,w,_,shared) in MODELS.items():
        args = list(map(str,(layers,h,kv,w,128,shared)))
        for i,(policy,(key,value)) in enumerate(POLICIES.items()):
            by_env = run(args,len(POLICIES),{**clean,PREFIX+key:value})
            by_code = run(args,i,clean)
            assert by_env == by_code, (policy,by_env,by_code)
            print(model,policy,by_code[0])
