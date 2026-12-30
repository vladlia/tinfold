# Gzip and DEFLATE decompression

**Status:** Phase 1 implemented and benchmarked (`std/crc32`, `std/deflate`, and `std/gzip`, decode-only).

Pure-Tinfold decompression for [RFC 1951](https://www.rfc-editor.org/rfc/rfc1951) (DEFLATE) and [RFC 1952](https://www.rfc-editor.org/rfc/rfc1952) (gzip), with zero external dependencies. Designed to support archive extraction (paired with a future `std/tar`) and HTTP response decompression (`std/http/client`).

## Goals and contracts

Follows [DECISIONS.md](DECISIONS.md) §3 (no host functions), §5 (system libc only, identical behavior on `macos-arm64`, `linux-x64`, and `--interpret`), §8 (error codes only), and §13 (the five goals):

| Goal | How this design meets it |
| --- | --- |
| **Speed** | Start from one clean, resumable DEFLATE core; then profile against Rust (`crc32fast`, `flate2`/`miniz_oxide`, `flate2`/`zlib-rs`) and accelerate the hot inner loop (64-bit bit buffer refilled via `bytes.read_word_le`, two-level canonical Huffman tables, fast LZ77 copy for `dist == 1` and `dist >= 8`, slice-by-8 CRC-32) where measurement justifies it. |
| **Low memory use** | Move-only `Decoder<s>` backed by arena `VecBuffer`s (64 KiB ring window with 32 KiB live history + 32 KiB headroom, 6.3 KiB flat Huffman tables, 320 B code lengths), allocated once in `open` and reused across streams via allocation-free `reset`. Mandatory output and header byte limits prevent decompression bombs. |
| **Compact source** | One implementation of DEFLATE semantics shared by streaming and one-shot entry points. Comptime-generated CRC-32 and fixed-Huffman tables avoid large static literal tables. Decode-only in Phase 1 (no encoder, no `zlib`, no `tar` until a caller needs them). |
| **Tinfold idioms** | Explicitly backed `Decoder<s>` (move-only), caller-arena `<out>` outputs (`VecBuffer[u8]<out>`), reusable `decompress_into` buffers, pull/push byte-slice streaming with an explicit private `Phase` enum and no hidden I/O, shared `FlateErr` error enum, and fail-safe `Limits`. |
| **Human readability** | Explicit state machines and invariants first; optimizations layered cleanly on top of the proven core. Small focused functions across four modules. |

## Scope

### In scope (Phase 1)
- **`std/crc32`**: IEEE 802.3 CRC-32 (polynomial `0xEDB88320`, initial state `0xffffffff`, final XOR `0xffffffff`), incremental `Hasher` and one-shot `hash`, matching `std/sha256` idioms.
- **`std/deflate`**: RFC 1951 inflate — stored blocks (type 0), fixed Huffman (type 1), dynamic Huffman (type 2). Streaming `Decoder<s>` and one-shot `decompress` / `decompress_into`.
- **`std/gzip`**: RFC 1952 gzip decompression — single and concatenated multi-member streams, full header parsing (`FEXTRA`, `FNAME`, `FCOMMENT`, `FHCRC`), and per-member trailer verification (`CRC32` and `ISIZE` mod $2^{32}$). Streaming `Decoder<s>` and one-shot `decompress` / `decompress_into`.

### Out of scope (deferred until needed)
- **Compression (encode):** No caller needs to produce `.gz` output yet.
- **`std/zlib` (RFC 1950):** Thin 2-byte header + Adler-32 wrapper over `std/deflate`, deferred until a caller needs `Content-Encoding: deflate` or zlib streams.
- **`std/tar` and `std/http/client` integration:** Separate follow-up designs once `std/gzip` is implemented, tested, and benchmarked.
- **Hardware CRC-32 `asm` blocks:** Benchmark portable 1 KiB and 8 KiB tables first; add target-specific `asm` blocks only if profiling against `crc32fast` and `zlib-rs` justifies them.

## Module layout

```text
lib/std/crc32.tin           Independent incremental + one-shot IEEE CRC-32 (8-stream arm64 NEON PMULL+eor3+crc32x, slice-by-16 portable)
lib/std/deflate/huffman.tin Canonical Huffman validation, flat two-level tables, comptime tables
lib/std/deflate/state.tin   Decoder<s>, bit reader, window flush, and match helpers
lib/std/deflate/blocks.tin  Block header, stored block, and dynamic Huffman header parsers
lib/std/deflate/fast.tin    Register-hoisted fast inflate loop and wide LZ77 match copy
lib/std/deflate.tin         Public DEFLATE streaming & one-shot APIs and resumable tail decoder
lib/std/gzip.tin            RFC 1952 framing, header/trailer state machine, multi-member reset
```

Unused modules and functions are not linked, so binaries that do not import `std/gzip` pay zero bytes.

## API design

### Errors

A single shared `FlateErr` error enum lives in `std/deflate` and is transparently aliased by `std/gzip` (`pub type GzipErr = deflate.FlateErr`), following `std/http/client.tin`:

```tin
pub type FlateErr error {
    // Input ended before the stream or member finished.
    UnexpectedEof;
    // RFC 1951 block header has reserved type 3.
    InvalidBlockType;
    // Stored block LEN and NLEN are not bitwise complements.
    InvalidStoredLength;
    // Oversubscribed, incomplete, or malformed Huffman code lengths.
    InvalidHuffmanTree;
    // Invalid literal/length or distance symbol (e.g. 286, 287, 30, 31) or unused single-symbol branch.
    InvalidSymbol;
    // Back-reference distance exceeds bytes produced in the current member (or > 32768).
    InvalidDistance;
    // Gzip magic != 0x1f 0x8b, unsupported CM != 8, or reserved FLG bits set.
    InvalidHeader;
    // Gzip FHCRC mismatch.
    HeaderCrcMismatch;
    // Gzip trailer CRC-32 mismatch.
    CrcMismatch;
    // Gzip trailer ISIZE (mod 2^32) mismatch.
    SizeMismatch;
    // Unexpected bytes after a complete raw DEFLATE stream (one-shot) or non-gzip bytes after a member.
    TrailingData;
    // Output exceeded `max_out` or optional gzip header bytes exceeded `max_header`.
    LimitExceeded;
    // Arena or buffer allocation failed (mapped from AllocErr).
    OutOfMemory;
}
```

### `std/crc32`

Matches `std/sha256` conventions (`Hasher` is a small `Copy` value, zero allocations):

```tin
import crc32 "std/crc32"

h := crc32.new();
crc32.update(&!h, chunk1);
crc32.update(&!h, chunk2);
sum := crc32.finish(h);          // -> u32 (takes by value for snapshots)

one := crc32.hash(data);         // -> u32
```

### Limits

```tin
pub type Limits struct {
    // Maximum total decompressed bytes across all members. 0 allows only empty output.
    max_out: usize;
    // Aggregate budget for optional gzip header bytes across all members:
    // FEXTRA payload bytes + FNAME bytes (including NUL) + FCOMMENT bytes (including NUL).
    // Does not count the fixed 10-byte header, the 2-byte XLEN field, or the 2-byte FHCRC field.
    max_header: usize;
}

pub fun default_limits() -> Limits {
    return Limits {
        max_out = 16 * 1024 * 1024,
        max_header = 65536,
    };
}
```

- `max_out == 0` is fail-safe (allows only 0-byte output, never unlimited). No `UNBOUNDED` constant is provided in Phase 1.
- Reaching `max_out` exactly is valid: the decoder still consumes EOB, empty blocks, trailers, and empty subsequent members, returning `LimitExceeded` only when an additional output byte must be emitted.
- Callers reading untrusted streams should also bound total compressed input bytes upstream, since an output cap alone does not bound work spent decoding empty members.

### One-shot API (`std/gzip` and `std/deflate`)

```tin
import gzip "std/gzip"

with arena job {
    // Uses default_limits() with `max_out` overridden:
    plain := gzip.decompress(compressed, 4 * 1024 * 1024)?;       // -> VecBuffer[u8]<out> ! GzipErr
    // Or explicit Limits:
    plain2 := gzip.decompress_with(compressed, limits)?;          // -> VecBuffer[u8]<out> ! GzipErr
}

// Reusable destination (clears `dst` at start and on error, preserves capacity and allocator):
gzip.decompress_into(compressed, &!dst, limits)?;                 // -> void ! GzipErr
```

`std/deflate` exposes the parallel raw-DEFLATE forms taking `max_out: usize`:
- `deflate.decompress(src: &Slice[u8], max_out: usize) -> VecBuffer[u8]<out> ! FlateErr`
- `deflate.decompress_into(src: &Slice[u8], dst: &!VecBuffer[u8], max_out: usize) -> void ! FlateErr`

One-shot contracts:
- `decompress_into` always clears `dst` before decoding and clears `dst` on error (retaining its capacity and original allocator) so callers never see partial unverified output.
- One-shot `deflate.decompress` / `decompress_into` reject non-empty trailing bytes after the final DEFLATE block with `TrailingData` (whereas streaming `deflate.step` stops at `Status.Done` with exact `Step.read` so wrappers like `std/gzip` can read their trailer).
- Empty input (`src.len == 0`) fails with `UnexpectedEof` in both `deflate` and `gzip` (distinct from a valid compressed stream whose decoded output is 0 bytes).

### Streaming API (`std/deflate` and `std/gzip`)

Neither module touches files or sockets. Both expose an explicitly backed, move-only `Decoder<s>` and a pull/push byte-slice `step` function:

```tin
pub type Status enum[u8] {
    // All supplied input bytes were consumed; supply more input or set `eof = true`.
    NeedInput = 0;
    // Output slice could not hold more decoded bytes; drain `dst[..st.written]` and call again.
    NeedOutput = 1;
    // Stream (and all concatenated gzip members, verified) finished cleanly.
    Done = 2;
}

pub type Step struct {
    read: usize;
    written: usize;
    status: Status;
}

// Backed by arena VecBuffers (move-only, small stack frame):
pub type Decoder<s> struct {
    priv inner: st.Decoder<s>; // 65,536 B ring window (32 KiB history + 32 KiB dead headroom) + 6,296 B tables + 320 B code_lens
}
```

Entry points:
- `deflate.open(max_out: usize) -> Decoder<out> ! FlateErr`
- `deflate.reset(dec: &!Decoder, max_out: usize)` (allocation-free; resets scalar state and logical window counters without zeroing `window` or `tables`)
- `deflate.step(dec: &!Decoder, src: &Slice[u8], dst: &!Slice[u8], eof: bool) -> Step ! FlateErr`
- `deflate.step_all_to_vec(dec: &!Decoder, src: &Slice[u8], dst: &!VecBuffer[u8]) -> usize ! FlateErr` (decodes a complete DEFLATE stream directly from `dec`'s ring window into `dst`, returning exact bytes consumed; transitions to sticky `Failed` on any error including `OutOfMemory`)
- `gzip.open(limits: Limits) -> Decoder<out> ! GzipErr`
- `gzip.reset(dec: &!Decoder, limits: Limits)` (allocation-free)
- `gzip.step(dec: &!Decoder, src: &Slice[u8], dst: &!Slice[u8], eof: bool) -> Step ! GzipErr`

Streaming contracts:
- **Explicit `eof: bool`:** An empty `src` slice with `eof == false` does not signal EOF. The decoder first drains any pending buffered output and processes work possible from buffered state, returning `NeedInput` only when further progress requires additional input. When `eof == true`, `NeedInput` is never returned — the decoder either finishes (`Done`), asks for more output space (`NeedOutput`), or fails (`UnexpectedEof` or another error).
- **Progress:** Whenever `dst.len > 0` and the call returns `NeedInput` or `NeedOutput` without error, either `read > 0` or `written > 0` (except `src.len == 0` with `eof == false` returning `NeedInput`). If `dst.len == 0` while output is pending, returning `read = 0, written = 0, status = NeedOutput` is valid.
- **Terminal states:** Once `step` returns `Done`, subsequent `step` calls without `reset` return `Step { read = 0, written = 0, status = Done }` (consuming nothing). Once `step` returns an error, the decoder enters a sticky `Failed` phase and subsequent `step` calls return that same error until `reset` is called.
- **Streaming verification caveat:** Streaming `gzip.step` emits decoded bytes before the member's 8-byte trailer is reached. Output is tentative until `Status.Done` is observed (or an error is returned, in which case the caller must discard/quarantine the output).
- **Partial next-member magic in `gzip`:** After a complete member trailer, if the next byte is `0x1f` and `eof == true` (no second byte), return `UnexpectedEof`. If the next byte is not `0x1f`, or `0x1f` is followed by any byte other than `0x8b`, return `TrailingData`.
- **Header metadata:** Phase 1 validates and skips `FEXTRA`, `FNAME`, and `FCOMMENT` (including them in `FHCRC` when set) without storing them. Optional metadata inspection can be added later without changing `step`.

## Normative RFC 1951 & RFC 1952 rules

| Case | Required behavior |
| --- | --- |
| **Huffman bit order** | Canonical codes are MSB-first in the spec, packed LSB-first in the bitstream; bit-reverse codes when populating lookup tables. |
| **Oversubscribed tree** | Reject (`InvalidHuffmanTree`). |
| **Incomplete precode tree** | Reject (`InvalidHuffmanTree`). |
| **Single 1-bit EOB-only lit/len tree** | Accept (RFC 1951 / zlib compatibility); decoding the unused 1-bit code returns `InvalidSymbol`. |
| **Missing lit/len symbol 256 (EOB)** | Reject (`InvalidHuffmanTree`). |
| **Empty distance alphabet (0 codes)** | Accept; fail with `InvalidSymbol` only if a back-reference match is decoded in that block. |
| **Single 1-bit distance code** | Accept; decoding the unused 1-bit code returns `InvalidSymbol`. |
| **Reserved symbols (lit/len 286–287, dist 30–31)** | Fixed trees legally define them; reject with `InvalidSymbol` only if decoded. In dynamic headers, reject `HLIT > 286` (raw 5-bit value 30 or 31) with `InvalidHuffmanTree`; accept `HDIST` up to 32 (raw 5-bit value 0..=31) if unused, rejecting dist 30–31 on decode. |
| **Repeat code 16** | Reject if at index 0 (`InvalidHuffmanTree`). May repeat a previous `0` length. Repeat counts (16/17/18) may cross from literal/length lengths into distance lengths, and must not overflow `hlit + hdist`. |
| **Stored block padding** | Align to next byte boundary and ignore padding bits (including nonzero padding). Verify `NLEN == (LEN ^ 0xffff)`. |
| **Final compressed block padding** | Discard remaining bits in the final byte (`nbits & 7`) without consuming the next byte. |
| **Short EOB at EOF (< 9 bits left)** | Tail decoder inspects only the `nbits` actually available; if the root lookup's `code_bits <= nbits`, decode succeeds even when fewer than 9 bits remain. |
| **Gzip `FHCRC`** | Low 16 bits of IEEE CRC-32 over all preceding header bytes of the current member (fixed 10 bytes + optional `FEXTRA`/`FNAME`/`FCOMMENT`), excluding the 2-byte `FHCRC` itself. |
| **Gzip `FTEXT`** | Accept and ignore. |
| **Gzip `FNAME` / `FCOMMENT`** | Scan raw bytes up to and including `0x00` without requiring UTF-8; count all scanned bytes toward `limits.max_header`. |
| **Gzip `FEXTRA`** | Read 2-byte LE `XLEN` and skip exactly `XLEN` bytes (including `XLEN == 0`); count `XLEN` bytes toward `limits.max_header`. |
| **Gzip `ISIZE` and multi-member reset** | Compare per-member output count modulo $2^{32}$ using `num.wrapping_add`. At every member boundary, reset DEFLATE history (`win_filled = 0`, `win_pos = 0`), bit buffer, block state, `crc32` hasher, and per-member `isize_mod32`, while preserving cumulative `total_out` (`max_out`) and `header_bytes` (`max_header`). |

## Internal architecture

### 1. Resumable state machines

Both `std/deflate` and `std/gzip` use explicit private `Phase` enums (matching `std/http/chunks.tin`) so streaming can pause cleanly at any byte boundary — input exhaustion or output saturation — and resume without re-parsing:

- **`std/deflate` phases:**
  `BlockHeader` → (`StoredLen` → `StoredData` | `DynCounts` → `DynPrecodeLens` → `DynCodeLens` → `DecodeSymbol` ↔ `CopyMatch`) → `BlockHeader` (if `!bfinal`) or `Done`; `Failed` on any error.
  - Inside `DecodeSymbol`, partial multi-step state is explicit (`DecodeSubPhase`: `LitLen`, `LenExtra`, `Dist`, `DistExtra`) so `NeedInput` between length extra bits and distance extra bits never loses progress or re-consumes bits.
  - Inside `CopyMatch`, `match_rem` and `match_dist` persist across `NeedOutput` calls.
- **`std/gzip` phases:**
  `MemberHeader` → `ExtraLen` → `ExtraData` → `Name` → `Comment` → `HeaderCrc` → `Payload` → `Trailer` → `NextMember` → (`MemberHeader` | `Done`); `Failed` on any error.

### 2. Bit reader and input-byte ownership

- State: `bits: u64` (or `usize` on 64-bit, matching `bytes.read_word_le`), `nbits: u8` (`0..=64`).
- **Ownership invariant:** At the start of every `step` call, `nbits < 8` unless the previous call ended in `NeedInput` mid-symbol (in which case all bytes in `bits` belong to that incomplete symbol and cannot lie past EOB).
- **Rewind on exit (`NeedOutput` or `Done`) and byte alignment:**
  - Before returning `NeedOutput` or `Done`, and before transitioning to `StoredLen`, compute `whole = nbits >> 3`.
  - Any `rewind = min(whole, src_pos)` whole bytes that came from the *current* `src` slice are returned to the caller by decrementing `src_pos -= rewind` and dropping the top `rewind * 8` bits from `bits` (`nbits -= rewind * 8`, `bits &= (1 << nbits) - 1`).
  - For byte alignment (`StoredLen`), discard the remaining `nbits & 7` padding bits; if any whole bytes remained from an earlier `step` call, `read_aligned_byte` drains them from `bits` before reading `src[src_pos]`.
  - Result: `Step.read` is exact to the byte at DEFLATE end-of-stream, so `std/gzip` reads its 8-byte trailer directly from `src[st.read..]`.
- **Fast refill (measured optimization layered over the core):**
  - When `src.len - src_pos >= 8` and `nbits <= 56`, load 8 bytes via `bytes.read_word_le(src, src_pos)`, claim `take = (63 - nbits) >> 3` bytes (at most 7), mask the loaded word to `take * 8` bits (`(1 << (take * 8)) - 1`, avoiding shift-by-64 since Tinfold masks shift counts modulo 64), OR shifted by `nbits` into `bits`, advance `src_pos` by `take`, and set `nbits = nbits + (take * 8)`.
  - Invariant: `bits` always has zero bits above bit `nbits - 1` (and when masking for `nbits == 64`, handle `nbits == 64` explicitly without shifting by 64). A single refill guarantees `nbits >= 56`, which exceeds the RFC 1951 worst-case single-match consumption of **48 bits** (15-bit litlen + 5-bit len extra + 15-bit dist + 13-bit dist extra).
  - Tail refill pulls single bytes while `src_pos < src.len` and `nbits <= 56`.

### 3. Two-level canonical Huffman tables

- Flat table storage in `Decoder.tables` (`1,574` `u32` entries = **6,296 bytes**; lit/len and precode from [zlib `inftrees.h`](https://github.com/madler/zlib/blob/v1.3.1/inftrees.h), and distance bumped from 592 to 594 to cover 32-symbol distance alphabets, e.g. code-length counts `[0, 3, 1, 0, 0, 0, 11, 9, 1, 1, 1, 1, 1, 1, 2]`):

| Table | Root bits | Max entries |
| --- | ---: | ---: |
| Literal / length | 9 | 852 (512 root + 340 max subtable) |
| Distance | 6 | 594 (64 root + 530 max subtable, 32-symbol max) |
| Precode (code lengths) | 7 | 128 (direct, no subtable; max length is 7) |

- Packed `u32` entry encoding: kind (literal / EOB / length / distance / subtable / invalid), bit length (root or subtable), extra-bits count, and base value or subtable offset.
- Fixed Huffman tables (block type 1) are built once at `comptime` using ordinary loops (well within [COMPTIME.md](COMPTIME.md) §5 limits) and published via `meta.publish_slice` so fixed blocks incur zero table-build cost and zero stack copies.

### 4. Output storage and window strategy (single core)

- **One DEFLATE core:** The decoder writes decoded bytes into its 64 KiB `window` ring buffer (32 KiB live history + 32 KiB dead headroom so wide 16-byte match copies never overwrite live history; tracking `win_pos`, `win_filled`, `win_out` unread-by-caller offset, and an explicit `win_pending: usize` count capped at `MAX_PENDING = 32768`) and flushes contiguous slices from `window` to the caller's `dst` slice (in streaming `step`) or `vec.extend(&!dst, slice)` (in one-shot `decompress_into`, using a local `with arena scratch` for the temporary `Decoder`).
- **Why this first:**
  1. Guarantees **one** implementation of DEFLATE semantics and match copying — no duplicated streaming vs. one-shot decoders.
  2. Eliminates cross-boundary match copying (previous window → current `dst` → overlapping newly written bytes).
  3. Uses only safe, standard `VecBuffer` APIs (`vec.raw_bytes`, `vec.extend`, `vec.clear`) with no speculative `ISIZE` reservation and no uninitialized-capacity tricks.
  4. Keeps `decompress_into` completely safe under constrained arenas (no forged `ISIZE` causing premature `OutOfMemory`).
- **Profile-driven acceleration:** After correctness is complete and benchmarked against Rust, if profiling shows the L1-resident `window -> dst` copy or ring-buffer wraparound is a measurable bottleneck on one-shot workloads, we can add a measured fast-path directly into contiguous output (sharing the same table/block decoder) and document the before/after speedup.

### 5. CRC-32 (`std/crc32`)

- IEEE 802.3 CRC-32: reflected polynomial `0xEDB88320`, init `0xffffffff`, final XOR `0xffffffff`.
- Comptime-generated lookup table via ordinary loops published with `meta.publish_slice` (verify static placement in release IR with zero stack copy).
- Benchmark both a 1 KiB (byte-at-a-time) and 8 KiB (slice-by-8 using `bytes.read_word_le`) table against Rust `crc32fast`, keeping the faster option if the speed gain matters; evaluate hardware CRC-32 `asm` only if profiling shows CRC-32 is the remaining bottleneck in gzip throughput.

## Implementation order

1. `std/crc32` — implementation, unit evals, and standalone benchmark vs Rust `crc32fast`.
2. `std/deflate/huffman` — canonical table builder, strict validation, comptime fixed tables, worst-case (852 / 594 / 128) and malformed-tree evals.
3. `std/deflate` — bit reader, resumable state machine, streaming `open`/`reset`/`step`, and one-shot `decompress`/`decompress_into`.
4. `std/gzip` — RFC 1952 header/trailer framing, multi-member reset, streaming and one-shot APIs.
5. Comprehensive eval suite (native `macos-arm64`, `linux-x64` Docker, `--engine interpret`) and differential check against Rust `flate2`.
6. Benchmark and profile (`--cpu-profile`, `--mem-profile`) against Rust `crc32fast`, `flate2` (`miniz_oxide`), and `flate2` (`zlib-rs`); land measured optimizations until targets are met or any remaining gap is documented.

## Measured performance vs Rust (Apple M5, `--release`)

Compared against pinned Rust `crc32fast 1.5.6`, `flate2 1.1.11` with `miniz_oxide 0.9.1` (`rust_backend`, `default-features = false`), and `flate2 1.1.11` with `zlib-rs 0.6.10` (`zlib-rs`, `default-features = false`). Every workload verified byte-for-byte identical (same length and CRC-32).

### Optimization progression (Tinfold, `--release`)

1. **Baseline (v0):** Slice-by-8 CRC-32, field-accessed `decode_fast`, byte-wise overlapping match copy (`dist < 8`), 16 KiB intermediate chunk buffer in `decompress_into`. CPU profile (`--cpu-profile=summary`): `crc32.update` 33.3%, `copy_match_in_window` 29.0%, `decode_fast` 27.0%, `flush_window`+`copy` 1.6%.
2. **Round 1–2 (pure portable Tinfold):** Slice-by-16 CRC-32 with balanced 4-level XOR tree (2.35 → 5.05 GB/s), register-hoisted `decode_fast`, contiguous window inner loop, wide 8-byte match copies (`dist == 1, 2, 4, 3/5/6/7, >= 8`) with `bytes.fill` for long RLE runs, opportunistic 2nd direct literal (`source_tar` deflate 593 → 902 MB/s, `short_dist` 1,280 → 1,979 MB/s).
3. **Round 3 (final):** Added `crc32x` (`WRr` 32-bit `w`-view operand codes) and `pmull`/`pmull2`/`eor`/`eor3`/`fmov dN, xM` (`.1q`/`.1d` vector arrangements) to compiler `asm` blocks, 8-stream (128 B/iter) NEON PMULL + `eor3` folding with comptime fold keys (`FOLD_KEYS`) and 2-instruction `crc32x` tail reduction in `std/crc32` (5.05 → **~65 GiB/s** on Apple M5, **15.8 ms** vs Rust `crc32fast` **15.4–26.7 ms** on 1 GiB; `linux-x64` and `--interpret` run portable ~5 GB/s slice-by-16 because x86-64 `crc32` is Castagnoli CRC-32C, not IEEE CRC-32), constant-length root slices (`ll_tbl[0..512]`, `window[0..65536]`) for bounds-check elimination, branchless Fabian Giesen refill (masked once on exit), 6-line `asm macos-arm64` 16-byte `ldp`/`stp` match copy (`copy16`, with pure-Tinfold fallback), and direct `window -> dst` flush in `decompress_into`.

### Throughput comparison (MB/s unless noted)

| Workload | Tinfold v0 | Tinfold final | Rust `miniz_oxide` | Rust `zlib-rs` | Final vs `miniz_oxide` | Final vs `zlib-rs` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `crc32` (large buffers) | 2,336–2,750 | **25,957–29,127** | `crc32fast`: 63,500–105,700 | — | 0.28–0.46× (12× vs v0) | — |
| `deflate source_tar` (4.37 MiB) | 593 | **1,270** | 750 | 1,483 | **1.69×** | 0.86× |
| `gzip source_tar` (4.37 MiB) | 526 | **1,194** (stream **1,195**) | 765 | 1,288 | **1.56×** | **0.93×** |
| `deflate json_api` (276 KiB) | 1,705 | **3,038** | 2,348 | 3,191 | **1.29×** | **0.95×** |
| `gzip json_api` (276 KiB) | 1,040 | **2,814** (stream **2,699**) | 2,279 | 2,347 | **1.23×** | **1.20×** |
| `deflate small_http` (891 B) | 354 | **392** | 219 | 391 | **1.79×** | **1.00×** |
| `gzip small_http` (891 B) | 313 | **380** (stream **416**) | 213 | 363 | **1.78×** (**1.95×**) | **1.05×** (**1.15×**) |
| `deflate repetitive` (1 MiB) | 6,465 | **13,128** | 8,433 | 18,818 | **1.56×** | 0.70× |
| `gzip repetitive` (1 MiB) | 1,840 | **9,354** (stream **8,064**) | 8,567 | 5,468 | **1.09×** | **1.71×** |
| `deflate short_dist` (512 KiB) | 1,280 | **2,117** | 2,576 | 1,323 | 0.82× | **1.60×** |
| `gzip short_dist` (512 KiB) | 856 | **1,962** (stream **1,894**) | 2,573 | 1,134 | 0.76× | **1.73×** |
| `deflate incompressible` (1 MiB) | 27,313 | **33,005** | 21,705 | 10,752 | **1.52×** | **3.07×** |
| `gzip incompressible` (1 MiB) | 2,375 | **15,300** (stream **13,171**) | 12,819 | 3,417 | **1.19×** | **4.48×** |
| `gzip many_empty` (1,000 members) | 24 us | **48 us** | 1,667 us | 46 us | **34.7×** | **0.96×** |

### Size, memory, and remaining gaps

- **Release binary size:** **197 KiB** (`tin_bench`, `--release` / `--release-small`) vs **466 KiB** (`rust-gzip-bench`, **2.36× smaller**).
- **Decoder live memory:** **72,152 bytes (~70.5 KiB)** reserved in the caller's arena (`65,536` B ring buffer via `vec.raw_bytes` — untouched pages not materialized — with 32 KiB live history and 32 KiB dead headroom so wide copies never touch live history + `6,296` B Huffman tables + `320` B code lengths), **0 allocations** after `open()` across repeated `reset()` + `step()` calls (verified by `evals/mainline/gzip/gzip_mem_reuse.tin`). Benchmark process peak memory (`time -l` while holding 4.37 MiB `source_tar` raw + compressed + decoded): **15.1 MiB** (Tinfold) vs **13.9 MiB** (Rust).
- **Remaining gaps and what would close them:**
  1. **`zlib-rs` on `source_tar` (1,194 vs 1,288 MB/s) and `deflate repetitive` (13.1 vs 18.8 GB/s):** `zlib-rs` uses wider 10/11-bit multi-symbol Huffman tables and decodes directly into a flat output buffer without a ring buffer copy.
  2. **`linux-x64` CRC-32:** x86-64's `crc32` instruction is Castagnoli (CRC-32C), not IEEE CRC-32; hardware IEEE CRC-32 on x86-64 requires 128-bit XMM `pclmulqdq` + runtime CPUID dispatch. Our portable slice-by-16 (~5 GB/s) avoids XMM/CPUID complexity while keeping `linux-x64` fast and self-contained.

## Verification plan

All tests live in `evals/mainline/crc32/` and `evals/mainline/gzip/` and run on native `macos-arm64`, `linux-x64` (Docker), and `--engine interpret`:

1. **Conformance (positive):**
   - `crc32`: ISO 3309 check value (`b"123456789"` → `0xcbf43926`), empty input (`0x00000000`), incremental splits at 1, 3, 7, 8, 63, 64 bytes.
   - `deflate`: empty stream, stored blocks (0 bytes, nonzero padding bits, multi-block, 65,535 bytes), fixed Huffman, dynamic Huffman, single 1-bit EOB-only lit/len tree, empty distance tree, single 1-bit distance tree, repeat code 16 repeating zero and crossing alphabets, short EOB with `< 9` bits remaining at EOF, worst-case 852-entry lit/len and 594-entry 32-symbol distance trees, distances `1..=32768` across window wraparound, max match length 258.
   - `gzip`: minimal 10-byte header, `FTEXT`, `FEXTRA` (0-byte and non-empty), `FNAME` (including non-UTF-8 bytes), `FCOMMENT`, `FHCRC` (individually and combined), concatenated 2-member and 3-member streams, exact `max_out` followed by empty blocks/members.
2. **Exhaustive streaming boundaries:**
   - For small valid fixtures: every possible 2-way input split, output buffer capacities `0, 1, 2, 7, 8, 257, 258, 259`, `eof` delivered with final bytes vs. in a separate empty call, repeatedly supplying empty input (`eof == false`) with fresh output buffers to drain pending output after `NeedOutput`, `max_out` equal to exact output size and `exact - 1`, `reset` after success and after failure, and concatenated members where member 2 tries to reference member 1's history (`InvalidDistance`).
3. **Hostile & malformed inputs (negative):**
   - Truncated at every byte position of header, payload, and trailer (`UnexpectedEof`); empty input (`UnexpectedEof`); partial next-member `0x1f` at EOF (`UnexpectedEof`).
   - Bad magic, bad CM, reserved FLG bits (`InvalidHeader`); bad `FHCRC` (`HeaderCrcMismatch`); bad trailer `CRC32` (`CrcMismatch`); bad trailer `ISIZE` (`SizeMismatch`); trailing garbage (`TrailingData`).
   - Reserved block type 3 (`InvalidBlockType`); mismatched `LEN`/`NLEN` (`InvalidStoredLength`).
   - Oversubscribed tree, incomplete precode, missing EOB 256, `HLIT > 286`, repeat code 16 at index 0, repeat overflow (`InvalidHuffmanTree`).
   - Illegal symbols 286/287/30/31 and unused branch of single-symbol tree (`InvalidSymbol`); distance exceeding current-member history (`InvalidDistance`).
   - Zip bomb exceeding `max_out` and oversized optional headers exceeding `max_header` (`LimitExceeded`); constrained-arena allocation failure (`OutOfMemory`).
4. **Memory & reuse:**
   - Streaming `open` + `reset` across 100 streams with `std/mem` hook confirming **zero allocations** after `open`.
   - `decompress_into` confirming `dst` is cleared on error and retains its allocator/capacity.
   - One-shot `decompress` inside `with arena` confirming full arena reclamation on exit.
5. **Differential check (dev script):**
   - Random corpora compressed at levels 0, 1, 6, 9 compared for byte-identical decoded output and valid/invalid acceptance against Rust `flate2` (not requiring identical error enum variants, and allowing documented backend-specific acceptance exceptions such as 31/32-symbol distance headers).

## Phases

| Phase | Deliverable |
| --- | --- |
| 1 (this spec) | `std/crc32`, `std/deflate`, `std/gzip` (decode-only), evals, Rust benchmark comparison |
| 2 (follow-up) | `std/tar` reader over `std/gzip` streaming decoder (with strict path-safety checks) |
| 3 (follow-up) | Optional `std/http/client` `Content-Encoding: gzip` support (enforcing `max_reply` on decompressed bytes) |
