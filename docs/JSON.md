# JSON, constant-time bytes, and SHA-256

This document describes the streaming JSON codec (`std:json`, `std:json/reader`, `std:json/codec`), constant-time byte comparison and slice helpers (`std:bytes`), and SHA-256 (`std:sha256`).

## `std:json` and `std:json/codec`

### Types and limits (`std:json`)

- `JsonErr`: `UnexpectedEof`, `InvalidToken`, `InvalidEscape`, `InvalidNumber`, `NestingTooDeep`, `LimitExceeded`, `MissingField`, `UnknownField`, `AllocFailed`.
- `Limits`: configurable bounds for streaming decoding (`0` disables a limit):
  - `max_depth` (default `128`): maximum nesting of objects and arrays (enforced in skipped unknown fields and `Raw` values as well).
  - `max_string` (default `1_048_576`): maximum decoded byte length of any JSON string.
  - `max_items` (default `65_536`): maximum elements per array or entries per object.
  - `max_bytes` (default `16_777_216`): maximum input byte length.
- `default_limits() -> Limits`: returns the defaults above.
- `Raw`: `{ bytes: &Slice[u8] }` — a validated, unmodified slice of raw JSON bytes. Decodes without unescaping or copying; encodes verbatim.

The pool-backed DOM (`parse`, `JsonDoc`, `JsonVal`) uses 32-bit offsets and spans (`Span`: 8 B, `JsonEntry`: 12 B, `JsonNode`: 16 B) — bounding `strings` at 4 GiB, `entries` at 48 GiB, `elems` at 16 GiB, and `nodes` at 64 GiB (returning `JsonErr.AllocFailed` before extending past those aggregate limits). Containers with up to 8 elements or entries buffer on the stack before spilling into scratch storage, and structural pools (`nodes`, `entries`, `elems`) grow proportionally from `cur.pos` (capped at 4× and remaining input bytes) like the string pool so large documents avoid intermediate doubling waste while whitespace-heavy documents stay small. Like the string pool, a document whose structural values all precede a huge trailing whitespace/string tail can reserve up to 4× instead of 2×. The streaming `JsonWriter` in `std:json` remains unchanged.

### Streaming reader (`std:json/reader`, `std:json/unescape`, and `std:json/skip`)

Low-level RFC 8259 streaming primitives operating directly on the caller's mutable buffer `buf: &!Slice[u8]` and a small stack `ReadState`:

- `state(limits: json.Limits) -> ReadState`
- `check_input_len`, `skip_ws`, `peek`, `finish`
- `read_null`, `read_bool`, `read_i64`, `read_u64`, `read_f64`
- `read_string(buf: &!Slice[u8], st: &!ReadState) -> &Slice[u8] ! JsonErr`: unescapes JSON escapes and UTF-16 surrogate pairs in place inside `buf` and returns a `&Slice[u8]` view of `buf` (zero writes when a string has no escapes).
- `begin_array`, `next_array_elem`, `begin_object`, `next_object_key`
- `skip.skip_value` and `skip.read_raw`: validate and skip/capture a complete JSON value without mutating `buf` (using `json.scan_plain_ascii` with decoded-length limit accounting).
- `std:json/unescape`: in-place escape and UTF-8 unescaping (`read_string_slow`, `parse_hex4`).
- `std:json/scan`: `linux-x64` SSE2 16-byte plain-ASCII scanner with a bit-identical pure-Tinfold fallback.

### Reflection codec (`std:json/codec`)

- `decode[T](buf: &!Slice[u8]) -> T ! JsonErr` and `decode_with[T](buf: &!Slice[u8], limits: json.Limits) -> T ! JsonErr`:
  - Decode straight into `T` without building a `JsonDoc`. Strings are unescaped in place in `buf` and returned as `&Slice[u8]` views.
