"""Exercise the recorder and replay wire protocol without a window server."""
import argparse
import os
from pathlib import Path
import select
import struct
import subprocess
import tempfile
import time


def words(*values):
    return struct.pack("<" + "Q" * len(values), *values)


def unpack(data, count, offset=0):
    return struct.unpack_from("<" + "Q" * count, data, offset)


def record(sequence, op, ident=0, arena=0, address=0, size=0, site=0):
    return words(sequence, sequence * 1000, ident, arena, address, size, site, op)


def receive(pipe):
    ready, _, _ = select.select([pipe], [], [], 5)
    assert ready, "engine response timed out"
    prefix = pipe.read(8)
    assert len(prefix) == 8, "engine closed its output"
    (size,) = unpack(prefix, 1)
    data = pipe.read(size)
    assert len(data) == size
    return data


def metadata(pipe):
    events, low, high, complete, consumed, count = unpack(receive(pipe), 6)
    return events, low, high, complete, consumed, count


def map_metadata(payload, rows):
    offset = 48
    for _ in range(rows):
        (size,) = unpack(payload, 1, offset)
        offset += 8 + size
    (count,) = unpack(payload, 1, offset)
    raw = payload[offset + 8:]
    assert len(raw) == (count + rows) * 16
    spans = list(struct.iter_unpack("<QQ", raw[:count * 16]))
    nesting = list(struct.iter_unpack("<QQ", raw[count * 16:]))
    return spans, nesting


def frame(engine, event, rows, low, high):
    engine.stdin.write(words(40, event, 1, rows, low, high))
    engine.stdin.flush()
    data = receive(engine.stdout)
    rectangles, events = unpack(data, 2)
    assert len(data) == 16 + rectangles * 32 + events * 56
    return [unpack(data, 4, 16 + offset * 32) for offset in range(rectangles)]


def read_label(data, offset):
    (size,) = unpack(data, 1, offset)
    start = offset + 8
    return data[start:start + size].decode(), start + size


def inspect(engine, event, row, address):
    engine.stdin.write(words(1, event, row, address, 0, 0))
    engine.stdin.flush()
    data = receive(engine.stdout)
    found, release = unpack(data, 2)
    if not found:
        assert data == words(0, 0)
        return None
    assert found == 1
    ident, arena, start, end = unpack(data, 4, 16)
    owner, offset = read_label(data, 48)
    events = []
    for _ in range(2 if release else 1):
        sequence, operation, elapsed = unpack(data, 3, offset)
        source, offset = read_label(data, offset + 24)
        events.append((sequence, operation, elapsed, source))
    assert offset == len(data) and (not release or release == events[-1][0])
    return ident, arena, start, end, owner, events


def append(engine, data):
    engine.stdin.write(words(0, len(data), 0, 0, 0, 0) + data)
    engine.stdin.flush()
    return metadata(engine.stdout)


def close_engine(engine):
    engine.stdin.close()
    assert engine.wait(timeout=5) == 0


