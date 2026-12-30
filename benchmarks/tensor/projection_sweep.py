"""Build the native scheduler probe and run all model dimensions."""
import subprocess

from decode import SHAPES, HERE
from run import build


if __name__ == "__main__":
    build("projection_sweep")
    shapes = "".join(f"{k} {n} {int(model == 'SmolLM2')}\n"
                     for model, pairs in SHAPES.items() for k,n in pairs)
    with (HERE/"results/projection_sweep.csv").open("w") as f:
        subprocess.run(["build/projection_sweep"], input=shapes, text=True, stdout=f, check=True)
