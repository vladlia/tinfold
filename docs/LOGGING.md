# Structured Logging (`std:log`) and Web Middleware (`web:log`)

**Status:** Implemented (Revision 3 + Option 2 bounded spill: 4 KiB zero-alloc stack fast path with single-chunk 16 KiB local-arena spill on overflow).

Minimalist, zero-allocation-fast-path structured JSON-lines logging in `std:log`, paired with minimal HTTP-native observation extensions in `std:http` and canonical wide-event request/error logging in `libs/web` (`web:log`).

---

## 1. Motivation

Applications built on `std:http` and `libs/web` (such as `buff-meter`) currently face two recurring friction points:

1. **Manual JSON log boilerplate.** Every error log site opens a lexical arena, allocates a `VecBuffer[u8]`, drives `std:json.writer`, converts `&Slice[u8]` through `str.from_utf8` (which fails and drops the log on invalid UTF-8 or mid-character truncation), and calls `io.eprintln` (which issues two `@sys_write` calls — payload then `\n` — allowing concurrent workers to interleave newlines).
2. **Incomplete automatic HTTP request & error observability.** `std:http` already exposes `http.use_finish(&!router, hook)` with `FinishInfo`, but `FinishInfo` lacks route pattern, response body size, request headers (for `client_ip` / `X-Request-Id`), and panic details; `std:http` lacks `use_before_boxed` and `use_finish_boxed` for capturing middleware closures; `libs/web` discards `WebErr` and `ErrorMeta` once `on_error` finishes; and `ErrorMeta` only carries a client-facing `msg_buf` with no internal-only cause channel.

---

## 2. Design Principles & Cross-Language Synthesis

The design distills proven practices from C, Rust, Zig, and Odin while obeying Tinfold's five goals ([DECISIONS.md §13](DECISIONS.md#13-what-every-solution-optimizes-for)) and standing constraints (no mutable globals per [DECISIONS.md §3](DECISIONS.md#3-no-host-functions-intrinsics-or-library-code) and [SANDBOX.md §1](SANDBOX.md#1-what-it-protects-against)):

| Source | Adopted practice | Intentionally omitted |
| --- | --- | --- |
| **C (POSIX)** | Serialize the complete JSON line + `\n` into a fixed 4 KiB stack buffer (`STACK_LINE_BYTES = 4096`) on the fast path, spilling into a single 16 KiB local-arena allocation (`MAX_LINE_BYTES = 16384`) only on overflow (reclaimed on return), and emit through a single `std:stream.write` call: zero heap/arena allocations on the fast path, no two-write newline split, safe under memory pressure (OOM falls back to the truncated 4 KiB stack line). | `fprintf` userspace buffering, mutable globals, unchecked `snprintf` truncation that produces invalid JSON. |
| **Odin (`core:log`)** | Explicit `Logger` value configured at the application root and passed down (or held in `AppState`), keeping libraries decoupled from global state and tests deterministic. | Implicit hidden `context` parameter (Tinfold favors explicit borrows and has no hidden context ABI). |
| **Zig (`std.log`)** | Flat scopes (`log.scoped`), fast early level checks before formatting, root-controlled sink/level, zero hidden allocations in libraries. | Root-module `comptime std_options` reverse lookup (Tinfold has no `std -> root` reverse import). |
| **Rust (`tracing` / canonical log lines)** | **Canonical log line (wide event)** per observed HTTP request (Stripe pattern): one flat JSON object at finish with status, duration, route, `client_ip`, `req_id`, and any `WebErr`/panic details; typed zero-alloc field values. | Global subscriber registries, thread-local span stacks, dynamic `Box<dyn Layer>` pipelines. |

### Staged Delivery

The work splits into three independently useful, reviewable layers with clean boundaries:

1. **Stage 1 — `std:log`:** Pure-Tinfold structured JSON-lines logger, bounded stack formatter, `std:stream.write` output, and optional `std:panic` JSON reporter. Zero compiler, runtime, interpreter, or seed changes.
2. **Stage 2 — `std:http` observation extensions:** `use_before_boxed` / `use_finish_boxed`, enriched HTTP-native `FinishInfo` (`query`, `route`, `headers`, `response_body_bytes`, `panic_code`, `panic_site`), and two private, `mem.wipe`-cleared per-request slots on `ht.Reply` (`req_id` and opaque `app_note`) with zero `libs/web` knowledge in `std:http`.
3. **Stage 3 — `libs/web` (`ErrorMeta` internal `cause` + `web:log`):** Centralized `WebErr` dispatch helper, internal-only private `cause` on `ErrorMeta`, finish-only `web_log.install`, and separate opt-in `web_log.install_request_id`.

---

## 3. Stage 1: `std:log`

Pure-Tinfold standard library module (`std/log.tin` + `std/log/writer.tin`) built on `std:stream`, `std:env`, `std:time`, `std:utf8`, `std:json`, `std:fmt/int`, `std:fmt/float`, `std:num`, `std:vec`, and `std:panic`. **Zero compiler intrinsics, zero runtime changes, zero seed changes, zero heap/arena allocations on the `<= 4 KiB` fast path, and at most one immediately reclaimed 16 KiB local-arena allocation on overflow.**

### 3.1 Explicit `Copy` `Logger` (No Mutable Globals)