def synthetic(replay, directory):
    path = directory / "reuse.tfmem"
    base = 0x7C0000123400
    source = b"fixture.tin"
    header = b"TFMEM001" + words(1, 2, len(source)) + source + words(0, 0, 0, 5 << 12 | 16)
    initial = (
        record(1, 0, 1, address=base, size=128, site=1)
        + record(2, 2, 2, 2, site=1)
        + record(3, 3, 2, 2, base + 96, 32)
    )
    tail = (
        record(4, 1, 1, address=base, size=128, site=1)
        + record(5, 0, 3, address=base + 32, size=32)
        + record(6, 5, 2, 2)
        + record(7, 255)
    )
    path.write_bytes(header + initial + tail[:32])
    low, high = base, base + 128
    with subprocess.Popen([replay, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as engine:
        assert metadata(engine.stdout) == (3, low, high, 0, len(header + initial), 2)
        heap, arena = (0, low, high, 1), (1, base + 96, high, 1)
        assert frame(engine, 3, 2, low, high) == [heap, arena]
        assert append(engine, tail) == (6, low, high, 1, len(header + initial + tail), 2)
        assert frame(engine, 6, 2, low, high) == [
            (0, low, high, 0), (1, base + 96, high, 0), (0, base + 32, base + 64, 1)
        ]
        assert frame(engine, 3, 2, low, high) == [heap, arena]
        assert frame(engine, 0, 2, low, high) == []
        assert inspect(engine, 6, 0, base + 48) == (
            3, 0, base + 32, base + 64, "Heap", [(5, 0, 4000, "Unknown")]
        )
        assert inspect(engine, 6, 0, base + 64) == (
            1, 0, low, high, "Heap", [(1, 0, 0, "fixture.tin:5:16"), (4, 1, 3000, "fixture.tin:5:16")]
        )
        assert inspect(engine, 6, 1, base + 96) == (
            2, 2, base + 96, high, "fixture.tin:5:16", [(3, 3, 2000, "Unknown"), (6, 5, 5000, "Unknown")]
        )
        assert inspect(engine, 0, 0, base) is None
        assert inspect(engine, 6, 0, high) is None
        assert frame(engine, 5, 1, base + 32, base + 48) == [
            (0, low, high, 0), (0, base + 32, base + 64, 1)
        ]
        close_engine(engine)


def compressed_addresses(replay, directory):
    path = directory / "spans.tfmem"
    base = 0x10000
    nearby = base + 4096
    far = 0x7C0000123400
    header = b"TFMEM001" + words(0, 0)
    path.write_bytes(header + record(1, 0, 1, address=base, size=128)
                     + record(2, 0, 2, address=nearby, size=64)
                     + record(3, 0, 3, address=far, size=256))
    with subprocess.Popen([replay, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as engine:
        assert map_metadata(receive(engine.stdout), 1)[0] == [(base, nearby + 64), (far, far + 256)]
        tail = record(4, 1, 1, address=base, size=128) + record(5, 255)
        engine.stdin.write(words(0, len(tail), 0, 0, 0, 0) + tail)
        engine.stdin.flush()
        assert map_metadata(receive(engine.stdout), 1)[0] == [(base, nearby + 64), (far, far + 256)]
        close_engine(engine)


def outgrown_chunk(replay, directory):
    """A vector's old storage ends with its chunk, not with the arena."""
    path = directory / "outgrown.tfmem"
    base, moved = 0x7C0000100000, 0x7C0000200000
    path.write_bytes(
        b"TFMEM001" + words(0, 0)
        + record(1, 2, 1, 1)
        + record(2, 0, 2, 1, base, 128)
        + record(3, 3, 1, 1, base, 96)
        + record(4, 3, 1, 1, base + 96, 32)
        + record(5, 0, 3, 1, moved, 256)
        + record(6, 3, 1, 1, moved, 192)
        + record(7, 1, 2, 1, base, 128)
        + record(8, 1, 3, 1, moved, 256)
        + record(9, 5, 1, 1)
        + record(10, 255)
    )
    with subprocess.Popen([replay, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as engine:
        assert metadata(engine.stdout)[0] == 9
        live = lambda event: [rect[1] for rect in frame(engine, event, 2, base, moved + 256)
                              if rect[0] == 1 and rect[3]]
        assert live(6) == [base, base + 96, moved]
        assert live(7) == [moved]
        assert inspect(engine, 7, 1, base + 100)[5][-1][:2] == (7, 1)
        assert live(8) == []
        close_engine(engine)


def scope_tree(replay, directory):
    path = directory / "tree.tfmem"
    name = b"tree.tin"
    header = b"TFMEM002" + words(1, 4, len(name)) + name + words(0, 0, 0, 4 << 12, 0, 8 << 12, 0, 12 << 12)
    path.write_bytes(header + record(1, 2, 1, 1, site=1) + record(2, 5, 1, 1)
                     + record(3, 2, 2, 2, site=2))
    with subprocess.Popen([replay, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as engine:
        assert map_metadata(receive(engine.stdout), 3)[1] == [(0, 0), (0, 0), (0, 0)]
        nested = (record(4, 2, 3, 3, address=2, site=3) + record(5, 2, 4, 4, address=3, site=1)
                  + record(6, 5, 4, 4) + record(7, 5, 3, 3) + record(8, 5, 2, 2) + record(9, 255))
        engine.stdin.write(words(0, len(nested), 0, 0, 0, 0) + nested)
        engine.stdin.flush()
        # The repeated site keeps a single row while its maximum depth grows.
        assert map_metadata(receive(engine.stdout), 4)[1] == [(0, 0), (0, 2), (0, 0), (2, 1)]
        close_engine(engine)


def record_live(compiler, replay, directory):
    source = directory / "record.tin"
    source.write_text("""
import buf "std/buf"
import file "std/file"
import io "std/io"

fun main() {
    heap := heap_alloc[u8](32768)!;
    with arena scratch {
        bytes := buf.alloc[u8](8192)!;
        bytes[0] = 42;
        with arena nested {
            inner := buf.alloc[u8](64)!;
            inner[0] = bytes[0];
        }
        io.println("ready")!;
        input := file.open(b"/dev/stdin", FileMode.Read)!;
        defer Drop.drop(input);
        byte := buf.reserve[u8](1)!;
        _received := file.read_fill(&input, &!byte);
    }
    heap_free(heap);
}
""")
    program = directory / "record"
    trace = directory / "record.tfmem"
    subprocess.run([compiler, "build", "--mem-profile=trace", "-o", program, source], check=True)
    environment = dict(os.environ, TINFOLD_MEM_TRACE=str(trace), TINFOLD_MEM_TRACE_LIVE="1")
    with subprocess.Popen([program], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=environment) as recorder:
        assert select.select([recorder.stdout], [], [], 5)[0]
        assert recorder.stdout.readline() == b"ready\n"
        try:
            with subprocess.Popen([replay, trace], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as engine:
                events, _, _, complete, consumed, rows = metadata(engine.stdout)
                assert not complete
                deadline = time.monotonic() + 5
                while events < 8 and time.monotonic() < deadline:
                    pending = trace.read_bytes()[consumed:]
                    size = len(pending) // 64 * 64
                    if size:
                        events, _, _, complete, consumed, rows = append(engine, pending[:size])
                    else:
                        time.sleep(0.01)
                assert events >= 8 and rows == 3 and not complete and recorder.poll() is None
                recorder.stdin.write(b"x")
                recorder.stdin.close()
                assert recorder.wait(timeout=5) == 0
                final, low, high, complete, consumed, rows = append(engine, trace.read_bytes()[consumed:])
                assert final > events and complete and consumed == trace.stat().st_size
                assert trace.read_bytes().startswith(b"TFMEM002")
                assert all(not rect[-1] for rect in frame(engine, final, rows, low, high))
                close_engine(engine)
            with subprocess.Popen([replay, trace], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as saved:
                assert map_metadata(receive(saved.stdout), 3)[1] == [(0, 0), (0, 0), (1, 1)]
                close_engine(saved)
        finally:
            if recorder.poll() is None:
                recorder.kill()
    result = subprocess.run([program], env=environment, capture_output=True)
    assert result.returncode == 2 and result.stderr == b"tinfold: cannot write memory trace\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("engine", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="tinfold-profiler-") as path:
        directory = Path(path)
        synthetic(args.engine.resolve(), directory)
        compressed_addresses(args.engine.resolve(), directory)
        outgrown_chunk(args.engine.resolve(), directory)
        scope_tree(args.engine.resolve(), directory)
        record_live(args.compiler.resolve(), args.engine.resolve(), directory)
    print("Trace capture, live append, bidirectional replay, scope nesting, and block inspection passed.")


if __name__ == "__main__":
    main()
