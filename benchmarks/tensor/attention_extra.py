"""Run the chunk, online and explicit-prefix checks after attention.py after."""
import csv
import os
import statistics
import subprocess

from attention import MODELS, HERE, directory
from run import build, PREFIX, POLICIES


def native(name):
    build("attention_"+name)
    shapes = "".join(f"{model} {h} {kv} {w} {n} {shared}\n"
                     for model,(_,h,kv,w,n,shared) in MODELS.items())
    with (HERE/"results"/f"attention-{name}.csv").open("w") as f:
        subprocess.run(["build/attention_"+name], input=shapes, text=True, stdout=f, check=True)


def views():
    base = directory("after",True)
    src = base/"views.tin"
    body = (HERE/"native.tin").read_text()
    src.write_text((HERE/"attention_views.tin").read_text()+"\n"+body[body.index("fun report("):body.index("fun product(")])
    subprocess.run([base/"tinfold","build","--release","--tensor-test","-o",base/"views",src],check=True)
    clean = {k:v for k,v in os.environ.items() if not k.startswith(PREFIX)}
    with (HERE/"results/attention-views.csv").open("w") as f:
        writer = csv.writer(f,lineterminator="\n")
        writer.writerow(["model","positions","policy","scratch_bytes","first_us","median_us","rows_per_second"])
        for model,(_,h,kv,w,n,shared) in MODELS.items():
            for policy,(key,val) in POLICIES.items():
                args = list(map(str,(h,kv,w,n,shared)))
                res = subprocess.run([base/"views",*args],text=True,capture_output=True,
                                     env={**clean,PREFIX+key:val},check=True)
                times = list(map(int,res.stdout.split()))
                assert len(times)==17
                repeat = statistics.median(times[2:])
                writer.writerow([model,n,policy,4*(3*h*w+h*n+6),times[1]/1000,repeat/1000,round(3e9/repeat,2)])


if __name__ == "__main__":
    views()
    native("online")
    native("chunks")
