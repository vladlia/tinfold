"""Check compiled FP32 exponential bits against a binary64 reference."""
import math
from pathlib import Path
import struct
import subprocess
import sys

compiler = sys.argv[1] if len(sys.argv) > 1 else "build/release2/tinfold"
src = Path("build/tensor_exp.tin")
src.write_text("""
import n "ml:tensor/normalize"
import s "std:simd"
import io "std:io"
import strbuf "std:strbuf"

fun main() {
    for i in 0..197633 {
        x:=@cast(f32,i)/1024.0-104.0;
        y:=n.exp(x);
        with arena scratch {
            text:=strbuf.new();
            strbuf.push_dec[u32](&!text,s.to_bits(s.splat(y))[0]);
            io.println(strbuf.as_slice(&text))!;
        }
    }
}
""")
subprocess.run([compiler, "build", "--release", "-o", "build/tensor_exp", src], check=True)
actual = subprocess.check_output(["build/tensor_exp"], text=True).splitlines()
assert len(actual) == 197633
worst = 0
for i, bits in enumerate(actual):
    x = i / 1024 - 104
    try:
        ref, = struct.unpack("<I", struct.pack("<f", math.exp(x)))
    except OverflowError:
        ref = 0x7f800000
    delta = abs(int(bits) - ref)
    assert delta <= 2, (x, int(bits), ref, delta)
    worst = max(delta, worst)
print(len(actual), "samples, maximum observed error", worst, "ULP")
