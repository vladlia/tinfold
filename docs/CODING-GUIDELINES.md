# Tinfold Coding Guidelines

Language-specific engineering rules built on the **five foundational goals** in [DECISIONS.md §13](DECISIONS.md#13-what-every-solution-optimizes-for) (**Speed**, **Low memory use**, **Compact source**, **Tinfold idioms**, **Human readability**). For syntax and API lookup, see [AGENT-REFERENCE.md](AGENT-REFERENCE.md).

---

## 1. Foundation: The Five Goals

Every change must satisfy all five goals in [DECISIONS.md §13](DECISIONS.md#13-what-every-solution-optimizes-for):

1. **Speed** — measure hot paths before and after; avoid redundant scans, copies, and syscalls.
2. **Low memory use** — fixed limits, scoped arenas, buffer reuse, and prompt return of large buffers to the OS.
3. **Compact source** — shortest clear form; reuse `std/`, avoid speculative layers, keep binaries small.
4. **Tinfold idioms** — enforce invariants with linear types, borrows, optionals, and `match` instead of runtime flags.
5. **Human readability** — plain names, short functions, comments that explain *why*.

When two goals conflict, measure first and document the tradeoff next to the code.

---

## 2. Memory, Arenas & Physical Footprint

1. **Never accumulate loop or request allocations in `main`'s root arena.** Wrap per-iteration, per-request, or temporary work in `with arena scratch { ... }`, or allocate once outside the loop and reuse via `vec.clear` / `strbuf.clear` / `reset`.
2. **Right-size `with arena name(chunk_bytes)` for co-lived tables.** The default arena chunk is `4 KiB` and the `mmap` threshold is `64 KiB`. Packing a subsystem's co-lived tables (e.g. a worker, decoder, or parser) into one appropriately sized arena chunk avoids dozens of `< 64 KiB` `malloc` calls and `malloc_good_size` slack.
3. **Preallocate exact capacity and keep index records minimal.** When item count is known or cheaply countable, allocate once with `with_cap` instead of doubling, and store the narrowest offset representation (e.g. one end index instead of `(start, end)` pairs) to halve index memory and page faults.
4. **Choose the minimal provably sufficient integer width for stored fields and tables.** Use `u8`, `u16`, or `u32` instead of `usize` in structs, enum payloads, and `VecBuffer`/`Slice`/`Map` tables whenever a hard bound guarantees the value cannot overflow — either from a static/protocol limit, an existing invariant, or an explicit boundary check that fails cleanly rather than truncating or introducing arbitrary new user-facing limits. Keep register-resident loop counters, slice indices, 64-bit bitsets, SWAR control words, and unbounded sizes as `usize`/`u64`, and verify struct alignment/padding so narrowing actually reduces footprint (and avoids hot-loop regressions).
5. **Use `vec.raw_bytes` for large scratch/I/O buffers you overwrite before reading.** Avoid eager zero-filling (`calloc`) on buffers that may stay partially or completely unused. When `>= 64 KiB`, size buffers to exact `16 KiB` multiples (macOS arm64 VM page size) so untouched pages stay un-faulted.
6. **Avoid dual-slab peaks on large table growth.** For `Copy` tables, prefer in-place `realloc` + split over keeping old and new slabs live simultaneously (cap speculative in-place moves to small entries, e.g. `<= 64 B`).
7. **Size buffers to their actual protocol, not a generic worst-case default.** Separate role-specific configurations (e.g. accept-only loop vs I/O worker; coalesced control ring vs data ring) so idle roles don't materialize unused slabs.
8. **Expose reusable `*_into` and `reset` APIs for hot libraries.** For buffer-producing APIs (`decompress_into`, `open`/`reset`/`step`), clear the destination at entry and on error while preserving capacity and allocator. For in-place struct decoders (`decode_into`), document when `dst` may be partially modified on error. Verify zero steady-state allocations with `--mem-hooks`.
9. **Stream instead of materializing intermediate structures.** Parse/decode directly from `&Slice[u8]`/`&str` into caller-owned targets, keeping any transient scratch inside a nested `with arena`.
10. **Keep per-thread (`thread_local`), runtime caches, and hot static data tiny.** Do not raise per-thread runtime caches (e.g. `ARENA_LARGE_CACHE_MAX`) to hide caller-side allocation churn — reuse the buffer in the caller instead. Share cold serialized buffers under a lock and keep large cold static arrays out of hot `__DATA`/`__bss` pages.

---

## 3. Speed, Hot Loops & Cross-Architecture (`arm64` + `x86_64`)

1. **Zero-copy views first.** Operate on `&Slice[u8]` and `&str` slices rather than copying into owned strings or vectors.
2. **Precompute lookup tables at `comptime`.** Build CRC, Huffman, classify, or fixed crypto tables with ordinary Tinfold loops and publish them with `meta.publish_slice` so startup and stack cost are zero.
3. **Use SWAR / word-at-a-time before `asm`.** Try `bytes.read_word_le`, branchless fast paths, and constant-length root slices (to let `--prove-checks` eliminate bounds checks) before reaching for target assembly.
4. **Reserve `asm` blocks for proven bottlenecks in `std/` only, with explicit ISA guards.** Keep a readable, bit-for-bit identical pure-Tinfold fallback beside every `asm` block ([ASSEMBLY.md](ASSEMBLY.md)), and never put `asm` in `compiler/src/`. Never assume `x86_64` feature parity with Apple Silicon: check CPU feature flags (`AVX2`, `PCLMULQDQ`, `SSE4.2`, `BMI2`, `ADX`, `SHA-NI`) — e.g. Xeon servers often have `AVX2`/`ADX`/`PCLMULQDQ` without `SHA-NI`, while Apple Silicon has hardware `SHA-256`/`SHA-512`/`PMULL`/`CRC32`.
5. **Hoist loop-invariant slices, lengths, and state into locals.** Avoid repeated field reloads and unnecessary refilling/re-hashing inside inner loops; resume fast paths promptly after boundary/wraparound handling.
6. **Avoid multi-value helper returns inside tight inner loops.** Returning tuples/structs or `?T ! E` on every byte or iteration adds register shuffling and zero-store overhead on both `x86_64` and `arm64`. Keep tight scans in one loop.
7. **Respect L1i cache and TLB differences across CPUs.** Apple Silicon Super cores have a large L1i (`192 KiB`, `128 KiB` on Efficiency cores) compared to `x86_64` servers (`32 KiB`): aggressive `@inline` on large math/crypto helpers can win on M-series while regressing Xeon. Likewise, keep large table entry strides compact so hot working sets stay inside L2/STLB limits.
8. **Batch syscalls and amortize I/O bookkeeping.** Drain ready events per `epoll`/`kqueue` turn, reuse connection/buffer slots, and avoid per-request `malloc`/`mmap` or redundant socket syscalls.

---

## 4. Tinfold Idioms & Ownership

1. **Encode lifecycle and ownership in types.** Use move-only `<s>`-backed handles (`Decoder<s>`, `Loop<s>`, `Client<s>`) and explicit `<out>` return backing (`VecBuffer[u8]<out>`) so callers control where memory lives.
2. **Fail-safe limits, never implicit unbounded growth.** Require explicit `Limits` / `max_out` on untrusted parsers and decoders (with `0` meaning zero bytes allowed, never unlimited).
3. **Use `error` enums, `?T`, and `is` predicates.** Prefer `x is Some` / `x is None`, `or`, `?`, and exhaustive `match` over sentinel integers or boolean status flags.
4. **Explicit state machines, zero hidden I/O.** Protocol and codec modules (`std:http/proto`, `std:deflate`, `std:gzip`) take byte slices, return explicit `Step`/`Status`, and transition to a sticky `Failed` state on error until `reset`.
5. **Free-function module style everywhere.** Call `mod.fn(&x)` or `mod.fn(&!x)` with small, focused modules.

---

## 5. Compact Source & Structure

1. **Small functions, low cyclomatic complexity.** Extract focused helpers rather than growing monolithic `match` blocks or multi-pass functions; keep every file clean under `tinfold lint` and `tinfold fmt`.
2. **Tables over hardcoded lists.** Keywords, intrinsics, instructions, diagnostics, and well-known names live in data tables, never scattered `if`/`match` chains.
3. **Symmetric configuration.** Every runtime behavior configurable via environment variable or CLI flag must also be configurable programmatically with identical defaults, validation, and precedence.
4. **Declaration documentation.** Put the contiguous `//` comment block above all tags on a type or function. Keep the tags directly above the declaration.

---

## 6. Measurement & Verification

1. **Measure both `arm64` (macOS) and `x86_64` (Linux) sequentially on quiet hosts.** Rotate variant order per round to cancel thermal drift and scheduling bias; never trust timings taken under heavy host load.
2. **Use the right memory metric per OS.** On macOS `arm64` (`16 KiB` pages), measure `phys_footprint` (`/usr/bin/time -l`, `footprint -p`, `vmmap -w`, `--mem-profile=verbose`). On Linux `x86_64` (`4 KiB` pages), use `/usr/bin/time -f '%M'` (`MaxRSS`, noting shared-library mappings) for batch runs and `/proc/<pid>/smaps_rollup` `PSS` for servers.
3. **Benchmark every module in `std/` or `libs/` against its established Rust counterpart.** Verify identical outputs, profile with `--cpu-profile` / `--mem-profile`, and optimize until it matches (or document the remaining gap and what would close it).
4. **Write compact behavioral evals and test memory contracts explicitly.** Check observable outputs, error paths, and boundary sizes — not internal implementation steps. Add `--mem-hooks` evals for zero-allocation steady-state paths and capped-arena (`with arena tiny(4096, limit)`) evals for `OutOfMemory` recovery.
5. **Run lint and `scripts/ready.py check` (or `scripts/ready.py land <pr>`) before merging.** Lint changed `.tin` files with their `scripts/lint-limits.txt` ceilings (`python3 scripts/lint-sources.py <compiler> -- <changed-files>`), and let the [quick gate](FAST-GATE.md#merge-gate-and-main-verification) check the diff and changed evals. Background main verification covers macOS + Linux IR fixed points, debug/release/interpreter evals, lint, formatting, and `scripts/diagnostics-coverage.sh`.