Tinfold intentionally has no mutable module-level globals ([DECISIONS.md §3](DECISIONS.md#3-no-host-functions-intrinsics-or-library-code), [SANDBOX.md §1](SANDBOX.md#1-what-it-protects-against)). `Logger` is a tiny, immutable, `Copy` value:

- Initialized once in `main` (`lg := log.from_env();` or `lg := log.new(cfg);`), passed as `&Logger` or stored in `AppState` / config structs, and specialized per subsystem via `log.scoped(&lg, "vision")`.
- Works in `--sandbox` without the `env` capability when constructed programmatically with `log.new(cfg)`.
- Isolates subsystems and tests completely (no shared global level or sink state).

### 3.2 Types & API

```tin
import log "std:log"

// Formatting bounds.
pub const MIN_LINE_BYTES: usize = 128;
pub const STACK_LINE_BYTES: usize = 4096;
pub const MAX_LINE_BYTES: usize = 16384; // matches Docker/CRI single-line split limit
pub const MAX_SCOPE_BYTES: usize = 64;   // max escaped output bytes for scope content

// Severity levels in ascending order. `Off` disables all output and is never emitted.
pub type Level enum[u8] {
    Debug = 0;
    Info = 1;
    Warn = 2;
    Error = 3;
    Off = 4;
}

// Timestamp encoding for the `"ts"` field.
pub type Timestamp enum[u8] {
    Rfc3339Ms = 0;   // "2027-01-02T08:32:02.123Z" (UTC, 26 bytes with quotes)
    UnixMs = 1;      // 1798878722123 (JSON integer)
    None = 2;        // omit "ts" (deterministic tests or external timestamping like journald)
}

// Safe standard-stream sink (avoids dangling raw-fd lifetime hazards against `std:file.File`).
// Custom file/pipe destinations use `format_line` + `file.write` / `stream.write` directly.
pub type Sink enum[u8] {
    Stderr = 0;
    Stdout = 1;
}

// Programmatic logger configuration (symmetric with `LOG_LEVEL`).
pub type Config struct {
    min_level: Level;
    ts: Timestamp;
    sink: Sink;
}

// Immutable, `Copy`, borrow-safe logger handle.
// `scope` is stored as `&Slice[u8]` (not `&str`) so capturing `Logger` inside
// long-lived router closures never triggers `E0484`.
pub type Logger struct {
    min_level: Level;
    ts: Timestamp;
    sink: Sink;
    scope: &Slice[u8];
}

// Typed structured field value (zero-allocation borrows & scalars).
pub type Value enum {
    Str: &str;
    Bytes: &Slice[u8];
    BytesTrunc { data: &Slice[u8]; max_bytes: usize; }
    Int: i64;
    Uint: u64;
    Float: f64;
    Bool: bool;
}

pub type Field struct {
    key: &str;
    val: Value;
}
```

#### Constructors & Symmetric Configuration

Environment and programmatic configuration share the exact same parser, defaults, and precedence:

```tin
// Default config: `Level.Info`, `Timestamp.Rfc3339Ms`, `Sink.Stderr`.
pub fun default_config() -> Config

// Parses `"debug" | "info" | "warn" | "warning" | "error" | "off"`
// (ASCII case-insensitive, trimming leading/trailing ASCII space/tab/CR/LF).
// Returns `none` on unrecognized input.
pub fun parse_level(raw: &Slice[u8]) -> ?Level

// Creates a logger from programmatic `cfg`.
pub fun new(cfg: Config) -> Logger

// Creates a default logger (`Info`, `Rfc3339Ms`, `Stderr`).
pub fun default() -> Logger

// Reads `LOG_LEVEL` via `std:env.get(b"LOG_LEVEL")` (one startup allocation, freed before return).
// Falls back to `Level.Info` when absent, empty, OOM, or unrecognized.
// Note: under `--sandbox` without `--allow=env`, `env.get` traps with `NotAllowed` — use `log.new`.
pub fun from_env() -> Logger

// Starts from `base` and overrides `min_level` only if `LOG_LEVEL` is present and valid.
pub fun from_env_with(base: Config) -> Logger

// Returns a copy of `lg` tagged with flat `scope` (emitted as `"scope":"..."` when non-empty,
// clipped to `MAX_SCOPE_BYTES` output bytes at format time). `scope` must outlive the returned `Logger`.
pub fun scoped(lg: &Logger, scope: &str) -> Logger

// Fast inline check so callers can skip expensive field preparation when filtered.
// Always returns `false` when `level == Level.Off` or `lg.min_level == Level.Off`.
@inline
pub fun enabled(lg: &Logger, level: Level) -> bool
```

#### Field Constructors

```tin
@inline pub fun str(key: &str, val: &str) -> Field
@inline pub fun bytes(key: &str, val: &Slice[u8]) -> Field
@inline pub fun bytes_trunc(key: &str, val: &Slice[u8], max_bytes: usize) -> Field
@inline pub fun int(key: &str, val: i64) -> Field
@inline pub fun uint(key: &str, val: usize) -> Field     // casts to u64
@inline pub fun u64(key: &str, val: u64) -> Field
@inline pub fun float(key: &str, val: f64) -> Field
@inline pub fun bool(key: &str, val: bool) -> Field
```

**`E0484` note for callers (`docs/MEMORY.md` §"Text borrows"):** A `Field` struct contains both `key: &str` and borrowed payload slices (`Value.Bytes`, `Value.Str`). Because Tinfold's text-borrow check holds all borrows inside a `&str`-bearing holder still until the holder's last use, callers must finish mutating any local scratch buffer *before* constructing `[Field]` literals that borrow it. Immediate literals inside `log.info(&lg, "msg", [...])` and fixed local `[Field; N]` arrays populated solely from immutable borrows (`web:log`) work without triggering `E0484`.

#### Emission & Pure Formatting

```tin
// Fire-and-forget emitters (never panic; ignore write failures).
pub fun debug(lg: &Logger, msg: &str, fields: &Slice[Field])
pub fun info(lg: &Logger, msg: &str, fields: &Slice[Field])
pub fun warn(lg: &Logger, msg: &str, fields: &Slice[Field])
pub fun error(lg: &Logger, msg: &str, fields: &Slice[Field])
pub fun emit(lg: &Logger, level: Level, msg: &str, fields: &Slice[Field])

// Fallible emitter via `std:stream.write` for callers that need write-error reporting.
pub fun try_emit(lg: &Logger, level: Level, msg: &str, fields: &Slice[Field]) -> void ! IoErr

// Pure, zero-I/O, zero-allocation formatter into caller-owned `dst`.
// Returns `none` if `dst.len < MIN_LINE_BYTES` or `level == Level.Off`.
// Otherwise writes one valid RFC 8259 JSON line ending in `\n` into at most
// `min(dst.len, MAX_LINE_BYTES)` bytes and returns the byte count written.
pub fun format_line(
    dst: &!Slice[u8],
    level: Level,
    ts: Timestamp,
    now_ms: usize,
    scope: &Slice[u8],
    msg: &str,
    fields: &Slice[Field],
) -> ?usize
```

### 3.3 Wire Format, Transactional Overflow & Delivery Semantics

Every formatted line is a **single valid RFC 8259 JSON object terminated by `\n`**:

```json
{"ts":"2027-01-02T08:32:02.123Z","level":"error","scope":"vision","msg":"upstream failed","route":"/api/analyze","model":"openai/gpt-6-luna","status":502,"body":"..."}
```

1. **Zero-allocation stack fast path, single-chunk 16 KiB spill, and single `stream.write` call.**
   - `emit` / `try_emit` format into a stack array `[u8; STACK_LINE_BYTES]` (4 KiB). When the line fits (no overflow — scope clipping alone stays on the stack fast path), they call `std:stream.write(fd, buf[0..n])` (`fd = 2` for `Stderr`, `1` for `Stdout`) once with the trailing `\n` included — **zero heap allocations, zero arena allocations, zero `Drop` calls** (verified via `--mem-hooks`).
   - When the formatted line overflows 4 KiB, a `@cold` spill helper opens a local lexical arena `with arena log_spill(MAX_LINE_BYTES)` and reserves one exact `vec.raw_bytes(MAX_LINE_BYTES)` (16 KiB) buffer — verified via `--mem-hooks` and `--mem-profile=arena-chunks` (`PEAK_CHUNKS=1 ARENAS=1`) to perform a single 16 KiB allocation reclaimed immediately on return. If the spill allocation fails (OOM), `try_emit` falls back to emitting the already-valid truncated 4 KiB stack line.
   - **Honest OS delivery semantics:** `std:stream.write` lowers to `tf_write_all` (`runtime/tinfold-rt.c`), which loops on `EINTR` and partial writes (and tries `send(MSG_NOSIGNAL)` on Linux before falling back to `write(2)`). It eliminates `io.eprintln`'s two-call newline split, but does **not** guarantee OS-level atomicity above `PIPE_BUF`:
     - POSIX pipe atomicity holds up to `PIPE_BUF`: **512 bytes on macOS** (`getconf PIPE_BUF /tmp == 512`) and **4096 bytes on Linux**. Typical structured lines (`< 512 B`) are atomic on pipes on both platforms; lines `513..4096 B` are atomic on Linux pipes and best-effort single-`write` on macOS. Callers needing portable 512-byte pipe guarantees can format directly into `[u8; 512]` via `format_line`.
     - A closed pipe raises `SIGPIPE` in standalone programs (runtime default) unless ignored (`std:net/loop` installs `SIG_IGN`).
     - A saturated blocking stderr pipe can stall the calling thread (including an HTTP network thread).
     - On a partial write failure, a prefix may already have been written; under `--sandbox`, the interpreter truncates output at the configured output quota (`compiler/src/interp/system.tin`).
     - For concurrent multi-process logging to a regular file, open the file with `O_APPEND` or route through a pipe collector.

2. **Envelope & reserved keys.**
   - Mandatory envelope emitted first: `ts` (omitted if `Timestamp.None`), `level` (`"debug"|"info"|"warn"|"error"`), `scope` (only if non-empty), `msg`.
   - Caller `fields` follow in order. Any caller field whose key equals a reserved envelope key (`"ts"`, `"level"`, `"scope"`, `"msg"`, `"_truncated"`) is **skipped** (5 cheap byte comparisons, zero allocation) so caller fields cannot shadow or duplicate envelope keys.
   - All keys are JSON-escaped.

3. **Exact envelope arithmetic & transactional overflow (`MIN_LINE_BYTES = 128`).**
   - `format_line` caps its working slice to `cap = min(dst.len, MAX_LINE_BYTES)`, allowing complete untruncated lines to use up to `cap - 2` bytes (`}\n`, so every complete line `<= 4096 B` stays on the zero-alloc stack path) while tracking the last safe unit/field boundary within `cap - 20` (`,"_truncated":true}\n` = 20 bytes) so any overflow rewinds cleanly without leaving dangling keys or partial UTF-8/escapes. All bounds checks use `needed <= remaining` (never `len + needed <= limit`, avoiding integer overflow).
   - **Exact worst-case fixed envelope budget:**

     | Fragment | Max bytes |
     | --- | ---: |
     | `{"ts":"9999-12-31T23:59:59.999Z"` | 32 |
     | `,"level":"error"` | 16 |
     | `,"scope":""` (punctuation only, when non-empty) | 11 |
     | `,"msg":""` (punctuation only) | 9 |
     | Tail reserve (`,"_truncated":true}\n`) | 20 |
     | **Total fixed overhead** | **88** |

   - At `MIN_LINE_BYTES = 128`, this leaves at least `128 - 88 = 40` bytes (39 bytes before `,"msg":"` plus closing `"`) for escaped `scope` content even with an RFC 3339 timestamp.
   - **Scope budget:** When `scope` is non-empty, its escaped content is bounded to `min(MAX_SCOPE_BYTES, cap - RESERVE - w.len - 11 - 9)` output bytes (reserving its own 11-byte punctuation and the 9-byte `,"msg":""` skeleton). If `scope` is clipped to fit that budget, the formatter sets `w.truncated = true` and **continues** formatting `msg` and subsequent fields normally (it does not abort the line on scope clipping).
   - **Message & transactional caller-field rules:**
     1. `msg` is emitted into `,"msg":"..."` using the bounded string streamer below (clipping cleanly on a UTF-8/escape boundary and setting `w.truncated = true` if `msg` fills the line).
     2. For each non-reserved caller field:
        - Save `mark := w.len`.
        - Write `,"<escaped_key>":` **transactionally** — if the entire key + punctuation does not fit in `cap - RESERVE`, rewind `w.len = mark`, set `w.truncated = true`, and stop. Never truncate a JSON key.
        - **Atomic scalars (`Int`, `Uint`, `Float`/`null`, `Bool`):** format into a stack scratch array `[u8; 64]` (matching `std:fmt/int.format_usize_into`'s `&![u8; 64]` signature; `i64::MIN`-safe magnitude `@cast(usize, -(v + 1)) + 1`; `std:fmt/float.binary64(&!scratch[..25], v)` emitting `null` when `n == 0`). If `scratch_len <= remaining`, copy atomically; otherwise rewind `w.len = mark`, set `w.truncated = true`, and stop.
        - **Strings & byte slices (`Str`, `Bytes`, `BytesTrunc`):** require at least 2 bytes (`""`) in `remaining`; if not, rewind `w.len = mark`, set `w.truncated = true`, and stop. Write opening `"`, then stream indivisible units (plain ASCII runs, single escape sequences `\"`/`\u00xx`, complete valid UTF-8 scalars, `U+FFFD` `0xef 0xbf 0xbd`, or trailing `...`) while `unit_len + 1 <= remaining` (preserving 1 byte for closing `"`, so trailing `...` requires `4 <= remaining`). If any unit does not fit, close `"`, set `w.truncated = true`, and stop.
   - **Finalization:** If `w.truncated`, append `,"_truncated":true}\n`; else append `}\n`. Every output for every capacity `>= MIN_LINE_BYTES` and every byte-level overflow point is strictly valid RFC 8259 JSON.

4. **Single-pass bounded UTF-8-safe escaping (`Bytes` and `BytesTrunc`).**
   - Every byte-backed value (`Bytes`, `BytesTrunc`, `scope`, HTTP `path`/`route`/`query`/`client_ip`, panic `file`/`diagnostic`/`trace`) uses the same single-pass lossy UTF-8 JSON escaper:
     - **Bounded work (`O(output_bytes + fields_examined)`):** calls `std:json.scan_plain_ascii(src, pos, scan_limit)` where `scan_limit = min(src.len, pos + remaining_output_bytes)` so passing a 100 MiB printable buffer scans only `<= 4 KiB`.
     - Control bytes (`< 0x20`), `"`, and `\` escape per RFC 8259.
     - For bytes `>= 0x80`: uses `std:utf8.sequence_width(src, pos)` directly (no repeated `first_invalid` scans). Valid `2..=4`-byte sequences copy atomically if `width + 1 <= remaining`; invalid prefixes advance by `std:utf8.invalid_prefix(src, pos)` and emit `U+FFFD` (`0xef 0xbf 0xbd`, indivisible 3 bytes).
   - **`BytesTrunc { data, max_bytes }` exact boundary contract:**
     - If `data.len <= max_bytes`: streams `data` with no ellipsis (so `max_bytes == 0` with empty `data` emits `""`).
     - If `data.len > max_bytes`:
       - If `max_bytes == 0`: cuts at `0` and emits indivisible `...` (requiring `4 <= remaining` for `..."`, otherwise sets `w.truncated = true`).
       - If `max_bytes > 0`: allows up to 3 bytes of lookahead past `max_bytes` solely to check whether `max_bytes` falls inside a valid UTF-8 scalar starting at `s` in `(num.checked_sub[usize](max_bytes, 3) or 0) .. max_bytes` (via `utf8.sequence_width(data, s) > max_bytes - s`). If so, backs `cut` up to `s` so truncation never fabricates a spurious `U+FFFD`. Streams `data[0..cut]`, then appends indivisible `...` if `4 <= remaining` (otherwise sets `w.truncated = true`).

5. **Timestamp formatting.**
   - `Rfc3339Ms`: `secs = now_ms / 1000`, `ms = now_ms % 1000`, `time.date_of(secs)` -> `"YYYY-MM-DDTHH:MM:SS.mmmZ"`. If `date_of` returns `none` (year `> 9999`), falls back to `UnixMs` integer.
   - `UnixMs`: decimal `u64` via `std:fmt/int.format_usize_into`.
   - `None`: omits `"ts"`.

### 3.4 Optional Panic Reporter (`log.panic_reporter`)

```tin
import log "std:log"
import panic "std:panic"

panic.set_reporter(log.panic_reporter);
```

- **Signature:** plain non-capturing `pub fun panic_reporter(rep: panic.PanicReport)`.
- **Emitted JSON fields:** `ts` (RFC 3339 UTC), `level: "error"` (NOT `"fatal"`, because `std:panic` reporters also fire for caught `worker.run` panics such as HTTP handlers), `msg: "panic"`, `panic: "<Variant>"`, `file`, `line`, `col`, `diagnostic` (lossy UTF-8 excerpt of the first line of `rep.text`, capped to 256 input bytes; note that runtime-rendered `rep.text` may include ANSI color codes if color is enabled and truncates multiline explicit messages at the first `\n`), and `trace` (compact `fn@file:line; ...` streamed directly from `rep.frames` using `std/log.tin`'s private incremental writer, reflecting the runtime's captured frames which the runtime itself caps on deep stacks).
- **Stack & allocation discipline:** Streams directly into a **`[u8; 2048]` stack buffer** (keeping total reporter frame well under `E0607`'s 64 KiB reserve — must be verified with native `E0607` tests on macOS arm64 and Linux x64), with zero heap/arena allocations and zero intermediate `Field` arrays.
- **Explicit runtime caveats:**
  - `runtime/tinfold-rt.c` holds `report_lock` across the custom reporter call; if stderr is a full blocking pipe, `panic_reporter` blocks just like the default runtime reporter.
  - `E0610` double panics bypass custom reporters and write plain text directly to stderr ([RUNTIME.md §2](RUNTIME.md#double-panic)), so stderr cannot be 100% JSON-only on double panic.
  - `PanicReport` carries no HTTP `req_id` (and we intentionally do not add TLS request state to the runtime); correlation between a panic line and the subsequent HTTP 500 canonical line is best-effort by timestamp and `file:line:col` (multiple workers can panic at the same site within the same millisecond).

---

## 4. Stage 2: Minimal `std:http` Observation Extensions

All additions to `std:http` are purely HTTP/runtime-native (zero `WebErr` or `libs/web` concepts). When no `use_finish` hook is registered, `std:http` performs **no additional clock reads, logging allocations, or formatting** (overhead of the extra inline `Reply` bytes and reset check must be measured against unmodified `main` per §7).

### 4.1 Boxed Middleware Registration & Headroom Check

`libs/web` middleware must box capturing closures via `std:closure.heap` to avoid `E0420` (matching existing `http.use_after_boxed`, `http.route_boxed`, `http.use_first_boxed`). Add to `std/http/router.tin` and `std/http.tin`:

```tin
pub fun use_before_boxed(
    r: &!Router,
    boxed: fun<heap>(&Request, &!Response) -> bool ! HttpErr,
) -> void ! HttpErr

pub fun use_finish_boxed(
    r: &!Router,
    boxed: fun<heap>(&FinishInfo) -> void,
) -> void ! HttpErr
```

Also add a stack flag `is_light: bool` on `ht.Response` (set from `light` in `router.tin` — 1 byte on stack, zero heap cost) and a zero-allocation headroom helper:

```tin
// Returns whether appending `name: value\r\n` fits within:
// 1. `MAX_RESPONSE_HEADERS`,
// 2. `Reply.head_limit` (leaving 160 B headroom for HTTP framing headers), and
// 3. for `use_light` requests (`res.is_light`), also fits with `res.out.body.len`
//    inside `Reply.head_limit` so a light reply can never fail the one-write check.
pub fun res_can_fit_header(res: &Response, name: &Slice[u8], value: &Slice[u8]) -> bool
```

### 4.2 Private Per-Request Correlation & Opaque App-Note Slots on `ht.Reply`

Each network thread owns one `ht.Reply`. To keep request identity and application diagnostics private, bounded, and decoupled from `libs/web`, `ht.Reply` holds two **private** inline slots (324 bytes per worker thread ≈ 1.3 KiB for 4 workers, zero heap allocation).

Because Tinfold `priv` restricts field access strictly to the **defining module** ([LANGUAGE.md](LANGUAGE.md#module-paths-and-visibility), `E0469`), the private slot storage and overlap-safe/`mem.wipe` mutators live in **`std/http/diag.tin`** (`ReplyDiag`), embedded as `priv diag: diag.ReplyDiag` inside `ht.Reply` in `std/http/types.tin`, with `ht.new_reply` and delegating wrappers in `std/http/types.tin` and `std/http.tin`:

```tin
// In `std/http/types.tin`:
pub const MAX_REQ_ID_BYTES: usize = 64;
pub const MAX_APP_NOTE_BYTES: usize = 256;

// Inside `pub type Reply struct` (all diagnostic fields private to `std/http/types.tin`):
priv req_id_buf: [u8; MAX_REQ_ID_BYTES];
priv req_id_len: u8;
priv app_note_buf: [u8; MAX_APP_NOTE_BYTES];
priv app_note_len: u16;

pub fun new_reply(
    head: VecBuffer[u8],
    headers: VecBuffer[u8],
    body: VecBuffer[u8],
    head_limit: usize,
    body_limit: usize,
) -> Reply

pub fun reset_reply_diag(out: &!Reply)
pub fun reply_req_id(out: &Reply) -> &Slice[u8]
pub fun reply_app_note(out: &Reply) -> &Slice[u8]
```

Existing internal/eval `Reply { ... }` literals (`std/http/reply.tin`, `evals/mainline/http/static_manifest.tin`, `static_ranged.tin`, `http_scan_and_headers.tin`) migrate to `ht.new_reply(...)` (or `reply.open`).

Public accessors (`std/http.tin`):

```tin
// Stores up to `MAX_REQ_ID_BYTES` bytes (clamped) in `res`'s private request-ID slot.
// Copies overlap-safely first (in case `id` aliases `res_request_id(res)`), then calls
// `std:mem.wipe` on any unused tail `new_len..old_len`.
pub fun res_set_request_id(res: &!Response, id: &Slice[u8])

// Returns the current request ID bytes (empty if unset).
pub fun res_request_id(res: &Response) -> &Slice[u8]

// Stores up to `MAX_APP_NOTE_BYTES` opaque bytes in `res`'s private diagnostic slot
// (single-writer slot owned by the upper application layer, e.g. `libs/web`).
// Copies overlap-safely first, then calls `std:mem.wipe` on any unused tail `new_len..old_len`.
pub fun res_set_app_note(res: &!Response, note: &Slice[u8])
```

#### Critical Lifecycle & Secret-Wiping Invariant (`reset_request` vs `clear_buffers`)

Split `reply.clear` explicitly into two functions (updating `evals/mainline/http/http_first_reply.tin` if `reply.clear` is renamed, or keeping `reply.clear` as the buffer-only clear and adding `reply.reset_request` to preserve compatibility!):

- **`reply.reset_request(out)`:** calls `reply.clear(out)` **and** `ht.reset_reply_diag(out)` (which calls `std:mem.wipe` on `req_id_buf[0..req_id_len]` and `app_note_buf[0..app_note_len]` and resets both lengths to `0`). Called at the start of every new request:
  1. `request.run_checked_step` (before `screen.screen`),
  2. `router.dispatch` (direct test/sync entry point without `run_checked_step`),
  3. `chunked.build_failure` (before `reply.build_status`, keeping `chunked.observe_failure` read-only `&cs.Http`),
  4. `later.build_answer` (before building deferred reply).
  - Because slots are `priv` to `std/http/types.tin` and actively `mem.wipe`d on both shorter overwrites and request reset, a subsequent handler or connection on the same worker thread can never observe stale bytes or forge invalid lengths.
- **`reply.clear(out)` / `http.res_reset(res)`:** clears HTTP status/headers/body/rest_at **only**, preserving `res.is_light`, `req_id`, and `app_note` across `libs/web` `WebErr` resets, `HandlerErr`, `ReplyBuildErr`, and `Panicked` 500 synthesis so `use_finish` always receives them (both `router.tin` `Response` construction sites pass `light`). (Keeping `reply.clear` as buffer-only avoids breaking `http_first_reply.tin`.)

### 4.3 Enriched `http.FinishInfo`

```tin
pub type FinishInfo struct {
    method: wire.Method;
    path: &Slice[u8];              // request path without query (borrowed)
    query: &Slice[u8];             // raw query without '?' (empty if absent)
    route: &Slice[u8];             // matched route pattern, or b"" (see semantics below)
    headers: &Slice[wire.Header];  // request headers (borrowed for observer call only)
    status: u16;
    response_body_bytes: usize;    // intended wire body size in bytes (computed at reply finish)
    duration_us: u64;              // dispatch-to-reply duration (existing HTTP.md contract)
    kind: FinishKind;
    err: ?HttpErr;
    panic_code: ?Panic;            // Some(variant) when kind == Panicked
    panic_site: PanicSite;         // valid when kind == Panicked
    req_id: &Slice[u8];            // from private Reply slot, or b""
    app_note: &Slice[u8];          // opaque bytes from private Reply slot, or b""
}
```

Exact field contracts:
- **`route`:** Passed directly from `router.build_answer`'s already-matched `target` (never re-matched):
  - Exact, parameterized, or wildcard route match → registered pattern (e.g. `b"/api/users/:id"`, `b"/static/*"`).
  - `HEAD` falling back to `GET` → the matched `GET` route's pattern.
  - `use_before` short-circuit returning `false` → the matched route pattern if a route matched, else `b""`.
  - `405 Method Not Allowed`, `not_found` handler, default `404`, or `Screened` → `b""`.
- **`response_body_bytes`:** Intended wire body byte count computed at final reply assembly (before socket write; actual bytes transmitted over the socket are unknown at `use_finish` time):
  - `0` for `HEAD` requests, `204 No Content`, and `304 Not Modified`.
  - `26` for non-`HEAD` `505 HTTP Version Not Supported` (`build_bad_version` writes body into `out.head`).
  - `out.body.len` for all other replies.
- **`headers`:** Borrowed from the already-parsed header slice in `dispatch_started`, `run_checked_step`, and `chunked.observe_failure` (`space[0..parsed.head.header_count]`). Observers must treat `headers` as sensitive (it contains `Cookie` and `Authorization`) and never dump raw headers.
- **`panic_code` & `panic_site`:** Propagated from `worker.run(arg, &!site, ...) or (p)` in `router.tin` and `screen.tin` (zero cost on non-panicking requests).
- **Observation scope:** Preserves the exact [HTTP.md](HTTP.md#observing-immediate-replies) contract: fires once per observed immediate reply (`Completed`, `HandlerErr`, `Panicked`, `ReplyBuildErr`, `Screened`). Pre-routing parse/body-limit refusals (`request.check_in`), queue timeouts (`engine.give_up`), and deferred `res_later` replies remain unobserved in `use_finish`.

---

## 5. Stage 3: `libs/web` (`ErrorMeta` Cause + `web:log`)

### 5.1 Centralized Error Dispatch & Internal-Only `ErrorMeta` Cause

#### Fixing the Naming Footgun & Centralizing 6 Sites
Today, `web.fail(res, err, detail)` writes `ErrorMeta.msg_buf`, which `default_on_error` sends directly to the client. Naming an internal-only field `detail` would invite accidental secret leaks. Furthermore, the `http.res_reset` + `on_error` sequence is duplicated at six call sites (`libs/web/web.tin:188, 199, 337` and `libs/web/auth.tin:98, 105, 114`).

Changes in `libs/web/error.tin`, `libs/web/res.tin`, `libs/web/web.tin`, and `libs/web/auth.tin`:

1. **Inline private internal-only `cause` on `ErrorMeta` (`libs/web/error.tin`):**
   ```tin
   pub const MAX_CODE_BYTES: usize = 32;
   pub const MAX_MSG_BYTES: usize = 96;
   pub const MAX_CAUSE_BYTES: usize = 160;

   pub type ErrorMeta struct {
       code_buf: [u8; MAX_CODE_BYTES];
       code_len: u8;
       msg_buf: [u8; MAX_MSG_BYTES];          // client-safe message (sent by default_on_error)
       msg_len: u8;
       priv cause_buf: [u8; MAX_CAUSE_BYTES]; // INTERNAL-ONLY diagnostic cause (NEVER sent to clients)
       priv cause_len: u8;
       retry_after_sec: u32;
   }
   ```
   - All functions manipulating `priv cause_buf` / `priv cause_len` live in **`libs/web/error.tin`** (`set_cause`, `reject_internal`, `meta_cause`, `prepare_web_error`); `Res`-taking convenience wrappers (`web.fail_internal`, `web.fail_cause`, `web.set_cause`) live in `libs/web/res.tin` and delegate to `errs.*` (preserving acyclic imports `error <- ctx <- res <- web`).
   - `priv cause_buf` / `priv cause_len` prevents accidental field access in custom `ErrorFn`s (zero external `ErrorMeta { ... }` struct literals exist in the repo; all callers use `empty_meta()` / `web.fail*`).
   - `errs.default_on_error` **never** reads `cause_buf`.
   - Callers must still never put raw credentials, tokens, or secrets into `cause` (logs are operator-visible).

2. **New helpers (existing `fail`, `fail_code`, `fail_retry`, `reject_meta` stay 100% source-compatible; parameter renamed `detail` -> `msg` in docs/signatures):**
   ```tin
   // In `libs/web/error.tin`:
   pub fun err_name(err: WebErr) -> &<static>Slice[u8]
   pub fun err_to_u8(err: WebErr) -> u8
   pub fun err_from_u8(tag: u8) -> ?WebErr
   pub fun set_cause(meta: &!ErrorMeta, cause: &str)
   pub fun reject_internal(meta: &!ErrorMeta, cause: &str) -> WebErr
   pub fun meta_cause(meta: &ErrorMeta) -> &str   // explicit read accessor for non-web:log error handlers

   // In `libs/web/res.tin` (re-exported by `libs/web/web.tin`):
   // Sets internal-only cause (UTF-8 boundary-clamped to `MAX_CAUSE_BYTES`), leaves client
   // `msg_len = 0` (generic "internal server error"), and returns `WebErr.Internal`.
   pub fun fail_internal(res: Res, cause: &str) -> WebErr
   pub fun fail_cause(res: Res, err: WebErr, msg: &str, cause: &str) -> WebErr
   pub fun set_cause(res: Res, cause: &str)
   ```

3. **One centralized `errs.prepare_web_error` helper (called by all 6 sites in `web.tin` and `auth.tin` before `on_error`):**
   - Encodes `(err, code, cause)` into a compact `<= 196 B` binary `app_note`:
     `[version: u8 = 1, err_tag: u8, code_len: u8, cause_len: u8, code_bytes..., cause_bytes...]`
     and writes it via `http.res_set_app_note(raw_res, note)`.
   - Calls `http.res_reset(raw_res)` (which preserves `req_id` and `app_note`).
   - Each call site then invokes `on_error(raw_req, raw_res, err, meta)` directly (keeping borrow-checker summaries non-higher-order).
   - Because recording happens centrally *before* `on_error`, custom `web.with_on_error` formatters (browser HTML, 307 redirects, custom JSON) automatically include `web_err`, `code`, and `cause` in the canonical log line.
   - **Single-writer note:** `http.res_set_app_note` is a single per-request opaque slot owned by `libs/web` when using `web:log`; application code should not overwrite `res_set_app_note` after `WebErr` handling.

4. **Defensive `app_note` decoding in `web:log`:**
   Because `http.res_set_app_note` is public in `std:http`, `web:log` treats `info.app_note` as untrusted bytes and validates every invariant before decoding:
   - `note.len >= 4`
   - `note[0] == 1` (supported version)
   - `errs.err_from_u8(note[1])` returns `Some(web_err)`
   - `code_len := @cast(usize, note[2]) <= errs.MAX_CODE_BYTES` (`32`)
   - `cause_len := @cast(usize, note[3]) <= errs.MAX_CAUSE_BYTES` (`160`)
   - `note.len == 4 + code_len + cause_len` (exact length check in `usize`)
   - `code` and `cause` are passed to `std:log` as `log.bytes` (lossy UTF-8 JSON-escaped, **never** unchecked `&str` conversion).
   - If any check fails, `web:log` ignores `app_note` and logs the HTTP outcome normally.

### 5.2 `web:log` Middleware (`libs/web/log.tin`)

Access logging and request-ID correlation are cleanly separated into two composable startup calls so apps that only want finish-only logging keep `std:http`'s `answer_directly` fast path and pay zero `getentropy` cost per request.

#### 1. Canonical Access & Error Logger (Finish-Only, 1 Hook)

```tin
import web_log "web:log"

pub type Config struct {
    proxy: web_ip.ProxyConfig;
    slow_ms: u64;                       // duration_us / 1000 >= slow_ms -> Warn (0 disables; default 1000)
    log_healthz: bool;                  // default false (skips fast non-error 2xx/3xx on "/healthz")
    skip_paths: &Slice[&Slice[u8]];     // extra exact paths skipped on fast non-error 2xx/3xx (must outlive router)
    debug_prefixes: &Slice[&Slice[u8]]; // fast non-error 2xx/3xx prefixes logged at Debug (must outlive router)
    trust_request_id: bool;             // read validated unique X-Request-Id when Reply slot is empty (default false)
    include_query: bool;                // log bounded raw query? default FALSE (never leaks tokens/codes)
}

// Defaults: inherits `wcfg.proxy`, slow_ms = 1000, log_healthz = false,
// empty skip_paths/debug_prefixes, trust_request_id = false, include_query = false.
pub fun default_config(wcfg: &web.AppConfig) -> Config

// Installs ONE `http.use_finish_boxed` hook (atomic startup registration; preserves `answer_directly`).
// Captures `lg` and `cfg` by value; any slices inside `lg.scope`, `cfg.proxy.header`,
// `cfg.skip_paths`, and `cfg.debug_prefixes` (and their elements) must outlive `router`.
pub fun install(router: &!http.Router, lg: log.Logger, cfg: Config) -> void ! http.HttpErr
```

#### 2. Separate Opt-In Request-ID Correlation Middleware

```tin
pub type RequestIdConfig struct {
    trust_incoming: bool;   // accept validated unique incoming X-Request-Id (default false)
    generate: bool;         // generate 16 lowercase hex chars via std:random.fill (default true)
    echo_header: bool;      // opt-in: echo X-Request-Id on response via use_after_boxed (default false)
}

pub fun default_request_id_config() -> RequestIdConfig

// Startup-only registration of `use_before_boxed` (and `use_after_boxed` if `echo_header`).
// If registration returns `OutOfMemory`, the caller must discard the router (startup-only).
// Note: installing `use_before`/`use_after` disables `std:http`'s `answer_directly` fast path
// for default 404/405 replies.
pub fun install_request_id(router: &!http.Router, cfg: RequestIdConfig) -> void ! http.HttpErr
```

Request-ID rules:
- **Incoming validation (`trust_incoming` / `trust_request_id`):** uses unique-header lookup (reusing `web:ip`'s duplicate-rejection logic — duplicate `X-Request-Id` headers are rejected). Accepted iff length is `1..=64` and every byte is in `[A-Za-z0-9._-]`.
- **Generation:** fills 8 random bytes via `std:random.fill` and hex-encodes into 16 lowercase ASCII chars (zero shared mutable state across threads). On `RandomErr.NoRandomness`, **omits** `req_id` cleanly (no `process.pid()` / `time.now_us()` fallback, avoiding thread collisions, PID exposure, and `--sandbox` `process` capability traps).
- **Handler access:** `web.req_id(res: Res) -> &Slice[u8]` (forwarding `http.res_request_id(res.raw)`) lets handlers pass `log.bytes("req_id", web.req_id(res))` into upstream/domain logs.
- **Response echoing (`echo_header = true`, opt-in):** skips insertion when `id.len == 0` (generation disabled or entropy failed); otherwise calls `http.res_can_fit_header(res, b"X-Request-Id", id)` (which accounts for `MAX_RESPONSE_HEADERS`, framing headroom, and `res.out.body.len` on `use_light` requests) and checks `!http.res_has_header(res, b"X-Request-Id")` before adding the header, swallowing any error. **Callers must register `install_request_id` as the last response-mutating `use_after` hook** (after `web_headers.install_after` and `web_cors.install_after`) so no later hook consumes the remaining header/head budget. Note that `HandlerErr` and `Panicked` responses bypass `use_after` in `std:http`.

#### 3. Severity Precedence, Shared Formatting & Anti-DoS Field Priority

**Severity precedence (evaluated *before* path suppression so custom redirect formatters never hide errors):**
1. `status >= 500` or `kind is Panicked | HandlerErr | ReplyBuildErr` or decoded `web_err is Internal | BadGateway | ServiceUnavailable` → **`Level.Error`**
2. `status >= 400` or any other decoded `web_err` → **`Level.Warn`**
3. `cfg.slow_ms > 0 && (info.duration_us / 1000) >= cfg.slow_ms` → **`Level.Warn`** (even on `/healthz` or `debug_prefixes`)
4. `(!cfg.log_healthz && path == "/healthz")` or `path` in `cfg.skip_paths` → **suppressed** (returns immediately)
5. `path` starts with any prefix in `cfg.debug_prefixes` → **`Level.Debug`**
6. Otherwise (`2xx`/`3xx`) → **`Level.Info`**

If `!log.enabled(&lg, level)`, returns immediately without formatting or writing.

**Shared formatting via `std:log.emit` (zero duplicated formatter code):**
Every HTTP field borrows immutable `FinishInfo` slices, static literals, or scalars (no mutable scratch buffers are touched after field construction, avoiding `E0484`). `web:log` populates a fixed local `[log.Field; 20]` array in priority order (`n: usize`) and calls `log.emit(&lg, level, "http.request", fields[0..n])` directly — reusing `std:log`'s transactional formatter, escaping, and overflow contract with zero extra public writer API.

**Anti-DoS field priority order:**
High-value outcome, timing, correlation, and error fields come **first**, before any client-controlled strings, and every client-controlled string is individually bounded so an 8 KiB request path/query can never erase `status`, `duration_us`, `req_id`, or `cause`. Note that `bytes_trunc` caps **input bytes** (escaped JSON output may expand up to 6× for control characters); `scope` is capped in **output bytes**:

| Order | Field(s) | Cap & unit | Notes |
| --- | --- | --- | --- |
| 1 | `ts`, `level`, `scope`, `msg` | Envelope (`scope <= 64` output B; `msg = "http.request"`) | Emitted by `std:log` |
| 2 | `status`, `duration_us`, `response_body_bytes`, `method` | Fixed scalars / short static str | Always present |
| 3 | `kind` (if `!= Completed`), `slow` (if slow) | Short static str / `true` | Omitted on normal fast requests |
| 4 | `req_id` | `<= 64` input B (ASCII `[A-Za-z0-9._-]`) | From `info.req_id`, or validated unique `X-Request-Id` header if `trust_request_id` |
| 5 | `web_err`, `code`, `cause` | `<= 32`, `<= 32`, `<= 160` input B | Defensively decoded from `info.app_note` |
| 6 | `http_err` | Short static str | Present on `HandlerErr` (kept separate from `web_err` when both occur) |
| 7 | `panic`, `file`, `line`, `col` | `file <= 128` input B (`bytes_trunc`), scalars | Present on `Panicked` |
| 8 | `route` | `<= 128` input B (`bytes_trunc`) | Present when non-empty |
| 9 | `client_ip` | `<= 64` input B (`bytes_trunc`) | From `web_ip.client_ip_from_headers(info.headers, &cfg.proxy)` (same trust/duplicate/XFF/UTF-8 rules as `web_ip.client_ip`; validates UTF-8, not IP syntax) |
| 10 | `path` | `<= 256` input B (`bytes_trunc`) | Never includes `?query` |
| 11 | `query` | `<= 256` input B (`bytes_trunc`) | Only when `cfg.include_query && info.query.len > 0` |

### 5.3 Out of Scope for v1: Deferred Replies (`res_later` / `web:later`)

Deferred replies (`http.answer_with` / `libs/web/later.tin`) are **intentionally excluded from v1**:
- `http.answer_with` consumes request input (`input.drop_first`) before returning, invalidating `later_head` borrows, and returns only a `bool` (ticket consumed) without reporting whether `web:later.answer_typed` or `later.build_answer` substituted a `500` or whether the client disconnected (`Gone`).
- `http.LaterRequest` carries only `ticket` and `tag` (no `req_id`, `route`, or start clock).
- Supporting deferred logging cleanly requires a dedicated follow-up design (bounded pre-consumption request snapshot + real final-answer status/bytes result from `http.answer_with` + explicit `Gone` handling).

---

## 6. Impact on Real Application Code (`buff-meter`)

**`main.tin`:**
```tin
panic.set_reporter(log.panic_reporter);
lg := log.from_env();

lcfg := web_log.default_config(&wcfg);
lcfg.slow_ms = 1000;
lcfg.log_healthz = false;
web_log.install(&!router, lg, lcfg)!;
// Optional correlation IDs (install after web_headers / web_cors if echo_header = true):
// web_log.install_request_id(&!router, web_log.default_request_id_config())!;

log.info(&lg, "listening", [log.bytes("host", &host), log.uint("port", port)]);
```
Deletes `log_http_err` (~30 lines) and manual logging in `api_on_error` / `map_http_err`; handlers use `web.fail_internal(res, "firestore timeout")` to log causes without leaking to clients.

**`vision.tin`:**
```tin
vlg := log.scoped(&cfg.logger, "vision");
log.error(&vlg, "upstream failed", [
    log.str("route", "/api/analyze"),
    log.bytes("model", used_model),
    log.int("status", st),
    log.bytes_trunc("body", &raw_resp, 400),
]);
```
Deletes `log_vision_err` (~16 lines) and eliminates silent log drops on non-UTF-8 or mid-character-truncated upstream bodies.

---

## 7. Verification & Benchmarking Plan

### Evals (`evals/mainline/log/`, `evals/mainline/http/`, and `evals/mainline/web/`)

1. **`std:log` formatter & exhaustiveness (`evals/mainline/log/`):**
   - Every output capacity `0..=4096`: `< 128` returns `none`, `>= 128` never panics and parses cleanly with `std:json.parse`.
   - Overflow at **every single byte offset** of a key, escape sequence, number, `...`, scope clipping, and 2/3/4-byte UTF-8 sequence: always valid RFC 8259 JSON with no dangling `"key":`, ending in `,"_truncated":true}\n`.
   - `Level.Off` passed to `emit` (no-op) and `format_line` (`none`); reserved envelope keys (`ts`, `level`, `scope`, `msg`, `_truncated`) skipped; `LOG_LEVEL` parsing symmetry (`from_env`, `from_env_with`, `parse_level`).
   - Escaping of all control bytes `0x00..0x1f`, `"`, `\`, valid UTF-8, invalid UTF-8 (`U+FFFD`), `BytesTrunc` at `max_bytes = 0, 1, 2, 3, ...` (including `E2 82 AC` vs `E2 82 41` at `max_bytes = 2`, empty vs non-empty at `max_bytes = 0`), bounded scan work on large slices, `NaN`/`±Inf` -> `null`, `i64::MIN`/`u64::MAX`, RFC 3339 + year `> 9999` fallback.
   - Zero allocations (`--mem-hooks`): `log.format_line`, `log.emit`, and `log.panic_reporter` must emit **0 `HeapAlloc` and 0 `ArenaAlloc`**.
   - Closed/saturated pipe behavior characterization (including multi-thread pipe writes `<= 512 B` parsing cleanly).
   - Native `E0607` stack overflow on both macOS arm64 and Linux x64 verifying `log.panic_reporter` completes inside the 64 KiB reserve without double-panicking.
2. **`std:http` + `web:log` (`evals/mainline/http/` and `evals/mainline/web/`):**
   - `use_before_boxed` and `use_finish_boxed` capturing `Logger`/`Config`.
   - Oversized 8 KiB HTTP path & query (with `max_header_bytes > 8192` so the request reaches observation): `status`, `duration_us`, `req_id`, and `web_err`/`cause` all survive intact.
   - Alternating connections on one worker thread (normal `WebErr` with `cause`, shorter overwrite, clean 200, malformed chunked request): zero stale `req_id` or `cause` leakage.
   - Defensive `app_note` decoding: arbitrary, truncated, wrong-version, out-of-range length, invalid `WebErr` tag, and non-UTF-8 bytes in `app_note` never crash or corrupt logs.
   - Header limits & `use_light` boundary: 64-header limit, `write_buf_bytes` limit, and **`use_light` with `write_buf_bytes = 512` + 440 B body + `echo_header = true`** (both normal 200 and formatted `WebErr` after `res_reset`) — logging must never turn a valid response into a 500.
   - `HEAD`, `204`, `304`, `505` `response_body_bytes` accuracy; `route` pattern on exact/param/wildcard/`HEAD`-fallback/`before`-short-circuit/`405`/`404`/`Screened`.
   - Custom `web.with_on_error` returning 302 on a skipped path after `web.fail_internal`: still logged at `Error` with `cause`, never sent to client; formatter returning `HttpErr` logs both `web_err` and `http_err`.
   - Duplicate `X-Request-Id` rejected; invalid chars/length rejected; `client_ip` via `SingleHeader`/`RightmostXff` preserving duplicate rejection.
   - Note on allocations: distinguish **0 allocations in `log.format_line` / `web:log` formatting** from `std:http/finish.tin`'s existing `with arena observer` scope (which opens a lexical arena and `worker.run` boundary per observed finish).

### Benchmarks ([DECISIONS.md §13](DECISIONS.md#13-what-every-solution-optimizes-for))

Measured on macOS arm64 (`--release` vs `rustc -O`, exact byte-for-byte 50,000,000 B output across 200,000 iterations of a 6-field RFC 3339 line):

| Benchmark | Tinfold (`--release`) | Rust (`rustc -O` hand-written baseline) | Notes |
| --- | ---: | ---: | --- |
| `format_line` (6 mixed fields + RFC 3339 ms) | **192 ns/line** | 158 ns/line | Tinfold includes UTF-8 validation, transactional overflow, and reserved-key checks; 0 heap/arena allocs |
| Binary size (bench program) | **288 KiB** | 478 KiB | Tinfold binary is 40% smaller |
| Fast path (`<= 4 KiB`) memory (`--mem-hooks`) | **0 allocs** | — | 0 `ArenaCreate`, 0 `HeapAlloc`, 0 `ArenaAlloc` |
| Spill path (`6 KiB` line, `--mem-profile=arena-chunks`) | **1 chunk (16 KiB)** | — | `PEAK_CHUNKS=1 ARENAS=1`, freed before return |
| HTTP dispatch (`off`, 100k iters) | **122 ns/req** | — | Baseline with `ReplyDiag` slots + `ErrorMeta.cause` |
| HTTP dispatch (`finish-only`, filtered) | **169 ns/req** (+47 ns) | — | Preserves `answer_directly` fast path |
| HTTP dispatch (`id-only`, `getentropy`) | **652 ns/req** | — | Dominated by OS `getentropy` syscall |
| HTTP dispatch (`full`, filtered) | **701 ns/req** | — | `install_request_id` + `install` |

---

## 8. Concise Documentation & Language Spec Update Plan

Because `std:log` and `web:log` introduce **zero language syntax, zero new intrinsics, and zero compiler/runtime/sandbox changes**, core language specs (`docs/LANGUAGE.md`, `docs/MEMORY.md`, `docs/RUNTIME.md`, `docs/SANDBOX.md`) require **no semantic edits**. Library & overview docs updated:

| Stage | Files updated | Concise change |
| --- | --- | --- |
| **Stage 1 (`std:log`)** | `docs/LOGGING.md` | Status set to Implemented; recorded Option 2 spill behavior and macOS arm64 benchmark/profiler numbers vs Rust (`DECISIONS.md §13`). |
| **Stage 1 (`std:log`)** | `docs/README.md` | Added 1-line link under *Standard & First-Party Libraries* pointing to `docs/LOGGING.md`. |
| **Stage 1 (`std:log`)** | `docs/langref/stdlib-overview.md` | Added 1 row for `std:log` (`Logger`, `Field`, `format_line`, `panic_reporter`) in *Text, I/O, Networking, and System*. |
| **Stage 2 (`std:http`)** | `docs/HTTP.md` | Added `use_before_boxed`, `use_finish_boxed`, `res_can_fit_header`, `res_set_request_id`/`res_request_id`, `res_set_app_note`, and the new `FinishInfo` fields under *Observing immediate replies*. |
| **Stage 3 (`libs/web`)** | `docs/WEB.md` | Added `web:log` bullet under *Built-In Middleware & Helpers*, documented `ErrorMeta` internal `cause` + `fail_internal`/`fail_cause`, added `libs/web/log.tin` to *Key Files*, and linked `docs/LOGGING.md` under *Related Docs*. |

---

## 9. Resolved Design Decisions

1. **Explicit `Copy` `Logger` only:** Zero compiler/runtime/interpreter/seed surface area, sandbox-clean, test-isolated.
2. **Latency field name (`duration_us: u64`):** Exact for sub-ms Tinfold handlers, integer-fast, matches `FinishInfo.duration_us`.
3. **Default timestamp format:** `Timestamp.Rfc3339Ms` (`"2027-01-02T08:32:02.123Z"`), with `UnixMs` and `None` available via `Config`.
4. **4 KiB stack fast path + single 16 KiB local-arena spill:** Zero allocations for all lines `<= 4096 B`, one immediately reclaimed 16 KiB local-arena allocation for `4097..=16384 B` (matching Docker/CRI's 16 KiB log split limit) with OOM fallback to the 4 KiB stack line, and strictly 2 KiB stack-only for `panic_reporter`.