- `decode_into[T](dst: &!T, buf: &!Slice[u8]) -> void ! JsonErr` and `decode_into_with[T](dst: &!T, buf: &!Slice[u8], limits: json.Limits) -> void ! JsonErr`:
  - Decode directly into a caller-initialized `dst`, preserving the arena backing of any `VecBuffer` or `Map` fields inside `dst` (so containers holding `&Slice[u8]` views into `buf` live in the caller's arena, never the heap). Existing container contents are cleared and omitted optional fields are reset to `none` so a destination can be safely reused across messages.
- `to_json[T](val: &T, out: &!VecBuffer[u8]) -> void ! AllocErr`:
  - Encodes `bool`, all signed/unsigned integers (exact 64-bit), `f32`/`f64` (shortest round-tripping decimal via `std:json/float` using binary32/binary64 boundaries), `&Slice[u8]`, `&str`, `json.Raw`, `?T` (omitted when `none` in struct fields; `null` at top level), `VecBuffer[T]`, `&Slice[T]`, `Map[K, V]` (for `&Slice[u8]`, `&str`, and integer keys), structs (including non-Copy fields via `@field_ref`), and enums (fieldless and payload, including non-Copy payloads).
  - Unsupported types fail compilation with `E0724` (`type cannot be written as JSON` / `type cannot be read from JSON`) instead of writing `null`. Structs with more than 256 fields also fail compilation with `E0724`.
- `decode_scoped[T]<src>(buf: &!<src>Slice[u8]) -> T ! JsonErr where src outlives out` and `decode_scoped_with`:
  - Decode structs with nested `VecBuffer` / `Map` fields directly into the caller's selected arena (`out`) without hitting `E0437`, enforcing at the call site that `buf` outlives `out`.
- Declarative wire-format metadata (`std:json/meta` — `JsonMeta`, `TypeMeta`, `Case`, `EnumTag`):
  - Opt-in comptime-evaluated `impl jmeta.JsonMeta for T` supporting `rename_all` (`Camel`, `Snake`, `Kebab`, `Pascal`, `ScreamingSnake`), per-field `rename`, `skip`, `default_missing`, `deny_unknown` (returning `JsonErr.UnknownField`), variant renaming, and `EnumTag.Adjacent` / `EnumTag.Internal` tagged enums decoded over a non-mutating key/string scanner (`std:json/skip.string_equals_ro`).
- Extension traits: `JsonEncode`, `JsonDecode`, `JsonRead`, `JsonReadInto`, `JsonDefault` on `std:json/codec`, and `JsonMeta` on `std:json/meta`.
- Legacy DOM entry points `from_json` and `from_json_val` remain available for existing callers.

### Performance vs Rust `serde_json 1.0.157` (Apple M5, `--release`, median of 5 runs)

| Mode | Workload | Tinfold | Rust `serde_json` | Speed | Tinfold peak mem | Rust peak mem |
| --- | --- | --- | --- | --- | --- | --- |
| DOM (`json.parse`) | `api` (244 KiB) | 648.6 MB/s | 442.7 MB/s | 1.46× | 2,512 KiB | 3,360 KiB |
| DOM (`json.parse`) | `floats` (280 KiB) | 477.3 MB/s | 379.9 MB/s | 1.26× | 3,264 KiB | 3,680 KiB |
| DOM (`json.parse`) | `strings` (401 KiB) | 1,221.1 MB/s | 905.1 MB/s | 1.35× | 2,672 KiB | 3,488 KiB |
| DOM (`json.parse`) | `small` (249 B) | 543.7 MB/s | 388.0 MB/s | 1.40× | 1,200 KiB | 1,408 KiB |
| Typed (`codec.decode_into`) | `api` (244 KiB) | 1,057.8 MB/s | 874.8 MB/s | 1.21× | 2,064 KiB | 1,840 KiB |
| Typed (`codec.decode_into`) | `floats` (280 KiB) | 910.9 MB/s | 816.5 MB/s | 1.12× | 2,224 KiB | 1,776 KiB |
| Typed (`codec.decode_into`) | `strings` (401 KiB) | 1,641.1 MB/s | 1,797.8 MB/s | 0.91× | 2,464 KiB | 2,128 KiB |
| Typed (`codec.decode_into`) | `small` (249 B) | 964.6 MB/s | 738.5 MB/s | 1.31× | 1,200 KiB | 1,296 KiB |

Release binary size: **212 KiB** (`std:json` + `std:json/codec`) vs **558 KiB** (`serde_json`). Peak memory is process peak memory footprint (`time -l`).

Remaining gaps:

- `Limits` uses `0 = disabled`, which differs from `docs/CODING-GUIDELINES.md` §4.2's default-limit convention (kept for compatibility until an API-wide decision).
- macOS `arm64` uses portable 8-byte SWAR (`scan_words[64]`) because `asm_vectors.tin` lacks NEON `cmgt`/`cmhi`/`shrn`; `linux-x64` uses SSE2 16-byte blocks (`AVX2` 32-byte scanning is deferred until profiling shows a win over SSE2 on representative plain runs).
- `decode_into` still mutates a caller-provided copy of the input buffer for in-place unescaping; read-only zero-copy decoding (`decode_ro_into` / `parse_borrowed`) is deferred.

Numbers are read once, by `std:json/number`, and rounded to the nearest value by `std:str/float`. Two 64-bit steps with a 128-bit power of ten decide almost every number. Ties and numbers near the limits of `f64` use exact decimal arithmetic. `serde_json` rounds exactly only with its `float_roundtrip` feature, which these measurements enable. Best of 15 to 40 parses with `json.parse`, one parse for peak memory:

| Workload | Tinfold | Rust `serde_json` | Tinfold peak mem | Rust peak mem |
| --- | --- | --- | --- | --- |
| Short numbers (1,735 KiB) | 4.0 ms | 4.7 ms | 9,792 KiB | 11,296 KiB |
| 17-digit numbers (3,696 KiB) | 5.9 ms | 7.6 ms | 11,760 KiB | 13,248 KiB |
| Numbers over the full `f64` range (4,580 KiB) | 9.2 ms | 11.0 ms | 12,656 KiB | 14,144 KiB |
| Integers (2,709 KiB) | 4.7 ms | 4.4 ms | 10,768 KiB | 12,256 KiB |
| Strings of about 40 bytes (2,691 KiB) | 1.4 ms | 1.8 ms | 8,480 KiB | 8,640 KiB |
| Strings of 500 to 5,000 bytes (2,495 KiB) | 0.24 ms | 0.26 ms | 6,288 KiB | 6,624 KiB |
| Objects (2,033 KiB) | 4.1 ms | 7.4 ms | 15,392 KiB | 28,288 KiB |

The string pool starts at the first text, with half the length of the input and at most 64 KiB. When it is full, it grows to the size that the text will have if the rest of the input is like the part already read, but to at most 8 times its size. Doubling would leave two copies in memory near the end. If an arena or `process.limit_memory` has no room for that, it takes a smaller step. A document whose text all comes early can need a larger arena than with doubling: 2.3 MB instead of 2.1 MB for 80 KB of text, 20,000 numbers and 1 MiB of spaces.

Arrays of 4,000 to 150,000 short strings need between 17% less and 8% more memory than with `serde_json`, depending on where the last step falls. 48 KiB of that is the process itself.

Remaining gap: exact ties, and numbers below `2.3e-308`, take about 5 µs each. Text with an escape every 60 bytes or so parses about 20% slower than with `serde_json`.

A string is scanned 8 bytes at a time, and 64 at a time after its first 64 bytes, by a loop without an early exit that LLVM turns into vector instructions on both targets. Strings of 500 to 5,000 bytes then parse about twice as fast. The 8-byte loop is one function that returns only an offset: splitting it into helpers that return a pair made strings of 12 to 200 bytes 30% to 90% slower on Linux x86-64. A debug build has no vector instructions and takes about twice as long for long strings.

### JSON round trips on Apple Silicon

The [local json-serde comparison](../benchmarks/plb/README.md) parses and
serializes a single document and then a batch of independent documents.
In the Canada profile, 645 of 744 wall samples included `write_f64`. Many
coordinates had 16 or 17 digits. The parser now accepts up to 18 digits
before falling back, and the formatter uses an exact wide product to select
the shortest decimal for common binary exponents. It keeps the general
decimal path for asymmetric boundaries and values outside that range.
The benchmark releases the single document before building the batch.
Using 64 KiB batch chunks cut the sample's heap allocation count from
10,007 to 564.

Six rotated rounds per input on macOS arm64 compared the saved
`cb58c95b` binary with the reviewed implementation and Rust. Each cell
gives median wall time in ms and maximum physical footprint in MiB.
Each round measured footprint in a separate launch under `/usr/bin/time -l`.
All three programs returned matching checksums.

| Input | Tinfold before | Tinfold after | Rust serde_json |
| --- | ---: | ---: | ---: |
| sample 5000 | 94.80 / 55.13 | 21.83 / 39.74 | 31.56 / 46.05 |
| canada 15 | 803.81 / 87.74 | 115.41 / 82.56 | 205.71 / 349.74 |

The [library benchmarks](../benchmarks/langs/tinfold/json_bench.tin) use
their own timed loops. Across 72 launches per binary, median elapsed time
changed by +0.2% for DOM, −1.7% for typed round trips, −0.2% for floats
and +0.8% for strings. Median process RSS stayed the same in all four.
All checksums matched Rust.

## `std:bytes`

Added alongside `same`, `starts_with`, and ASCII classifiers:

- `same_constant_time(left: &Slice[u8], right: &Slice[u8]) -> bool`: compares equal-length byte slices without branching on byte values, for token verification.
- `fill[T: Copy](dst: &!Slice[T], value: T)` fills the destination with one value. To copy elements from another slice, use `slice.copy(dst, src)` from [`std:slice`](../std/slice.tin).
- `read_u32_be`, `write_u32_be`, `read_u64_be`, `write_u64_be`: big-endian integer encoding/decoding on byte slices.

## `std:sha256`

Pure-Tinfold FIPS 180-4 SHA-256 with zero heap allocations:

- `Hasher`: incremental hasher (`new() -> Hasher`, `update(h: &!Hasher, data: &Slice[u8])`, `finish(h: Hasher) -> [u8; 32]`). `finish` takes `Hasher` by value so snapshots do not mutate the caller's state.
- `hash(data: &Slice[u8]) -> [u8; 32]`: one-shot digest.
- `to_hex(digest: &[u8; 32]) -> [u8; 64]`: stack-allocated lowercase ASCII hex encoding.

`std:sha512` has `hash(data) -> [u8; 64]` for SHA-512 and `hash_384(data) -> [u8; 48]` for SHA-384, for data that is all in memory.
