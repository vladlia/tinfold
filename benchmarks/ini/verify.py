"""Compare both formats to Rust ryu, including edge inputs in the public fmt API."""
from decimal import Decimal
from pathlib import Path
import struct
import subprocess


def patterns():
    values = set()
    for width, frac, exp, code in [(32, 23, 8, 'f'), (64, 52, 11, 'd')]:
        mask = (1 << width) - 1
        bits = {0, 1, 2, 3, mask, 1 << (width - 1)}
        for e in range(1 << exp):
            bits.update(((e << frac) + i) & mask for i in (-1, 0, 1))
        for n in range(-324, 309):
            try:
                raw = struct.pack('>' + code, float('1e' + str(n)))
            except OverflowError:
                continue
            bits.add(int.from_bytes(raw, 'big'))
        for n in [140737488355328.125, 140737488355328.375, 0.125, 0.375, 1.25, 1.75]:
            bits.add(int.from_bytes(struct.pack('>' + code, n), 'big'))
        values.update(bits)
    return sorted(values)


def outputs(lang, args):
    result = subprocess.check_output(['./ini-' + lang, *args], text=True)
    return result.splitlines()[:-1]


def verify(args, count):
    tin, rust = (outputs(lang, args) for lang in ('tin', 'rust'))
    assert len(tin) == len(rust) == 2 * count
    for i, (a, b) in enumerate(zip(tin, rust)):
        if a != b:
            x, y = Decimal(a), Decimal(b)
            assert x == y and x.is_signed() == y.is_signed(), (args, i, a, b)
    print(len(tin), args[0], 'outputs matched')


edges = patterns()
Path('edges').write_text(''.join(f'{n}\n' for n in edges))
verify(['verify', '100000', 'typed.ini'], 100000)
verify(['edges', '1', 'edges'], len(edges))
