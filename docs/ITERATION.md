# Built-In and Zero-Friction Iteration (`Iterable` and `RefIterable`)

**Status:** Implemented (worktree `spec/iterable-everywhere`, Option B)  
**Related docs:** [Language](LANGUAGE.md#container-iteration) · [Memory and ownership](MEMORY.md) · [Strings](STRINGS.md#42-trait-implementations-and-collections) · [Design decisions](DECISIONS.md) · [Diagnostics](DIAGNOSTICS.md)

---

## 1. Problem Statement & Root Causes

Today, iterating over standard containers with `for x in c` fails unless `std:col` happens to be loaded somewhere in the program (because `compiler/src/check/lower.tin:1826-1859` searches registered impls globally, a missing direct `std:col` import fails whenever no other module in the program pulls `std:col` in), and several containers, slice forms, and ownership edge cases have bugs even when `std:col` is present:

1. **Core preload is incomplete (`compiler/src/tables.tin:811`):** `core_modules` preloads `[std/drop, std/iter, std/nullable]`. `std/iter.tin` defines `Iter`, `Iterable`, `SliceIter[T]`, and `impl[T: Copy] Iterable for Slice[T]`, leaving `RefIterable`, `SliceRefIter[T]`, `VecIter[T]`, and `VecBuffer[T]` impls out of the preloaded set. (Bare `for x in v` on a `VecBuffer[T]` fails with `E0529` without `std:col`, whereas `for x in &v` only succeeds via `&VecBuffer[T]` → `&Slice[T]` coercion.)
2. **Container impls are trapped in `std/col.tin`:** `Iterable` and `RefIterable` implementations for `VecBuffer[T]`, `ChunkedBuffer[T]`, `Map[K, V]`, `Set[K]`, and `Queue[T]` live in `std/col.tin` (marked "Mainline compiler only" because `std/col.tin`'s generic algorithms `count`, `extend_from`, `fold`, `each`, and `to_vec` use `for x in src`, which the C11 bootstrap seed does not lower). A program importing `std:vec`, `std:map`, `std:set`, `std:queue`, or `std:chunked` without `std:col` gets `E0529: type ... does not implement trait Iterable`.
3. **Missing container impls:** `std/ringbuf.tin` (`RingBuf[T, const CAP: usize]`) and `std/dir.tin` (`DirEntries`, `PathList`) have no iteration implementations at all.
4. **Compiler bugs in `for` loop lowering (`compiler/src/check/lower.tin:7916-8110`, `compiler/src/check/indexing.tin:204-304`):**
   - **Protocol-created iterator leak (existing P0 bug):** `call_iterable_iter` (`lower.tin:7916-7929`) calls `callvalues.emit_protocol_call` (`callvalues.tin:312-345`), which allocates the returned iterator slot without registering any `Drop` cleanup. A custom `Iterable` whose `iter()` returns a linear iterator with a handwritten `Drop` never runs its destructor.
   - **Direct move-only iterator reassignment double-drop (existing P0 bug):** When a local move-only `Iter` (`it`) is consumed by `for _x in it` (or via a forwarding wrapper such as `comptime if true { it } else { it }`), `lower_expr` marks `it` moved and returns `it`'s own frame slot (`lower.tin:6148-6165`), `guard_borrowed_temporary` registers cleanup against that slot, and reassigning `it = Cursor { ... }` inside the loop overwrites the same slot and re-enables `it`'s local drop flag — leaking the original iterator and double-dropping the replacement.
   - **Shared-access weakening bypassed on projected `&!Iter` (existing P0 bug):** `for _x in h[0].it` (`h: &Slice[Holder]`, `it: &!Cursor`), `for _x in constrained_holder.it`, and conditional/binding wrappers (`if cond { h[0].it } else { h[1].it }`, `comptime if true { h[0].it } else { h[1].it }`, `r := h[0].it; for _x in r {}`) advance `&!Cursor` through shared access because `fields.field_chain` (`fields.tin:57-106`) stops at `Index` and omits `constraints.constrained`, so `lower_field_access` (`lower.tin:4652-4657`) returns an unweakened `&!Cursor`.
   - **Place-borrowing inconsistency (`lower.tin:7939-7995`):** `resolve_for_iter` only borrows without moving/copying for bare local variables (`Expr.Var`). For field/index/deref places (`for x in s.vec`, `for x in s.map`, `for x in s.big_copy`), it falls through to `indexing.lower_iterated` → `Lowering.expression`, which either moves out of `s` (causing `E0411` on later field access, or failing immediately with `DropPartialMove`/`MoveOutOfRef`), or copies a large `Copy` container (emitting `E0816`).
   - **Mutable slices fail (`&!Slice[T]`):** `for x in mut_slice` fails with `E0529` because `MutSlice` is not a `MutRef` (`properties.tin:705-707`) and fails shape equality against `SliceU8` (`lower.tin:1799-1802`, `compatibility.tin:6-12`).
5. **Non-`Copy` container iteration:** Collections holding move-only elements (`VecBuffer[VecBuffer[u8]]`, `Slice[NonCopy]`, `[NonCopy; N]`, `Map[K, NonCopyV]`, `Queue[NonCopy]`, `ChunkedBuffer[NonCopy]`, `RingBuf[NonCopy, CAP]`, `ini.Document`) reject `for x in c` with `E0529`. Today, callers must import `std:col` to use `col.refs(&c)` (or `col.refs(arr[..])` for fixed arrays), and `RingBuf` has no `RefIterable` at all.

### Explicit Non-Goals

- **`&str`, `&!str`, and `String<s>` remain non-`Iterable`:** Preserves [Strings](STRINGS.md#42-trait-implementations-and-collections), `compiler/src/check/lower.tin:7778`, `evals/mainline/strings/diag_types_str_iterate.tin`, and `evals/mainline/strings/diag_types_str_comptime_for.tin`. Callers always choose the iteration unit explicitly (`str.chars`, `str.bytes`, `str.lines`, etc.). None of `&str`, `&!str`, or `String<s>` implements `Iterable` or `RefIterable`.
- **No `for x in &c` semantics flip:** Existing code iterates borrowed values and reference parameters directly expecting by-value items (`std/col.tin:523-535`, `examples/http/file_server.tin:122`, `evals/ml/tensor/resident_compact.tin:104`, `evals/data/flow/flow_export.tin:15`), and `&vec` coerces to `&Slice[T]` (`compiler/src/check/addresses.tin:491-505`). Changing `&c` to mean `RefIterable` would break existing programs and violate referential transparency between `for x in &v` and `r := &v; for x in r`.
- **No `std:col` preload:** `std:col` uses `for x in src` (unsupported by the C11 seed) and imports every container module; preloading it would pull all containers into every program and break stage-0 bootstrap.

---

## 2. Core Preloaded Iteration Module (`std/iter.tin`)

`compiler/src/tables.tin:811` preloads `std/iter.tin` in `core_modules` (`[n.mem_module, n.iter_module, n.optional.module_path]`). `std/iter.tin` keeps **zero imports** (stays acyclic with every `std/` module).

### 2.1 Declarations Moved Into `std/iter.tin`

Move the following **unchanged** from `std/col.tin` into `std/iter.tin`:

- `pub alias std.RefIterable = RefIterable`
- `pub type RefIterable trait { type RefIter: Iter; fun refs(c: &Self) -> Self.RefIter; }`
- `pub fun refs[S: RefIterable](source: &S) -> S.RefIter { return S.refs(source); }`
- `pub type SliceRefIter[T] struct { data: &Slice[T]; idx: usize; }`
- `impl[T] Iter for SliceRefIter[T]` (`type Item = &T`)
- `impl[T] RefIterable for Slice[T]` (`type RefIter = SliceRefIter[T]`)
- `pub type VecIter[T] struct { buf: &VecBuffer[T]; idx: usize; }`
- `impl[T: Copy] Iter for VecIter[T]` (`type Item = T`)
- `impl[T: Copy] Iterable for VecBuffer[T]` (`type Iter = VecIter[T]`)
- `impl[T] RefIterable for VecBuffer[T]` (`type RefIter = SliceRefIter[T]`, `data = &c, idx = 0`)

### 2.2 Why `VecBuffer[T]` Lives in `std/iter.tin` and Keeps `VecIter[T]`

1. **Zero-import availability & clean orphan rule:** Putting `VecBuffer[T]`'s `Iterable` and `RefIterable` impls in `std/iter.tin` makes `for x in vec` and `RefIterable.refs(&vec)` work with zero extra imports, uses no `@internal` intrinsics or imports, and satisfies the strict orphan rule (`docs/LANGUAGE.md:843`, `E0310`) without relying on the `in_std_trait` carve-out (`compiler/src/check/lower.tin:2168`).
2. **Why `VecIter[T]` is kept unchanged (not replaced by `SliceIter[T]`):**
   - **Observable runtime and borrow difference:** `VecIter[T]` holds `buf: &VecBuffer[T]` and rereads `it.buf.len` on every step, whereas `SliceIter[T]` snapshots `(ptr, len)` once. Under Tinfold's single-thread inferred-invalidation model (`docs/MEMORY.md:239-245,486-490`), `vec.truncate(&!v, 0)` during iteration stops at 1 step under `VecIter` vs 2 steps under `SliceIter`, and `vec.clear` / `vec.pop` behave differently at compile time (`E0419` under `SliceIter`).
   - **Nominal coherence & field compatibility:** Aliasing `pub type VecIter = iter.SliceIter;` merges two previously distinct nominal types, breaking `.buf` access and triggering `E0309` (duplicate impl) if user code implements a local trait for both `col.VecIter[T]` and `iter.SliceIter[T]` (`compiler/src/check/impl_heads.tin:90-118`).
   - Moving `VecIter[T]` verbatim into `std/iter.tin` avoids every regression while still making `VecBuffer[T]` zero-import iterable. Any future optimization of `VecIter` vs `SliceIter` must be measured (`DECISIONS.md §13`) and evaluated separately against invalidation semantics.

---

## 3. Moving Container Implementations to Their Defining Modules

Each standard container module imports `std:iter` explicitly (`import iter "std:iter"`) and owns its own iterator structs and `Iter` / `Iterable` / `RefIterable` implementations, preserving all existing generic bounds (`Copy + Hash + Eq` on `Map`/`Set` keys, `Copy` on value-yielding iterators).

| Container | Defining Module | Types & Impls |
| --- | --- | --- |
| `Slice[T]` | `std/iter.tin` *(core)* | `SliceIter[T]`, `SliceRefIter[T]`, `impl[T: Copy] Iterable`, `impl[T] RefIterable` |
| `VecBuffer[T]` | `std/iter.tin` *(core)* | `VecIter[T]`, `impl[T: Copy] Iterable`, `impl[T] RefIterable` |
| `ChunkedBuffer[T]` | `std/chunked.tin` | `ChunkedIter[T]`, `ChunkedRefIter[T]` *(already declared here)* + move `impl[T: Copy] Iter`, `impl[T: Copy] Iterable`, `impl[T] Iter` (ref), `impl[T] RefIterable` from `std/col.tin` |
| `Map[K: Copy + Hash + Eq, V]` | `std/map.tin` | Move `MapIter[K, V]`, `MapRefIter[K, V]`, `impl[K: Copy + Hash + Eq, V: Copy] Iter/Iterable`, `impl[K: Copy + Hash + Eq, V] Iter/RefIterable` from `std/col.tin` |
| `Set[K: Copy + Hash + Eq]` | `std/set.tin` | Move `SetIter[K]`, `SetRefIter[K]`, `impl[K: Copy + Hash + Eq] Iter/Iterable/RefIterable` from `std/col.tin` |
| `Queue[T]` | `std/queue.tin` | Move `QueueIter[T]`, `QueueRefIter[T]`, `impl[T: Copy] Iter/Iterable`, `impl[T] Iter/RefIterable` from `std/col.tin` |
| `RingBuf[T, const CAP: usize]` | `std/ringbuf.tin` | New `RingBufIter[T, CAP]`, `RingBufRefIter[T, CAP]`, `impl[T: Copy, const CAP: usize] Iter/Iterable`, `impl[T, const CAP: usize] Iter/RefIterable` |
| `DirEntries<s>` | `std/dir.tin` | New `DirEntriesIter`, `impl Iter` (`Item = DirEntry`), `impl Iterable` |
| `PathList<s>` | `std/dir.tin` | New `PathListIter`, `impl Iter` (`Item = &Slice[u8]`), `impl Iterable` |

Preserve the existing working accessors (`map.next_entry_index`, `map.entry_at`, `map.entry_ref_at`, `set.next_entry_index`, `set.entry_at`, `set.entry_ref_at`, `queue.len`, `queue.get`, `queue.get_ref`) during relocation; treat any hot-loop iterator micro-optimizations as separate measured changes (`DECISIONS.md §13`).

### 3.1 `std/col.tin` Backwards Compatibility & API Compatibility Note

`std/col.tin` continues to define and export:
- Container traits: `Len`, `Push`, `Insert`, `Contains`, `Index` (plus `pub alias std.<Trait> = <Trait>`).
- Trait impls for `Len`, `Push`, `Insert`, `Contains`, `Index` on `Slice`, `VecBuffer`, `ChunkedBuffer`, `Map`, `Set`, `Queue`.
- Generic helpers/algorithms: `len`, `is_empty`, `push`, `insert`, `contains`, `at`, `count`, `extend_from`, `fold`, `each`, `refs`, `to_vec`.
- Backwards-compatible transparent type aliases for moved iterator structs (`compiler/src/check/lookup.tin:454-470`, `compiler/src/check/alias_lookup.tin:70+`, verified for both annotations and struct literals):
  ```tinfold
  pub type SliceRefIter = iter.SliceRefIter;
  pub type VecIter = iter.VecIter;
  pub type MapIter = map.MapIter;
  pub type MapRefIter = map.MapRefIter;
  pub type SetIter = set.SetIter;
  pub type SetRefIter = set.SetRefIter;
  pub type QueueIter = queue.QueueIter;
  pub type QueueRefIter = queue.QueueRefIter;
  ```

**Explicit API compatibility decision — `col.RefIterable`:**
- `RefIterable` (bare) and `std.RefIterable` now work everywhere via preloaded `std/iter.tin` (`core_modules`), matching `Iter` / `std.Iter` and `Iterable` / `std.Iterable`.
- Moving `RefIterable` out of `std/col.tin` removes the module-qualified spelling `col.RefIterable`, because `find_trait` (`compiler/src/check/lookup.tin:370-375,532-534`) does not follow `SymKind.TypeAlias` (`pub type`) and `pub alias` cannot declare a module-local re-export (`namespaces.valid_destination` restricts destinations to the parent namespace `std`, where `std.RefIterable` is already published by `std/iter.tin`).
- This is an explicit breaking change for any external code writing `col.RefIterable` in bounds or impls (0 occurrences in this repository). Extending `find_trait` to resolve general trait type aliases introduces coherence and alias-cycle subtleties and is intentionally deferred unless preserving `col.RefIterable` is explicitly requested (see §8).

### 3.2 C11 Bootstrap Seed Compatibility (`bootstrap/src/`)

The C11 seed **already** reaches `std/iter.tin` today (`compiler/src/main.tin:6` → `std/fmt.tin:9` → `std/str.tin:9` → `std/iter.tin`), and `compiler/src/` directly imports `std:chunked`, `std:dir`, `std:map`, `std:queue`, `std:set`, `std:vec`, and `std:bitset`. Moving these declarations expands what the seed parses across those modules.

**What stage-0 compilation proves (and does not prove):**
- None of the relocated or added `Iter`/`Iterable`/`RefIterable` impls use `for x in iterable` loops (which `bootstrap/src/check/loops.c` does not lower), so the seed parses them cleanly.
- However, the seed discards associated type RHS semantics (`bootstrap/src/syntax/parser.c:748-754`), registers `DECL_IMPL` methods lazily without lowering uncalled impls (`bootstrap/src/check/module.c:686-726`), uses simplified trait-name matching (`bootstrap/src/check/traits.c:85-96,190-224`), degrades unsupported patterns (`traits.c:52-54`), and skips ownership/coherence checks (`DECISIONS.md §1`).
- Therefore verification must distinguish all four stages per `scripts/selfhost.sh:475-513` and `docs/DECISIONS.md:31-33`:
  1. Seed parse & stage-0 build (`bootstrap/build.sh` → `stage0` builds `stage1`), plus seed bootstrap evals (interpreted and C-compiled per `DECISIONS.md:33`),
  2. Mainline type/coherence/ownership checking (`stage1` builds `stage2` and `release2`),
  3. LLVM IR fixed points (`stage1.ll == release2.ll` and `stage2.ll == proof2.ll` — verifying release reproduces both release and debug IR; debug and release IR need not equal each other),
  4. Mainline eval suite (compiled debug, compiled release, and `--interpret`).

---

## 4. Remaining Standard Library Collection Audit & New Impls

### 4.1 Audit Boundary & Classification

**Scope rule:** Implement `Iterable` (and `RefIterable` where elements are stored in memory and may be non-`Copy` or large) for **standard finite, materialized collections with a single conventional traversal order**. Exclude ambiguous byte/text wrappers, multi-shape DOM trees, fallible/blocking streams, and stateless helper modules.

| Module / Type | Iterable? | Rationale |
| --- | --- | --- |
| `std:ringbuf` (`RingBuf[T, const CAP: usize]`) | **Yes (`Iterable` + `RefIterable`)** | Finite FIFO ring buffer; single conventional front-to-back traversal order. |
| `std:dir` (`DirEntries<s>`, `PathList<s>`) | **Yes (`Iterable` only)** | Finite packed directory/path lists; `Iterable` yields zero-copy borrowed `DirEntry` / `&Slice[u8]`. No `RefIterable` because elements are stored in parallel SoA byte/offset buffers rather than materialized `DirEntry`/`&Slice[u8]` slots. |
| `std:ini` (`Section`, `Document`) | **Automatic** | Transparent aliases (`Section = Map[&str, Value]` with copyable `Value`; `Document = Map[&str, Section]` with move-only `Section`). Automatically gain `Iterable` (`Section`) and `RefIterable` (`Section`, `Document`) from `std/map.tin`. |
| `std:crypto/roots` (`Roots`) | **No (deferred)** | Packed CA bundle (`count`, `certificate`, `subject`, `key` at `std/crypto/roots.tin:34-41,169-189`) with no single item record type (callers query DER cert, subject, or prepared key separately). Revisit only if a `RootAuthority` view struct is introduced. |
| `std:http/pattern` (`ParsedPattern`) | **No** | Exposes `.segments` directly as a slice/buffer (`std/http/pattern.tin:174-180`); callers iterate `pattern.segments`. |
| `std:json` (`JsonDoc`, `JsonVal`) | **No** | Pool-backed DOM tree whose root can be scalar, array, or object; not a single flat collection. Explicit array/object view iterators (`json.array_elems` / `json.object_entries`) are a separate future API. |
| `std:http/multipart` (`Parser`), `std:http` / `std:net/loop` / `std:http/client` event pumps | **No** | Fallible (`! MultipartErr`) or stateful I/O event consumption streams (`std/http.tin:365`, `std/net/loop.tin:179`, `std/http/client.tin:162`), not finite materialized collections. |
| `std:bitset` | **N/A** | Stateless helper functions over `&Slice[usize]` / `&!Slice[usize]` (no `BitSet` type). |
| `std:str` (`&str`, `&!str`, `String<s>`) | **No (non-goal)** | Ambiguous unit (`chars` vs `bytes` vs `lines`); `docs/STRINGS.md:157`. |
| `std:path` (`PathBuf`) | **No** | Ambiguous unit (raw bytes vs path components); use `path.as_bytes(&p)`. |
| `std:url` (`Url`), `std:stack` (`Frame`), `std:ring` (`RingSender`/`RingReceiver`) | **No** | Parsed record, single stack frame, and blocking/fallible SPSC channels. |
| Built-in `&!Slice[T]` (mutable slice) | **Yes (via §5.1 Fix 3)** | Normalized to read-only slice view in `for` loops (excluding `&!str`). |
| `libs/data` (`data:flow`) | **Already done** | Implements `Iterable` directly in `libs/data/flow.tin`; unchanged. |

*(Optional `Len` impls for `RingBuf`, `DirEntries`, and `PathList` in `std/col.tin` are deferred out of scope to keep this change focused.)*

### 4.2 `std/ringbuf.tin` (`RingBuf[T, const CAP: usize]`)

`RingBuf[T, const CAP: usize]` stores `priv data: [?T; CAP]`, `priv head: usize`, `priv tail: usize`, `priv len: usize` (with `CAP > 0` enforced at compile time in `new`). Note that `RingBuf` has an unconditional handwritten `Drop` (`std/ringbuf.tin:107-124`), so `RingBuf[T, CAP]` is always **linear / move-only** (`compiler/src/check/struct_layout.tin:249-258`, `docs/MEMORY.md:76`), even when `T: Copy`.

**Cursor design & mutation contract:**
- Keep all iterator fields **`priv`** so callers cannot forge out-of-bounds `pos`/`rem` values.
- Share cursor advancement via a single private helper `step_cursor[const CAP: usize](pos: &!usize, rem: &!usize) -> ?usize` (eliminates duplicated wraparound logic, avoids `% CAP` division and `head + idx` overflow).
- **Required `@internal` helper for `@opt_borrow`:** `@opt_borrow` is rejected outside `@internal` functions (`E0442`), even with `enable @internals`. Delegate to a private `@inline @internal fun slot_ref[T]<owner>(slot: &<owner>?T) -> ?&<owner>T { return @opt_borrow(slot); }` (matching `std/map.tin:74-79` `entry_ref` and `std/ringbuf.tin:72-75` `expect_none_slot`), keeping `@internal` off the `Iter.next` trait method.
- **Explicit mutation policy under Tinfold's single-thread aliasing rules (`docs/MEMORY.md:243,488`):** `RingBuf.push` and `RingBuf.pop` mutate the fixed inline `[?T; CAP]` array in place via `mem.replace` without reallocating backing storage, so a shared `&RingBuf` borrow does not forbid `push`/`pop` during by-value iteration (though `pop` invalidates any live `&T` yielded by `RingBufRefIter` if used after `pop`). Therefore, `RingBufIter` and `RingBufRefIter` perform a **bounded traversal of physical slots** (NOT a snapshot of original elements): they capture `(pos = c.head, rem = c.len)` at construction and walk at most `rem` slots starting at `pos`. If in-thread mutation empties an unvisited slot (`rb.data[idx]` is `none`), `next` sets `it.rem = 0` and returns `none` (fused termination). If in-thread mutation pops an unvisited slot and pushes a replacement into that same physical slot before the cursor reaches it, the iterator observes the replacement. For optional elements (`RingBuf[?U, CAP]`), the outer slot is `? (?U)`, so an occupied slot containing `none` yields `Some(none)` cleanly without terminating iteration.

```tinfold
// Yields copies of a `RingBuf`'s elements in FIFO order.
pub type RingBufIter[T, const CAP: usize] struct {
    priv rb: &RingBuf[T, CAP];
    priv pos: usize;
    priv rem: usize;
}

// Yields references to a `RingBuf`'s elements in FIFO order.
pub type RingBufRefIter[T, const CAP: usize] struct {
    priv rb: &RingBuf[T, CAP];
    priv pos: usize;
    priv rem: usize;
}

@inline
fun step_cursor[const CAP: usize](pos: &!usize, rem: &!usize) -> ?usize {
    if *rem == 0 {
        return none;
    }
    idx := *pos;
    next_pos := idx + 1;
    if next_pos == CAP {
        next_pos = 0;
    }
    *pos = next_pos;
    *rem = *rem - 1;
    return idx;
}

@internal
@inline
fun slot_ref[T]<owner>(slot: &<owner>?T) -> ?&<owner>T {
    return @opt_borrow(slot);
}

impl[T: Copy, const CAP: usize] iter.Iter for RingBufIter[T, CAP] {
    type Item = T;
    fun next(it: &!Self) -> ?T {
        idx := step_cursor[CAP](&!it.pos, &!it.rem)?;
        rb := it.rb;
        val := rb.data[idx] or {
            it.rem = 0;
            return none;
        };
        return val;
    }
}

impl[T: Copy, const CAP: usize] iter.Iterable for RingBuf[T, CAP] {
    type Item = T;
    type Iter = RingBufIter[T, CAP];
    fun iter(c: &Self) -> RingBufIter[T, CAP] {
        return RingBufIter[T, CAP] {
            rb = c,
            pos = c.head,
            rem = c.len,
        };
    }
}

impl[T, const CAP: usize] iter.Iter for RingBufRefIter[T, CAP] {
    type Item = &T;
    fun next(it: &!Self) -> ?&T {
        idx := step_cursor[CAP](&!it.pos, &!it.rem)?;
        rb := it.rb;
        r := slot_ref[T](&rb.data[idx]) or {
            it.rem = 0;
            return none;
        };
        return r;
    }
}

impl[T, const CAP: usize] iter.RefIterable for RingBuf[T, CAP] {
    type RefIter = RingBufRefIter[T, CAP];
    fun refs(c: &Self) -> RingBufRefIter[T, CAP] {
        return RingBufRefIter[T, CAP] {
            rb = c,
            pos = c.head,
            rem = c.len,
        };
    }
}
```

*(Note: auditing `RingBuf`'s existing `Drop` impl at `std/ringbuf.tin:107-124` for unwind-during-drop safety and manual-drop elements is tracked as a separate existing-container issue, outside this spec.)*

### 4.3 `std/dir.tin` (`DirEntries`, `PathList`)

Reuse the existing O(1) zero-copy accessors (`len`, `get`, `path_len`, `path_get` at `std/dir.tin:130-180`) with private cursor fields — no duplicated offset decoding and no cross-field cursor invariant:

```tinfold
// Yields borrowed `DirEntry` views over a `DirEntries` listing, in order.
pub type DirEntriesIter struct {
    priv entries: &DirEntries;
    priv idx: usize;
}

impl iter.Iter for DirEntriesIter {
    type Item = DirEntry;
    fun next(it: &!Self) -> ?DirEntry {
        entries := it.entries;
        i := it.idx;
        if i >= len(entries) {
            return none;
        }
        it.idx = i + 1;
        return get(entries, i);
    }
}

impl iter.Iterable for DirEntries {
    type Item = DirEntry;
    type Iter = DirEntriesIter;
    fun iter(c: &Self) -> DirEntriesIter {
        return DirEntriesIter {
            entries = c,
            idx = 0,
        };
    }
}

// Yields borrowed `&Slice[u8]` relative paths over a `PathList`, in order.
pub type PathListIter struct {
    priv list: &PathList;
    priv idx: usize;
}

impl iter.Iter for PathListIter {
    type Item = &Slice[u8];
    fun next(it: &!Self) -> ?&Slice[u8] {
        list := it.list;
        i := it.idx;
        if i >= path_len(list) {
            return none;
        }
        it.idx = i + 1;
        return path_get(list, i);
    }
}

impl iter.Iterable for PathList {
    type Item = &Slice[u8];
    type Iter = PathListIter;
    fun iter(c: &Self) -> PathListIter {
        return PathListIter {
            list = c,
            idx = 0,
        };
    }
}
```

- **Borrow lifetime propagation:** `get` and `path_get` return views tied to `it.entries` / `it.list`, so a yielded `DirEntry.name` or path `&Slice[u8]` can outlive the iterator while the `DirEntries`/`PathList` remains live, and triggers `E0419` if used after a temporary or explicitly dropped listing ends.
- **No `RefIterable`:** Both types store packed SoA buffers and already yield zero-copy borrowed views via `Iterable`.

---

## 5. Compiler `for` Loop Lowering, Ownership Fixes, and Non-`Copy` Policy

### 5.1 Four Independent Compiler Correctness Fixes

These four fixes apply independently of §5.2 and resolve every P0/P1/P2 bug identified in `for` loop lowering. (Extending temporary owning array lifetime in `indexing.lower_iterated` is intentionally **deferred under Option B**, because a linear array's elements are move-only and cannot satisfy `Iterable for Slice[T]`'s `T: Copy` bound anyway, while `RefIterable.refs(make_array()[..])` is a general slice expression outside `lower_iterated`; callers bind `items := make_array(); for x in RefIterable.refs(items[..])`.)

#### Fix 1 — Destroy owned protocol-created iterators at creation time (P0 leak fix)
Inside `call_iterable_iter` (`compiler/src/check/lower.tin:7916-7929`), immediately after `it := callvalues.emit_protocol_call(c, sig_idx, ref_place, span)?` succeeds, call:

```tinfold
guard_borrowed_temporary(c, it, span)?;
```

- **Single registration, zero flags:** Registering cleanup right inside `call_iterable_iter` (and inside `call_ref_iterable_refs` if Option A were ever enabled) eliminates any `IterState` cleanup flag and makes double-registration impossible: direct iterators never enter `call_iterable_iter`, and `&!Iter` never registers cleanup.
- **Linearity vs move-only:** `guard_borrowed_temporary` checks `ctype.is_linear` (not `is_move_only`), so move-only arena-backed iterators without a destructor do not fail seeking a destructor.
- **Guaranteed LIFO cleanup order:** Because any temporary source container was already guarded before `call_iterable_iter` ran, and each yielded item lives inside the loop-body scope, `lower_for_iter_stmt`'s `run_defers(c, base)` destroys resources in strict reverse order across exhaustion, empty iteration, `break`, `continue`, `return`, `?`, labeled exits, and unwinding:
  1. Current yielded item (if owned),
  2. Owned iterator,
  3. Temporary source container (if any).

#### Fix 2 — Dedicated storage invariant for consumed move-only values (P0 double-drop fix)
When `for x in expr` consumes an owned **move-only** value by value — whether via a direct place (`for _x in it`, `for _x in h.it`) or via a non-place expression that forwards an existing local's slot (`for _x in (comptime if true { it } else { it })`) — `lower_expr` can return the original local's frame slot while marking it moved (`lower.tin:6148-6165,7533-7542`). Reassigning that local (or reinitializing a moved holder `h = Holder { ... }`) inside the loop then overwrites the active slot and causes double-drop / leak.

- **Invariant (independent of outer AST shape):** Every owned move-only direct `Iter` (`!is_ptr && ctype.is_move_only(c, ty)`) — and any owned move-only temporary container/root lowered through Branch B before protocol dispatch — MUST reside in **dedicated unaliased frame storage** before `guard_borrowed_temporary` is registered on it:
  1. On Branch A (direct move-only `Iter` from a place): validate and record the move on the source place using the existing move rules (`Var` → `ownership.mark_moved`; `Field` → extract and reuse the `lower_field_expr` move-validation helper at `lower.tin:4392-4449`, rejecting `MoveOutOfSharedRef`, `MoveOutOfRef`, `DropPartialMove`, and recording `mark_field_moved` / `mark_moved`; `Index` → reject `ElemMove`; `Deref` → reject `MoveOutOfSharedRef` / `MoveOutOfRef`). Do **not** alter existing ownership rules on moved holders (`h.it = ...` after moving `h`'s only linear field remains `E0411` per `ownership.tin:115-139` and `lower.tin:6696-6702,6894-6907`; whole-holder reinitialization `h = Holder { ... }` stays valid).
  2. Transfer/copy the moved value into a **fresh dedicated frame slot** (`iter_slot := checkslots.alloc_slot(c, ty)`) — in **both** Branch A and Branch B — before calling `guard_borrowed_temporary`! (Elide the transfer only when the compiler knows the lowered value already occupies an unaliased fresh temporary slot; never register cleanup directly on an expression result that may forward a local's slot, such as `comptime if`.)
  3. Call `guard_borrowed_temporary` once on the dedicated slot (registers cleanup iff `ctype.is_linear`).
- **Copyable direct iterators (`!ctype.is_move_only`):** Preserve existing compiler behavior unchanged (`for _x in it` and local `for _x in h.it` advance the local slot in place; indirect `for _x in r.it` where `r: &Holder` loads and advances a copy). Changing copyable iterators to always copy is a separate compatibility decision, out of scope here.

#### Fix 3 — Normalize mutable slices (`&!Slice[T]`) with explicit element weakening (P2)
Currently `for x in mut_slice` fails `E0529` because `MutSlice` fails shape equality against `SliceU8` (`compatibility.tin:6-12`).
- Define one helper `normalize_slice_for_iter(c: &!Checker, orig_ty: TypeId, via_shared: bool) -> ?TypeId`:
  1. Check `ctype.is_any_text(c, orig_ty)` **first** — if true (`&str` or `&!str`), return `none` so text is never normalized into a byte slice!
  2. If `orig_ty.kind is SliceU8 | MutSlice`, compute `elem := c.slices[orig_ty.id]`, then if `via_shared` weaken the element explicitly: `elem = typeintern.weaken_type(c, elem)` *(required because `typeintern.weaken_type` at `intern.tin:199-215` converts `MutSlice[E]` → `Slice[E]` without recursively weakening `E`!)*, and return `typeintern.intern_slice(c, elem)`.
- **Important address-helper detail:** When passing a normalized `&!Slice[E]` to `addresses.place_protocol_arg`, construct the `PlaceAddr` with the normalized `TypeKind.SliceU8` type (not the original `TypeKind.MutSlice`), because `addresses.place_ptr` (`addresses.tin:234-242`) emits `mir.addr_of_slice()` specifically when `pa.ty.kind == TypeKind.SliceU8`.
- This handles `&!Slice[T]`, `&!Slice[T]` fields, `&!Slice[&!T]` through `&Holder` / `&Slice[Holder]` (weakening both outer slice and inner `&!T` element), and rejects `&!str` through any access path.

#### Fix 4 — Expression-level shared weakening + authoritative single-pass place/non-place lowering (P0 + P1)
Two core invariants govern projection weakening and `resolve_for_iter` dispatch:

1. **Invariant — Weaken mutable references/slices (including nested slice elements) where projected values are read (P0 + P1):**
   > A mutable reference or mutable slice (and any mutable element type inside a slice, e.g. `&!Slice[&!u8]`) obtained through a shared or constrained projection must be weakened **before it becomes an independently usable expression value**.
   - Fix `fields.field_chain` / `lower_field_access` (`fields.tin:57-106`, `lower.tin:4652-4657`) so shared provenance is tracked through `Index` (`&Slice[Holder]`, `&VecBuffer[Holder]`, `&[Holder; N]`), `Deref`, and `constraints.constrained` structs — matching `field_place.tin:32,40,64` and `addresses.tin:360-425`.
   - Extend weakening for `Slice[E]` / `MutSlice[E]` (`compiler/src/check/intern.tin:199-215`, excluding text slices) to recursively weaken `E` as well (`&!Slice[&!u8]` → `&Slice[&u8]`), so `s := h.sl; for r in s {}` and `for r in (if true { h.sl } else { h.sl }) {}` work read-only without `E0501` and reject writes through `r`!
   - Because weakening happens when the field/index expression is read (not only inside `resolve_for_iter`), it automatically holds across `if cond { h[0].it } else { h[1].it }`, `comptime if true { h[0].it } else { h[1].it }`, `r := h[0].it; for _x in r {}`, `(*p).it` (dereference operands lowered via `lower_expr` at `lower.tin:5205-5216`), and direct `for _x in h[0].it`!
2. **Expose provenance-preserving pointer helpers in `compiler/src/check/addresses.tin`:**
   - Expose `addresses.place_protocol_arg(c: &!Checker, pa: PlaceAddr) -> MirPlace` built on `place_ptr` (`addresses.tin:225-245`, preserving flow-relation flags, storage provenance, `addr_of_buffer`, `addr_of_slice`, `addr_reads_value`, and actual place width) and reuse `addresses.place_load_ptr` (`addresses.tin:247-258`, preserving `mir.load_borrowed_field()` for indirect reference fields).
3. **Guard linear temporary roots in place chains (`lower_for_place_addr`):**
   - Add a `for`-scoped variant of `lower_place_addr` (or `guard_linear_temps: bool`) covering both `Call | QualCall | IndexCall | Must | Try | Slice` (`lower.tin:5202-5204`) **and** the `_ ->` fallback branch (`lower.tin:5221-5230`, which can receive `ComptimeIf` expressions forwarding an existing local's slot): transfer any potentially aliased move-only value into a dedicated slot (Fix 2) before calling `guard_borrowed_temporary` + `sharedvalues.in_frame` (scoped to `lower_for_iter_stmt`'s `base := c.defer_count`) instead of failing `DroppedResult` inside `sharedvalues.hold`. This evaluates `make_holder().vec` and `make_containers()[next_index()].vec` once and drops the temporary root at loop exit.
4. **Authoritative two-branch `resolve_for_iter` (do NOT use `probe_expr_type` as dispatch/rejection authority):**
   - **Branch A — Place expressions (`Var`, `Field`, `Index`, `Deref`):**
     - Lower the address **once** via `pa := lower_for_place_addr(c, stmt.expr)?`:
       - Local `Var`: checks `avail.check_whole_value` (preserving uninitialized/moved local diagnostics).
       - Constant `Var` / `Field`: resolved via `sharedvalues.constant`.
       - Propagates exact `pa.via_shared` across `Index`, `Field` (including `constraints.constrained`), and `Deref` (whose operand is already weakened by Invariant 1!).
     - Derive the authoritative effective type from `(pa.ty, pa.via_shared)`:
       - `eff_ty := if pa.via_shared { typeintern.weaken_type(c, pa.ty) } else { pa.ty }` (defense-in-depth on top of Invariant 1).
     - **Step 1 — Try `Iterable`:**
       - **Array or ref-to-array (`[T; N]`, `&[T; N]`, `&![T; N]`):** build `&Slice[eff_elem]` via `emit_array_slice` / `emit_array_ptr_slice` (weakening `eff_elem` if `pa.via_shared || eff_ty.kind == TypeKind.Ref`), pass via `place_protocol_arg` (with `SliceU8` type), call `call_iterable_iter`.
       - **Slice or mutable slice (`&Slice[E]`, `&!Slice[E]`):** normalize via Fix 3 (`normalize_slice_for_iter(c, pa.ty, pa.via_shared)` — returns `none` for `&str`/`&!str`), build protocol arg via `place_protocol_arg` using the **normalized `SliceU8` type**, call `call_iterable_iter`.
       - **Reference to value (`&T`, `&!T`, non-array, non-text):** load pointer via `addresses.place_load_ptr(c, pa)`, try `call_iterable_iter` on `T`.
       - **Value `T`:** pass `addresses.place_protocol_arg(c, pa)` (zero move, zero copy, zero `E0816`), try `call_iterable_iter` on `T`.
     - **Step 2 — Try legal direct `Iter` (using `eff_ty`, NEVER unweakened `pa.ty`!):**
       - If `eff_ty.kind == TypeKind.Ref`: **reject (`E0529`)** — blocks `&it`, `s.mut_it` (`s: &Holder`), `h[0].mut_it` (`h: &Slice[Holder]`), `(*p).mut_it`, and `constrained_holder.mut_it`.
       - If `eff_ty.kind == TypeKind.MutRef`: (`pa.via_shared` is guaranteed `false`) if `ref_inner(eff_ty)` implements `Iter`, load pointer via `addresses.place_load_ptr(c, pa)` and return `IterState { place = ptr, ty = inner, is_ptr = true }` (advances caller's iterator in place, no cleanup).
       - If `pa.ty` (a non-ref value) implements `Iter`:
         - If `ctype.is_move_only(c, pa.ty)`: apply **Fix 2** (validate/record move on `stmt.expr`, transfer into dedicated `iter_slot`, guard `iter_slot` iff `is_linear`, return `iter_slot`).
         - Else (`Copy` `Iter`): if `pa.in_frame`, return `pa`'s frame slot (preserving existing in-place advancement of local `it` and local `h.it`); if `!pa.in_frame`, load a copy via `slicing.value_at(c, pa)` (preserving existing copy-advancement of `r.it` through `&Holder`).
     - **Step 3 — Otherwise:** report `not_iterable(c, iterable_id, stmt.span, target)` (`E0529`) — zero bogus move errors and zero `E0816` warnings!
   - **Branch B — Non-place expressions (`Call`, `PlaceBorrow`, `Borrow`, `BorrowMut`, `ElemBorrow`, `ArrayLit`, `SliceExpr`, `If`, `ComptimeIf`, `Match`, etc.):**
     - Lower **once** via `val := indexing.lower_iterated[Lowerer](c, stmt.expr)?` (do **not** register `guard_borrowed_temporary` yet!).
     - Because Invariant 1 already weakened projected fields/indices during expression lowering, `val.ty` already reflects shared access (e.g. `if cond { h[0].it } else { h[1].it }` and `comptime if true { h[0].it } else { h[1].it }` have type `&Cursor`, NOT `&!Cursor`).
     - **If `val` is an owned move-only value (`!typeintern.is_ref(val.ty) && ctype.is_move_only(c, val.ty)`):** transfer `val` into a **fresh dedicated frame slot** per Fix 2 (unless already proven to be a fresh unaliased temporary slot) BEFORE calling `guard_borrowed_temporary` on that dedicated slot! (Prevents `comptime if true { it } else { it }` from aliasing `it`'s slot on reassignment.)
     - Otherwise, if `!typeintern.is_ref(val.ty)`, call `guard_borrowed_temporary(c, val, span)?`.
     - Normalize `MutSlice` via Fix 3 (`normalize_slice_for_iter(c, val.ty, false)` — excluding `&!str`, passing normalized `SliceU8` type to the address helper).
     - Unwrap `&`/`&!` for `Iterable` (note `&r` has already been lowered to `&RingBuf` via reborrow, never double-ref!), try `call_iterable_iter` (which guards the returned iterator per Fix 1).
     - Otherwise, if `val.ty.kind != TypeKind.Ref` and target implements `Iter`, return `IterState { place = slot, ty = target, is_ptr = val.ty.kind == TypeKind.MutRef }` (cleanup already registered on the dedicated slot above when `!is_ptr` and linear!).
     - Otherwise report `not_iterable` (`E0529`).

**Required behavior matrix — direct `Iter` sources:**

| Source | Required behavior |
| --- | --- |
| `it` (local `Copy` `Iter`) | Advances local `it` in place (existing behavior preserved) |
| `h.it` (local `Holder`, `Copy` `Iter`) | Advances `h.it` in place (existing behavior preserved) |
| `r.it` (`r: &Holder`, `Copy` `Iter`) | Loads a copy and advances copy (existing behavior preserved) |
| `it` (local move-only `Iter`, linear or arena-backed) | Moves into dedicated `iter_slot`, marks `it` moved (`is_move_only`), guards `iter_slot` iff `is_linear`; reassigning `it` inside loop is safe |
| `&!it` (`&!Iter`) | Advances caller's `it` in place (`is_ptr = true`, no drop) |
| `&it` (`&Iter`) | Rejected (`E0529`, `diag_types_for_shared_iter.tin`) |
| `s.it` (`s: &Holder`, move-only `Iter`) | Rejected (`MoveOutOfSharedRef`) |
| `s.mut_it` (`s: &Holder`, `&!Iter`) | Weakened to `&Iter`, rejected (`E0529`) |
| `h[0].mut_it` (`h: &Slice[Holder]`, `&!Iter`) | Weakened via `pa.via_shared` to `&Iter`, rejected (`E0529`) |
| `constrained.mut_it` (constrained `Holder`, `&!Iter`) | Weakened via `pa.via_shared` to `&Iter`, rejected (`E0529`) |

**Required behavior matrix — container place & reference forms (`Copy` element `T`):**

| Form | Container copied? | `E0816` on container? | Resulting iterator |
| --- | :---: | :---: | --- |
| `for x in vec` / `for x in s.vec` | No | No | `VecIter[T]` |
| `for x in &vec` / `for x in &s.vec` | No | No | `SliceIter[T]` (via `&Vec` → `&Slice`) |
| `for x in &!vec` / `for x in &r` (`r: &VecBuffer[T]`) | No | No | `VecIter[T]` |
| `for x in arr` / `for x in s.arr` / `for x in &arr` | No | No | `SliceIter[T]` |
| `for x in slice` / `for x in &slice` / `for x in mut_slice` | No | No | `SliceIter[T]` |
| `for x in rb` / `for x in s.rb` / `for x in &rb` / `for x in &r` | No | N/A (`RingBuf` is linear) | `RingBufIter[T, CAP]` |
| `for x in s.big_copy` (custom `Copy` `[u64; 32]` `Iterable`) | No | No (tested with `--warn-copy`) | Custom `Iter` |
| `for x in make_holder().vec` / `holders[next_index()].vec` | No (single eval; temp dropped at exit) | No | `VecIter[T]` |
| `for x in dir.read_dir(p)!` | Temporary dropped at exit | No | `DirEntriesIter` |

---

### 5.2 Non-`Copy` Containers in `for x in expr` — Policy Decision

How should `for item in c` behave when `c` holds non-`Copy` elements (e.g. `VecBuffer[VecBuffer[u8]]`, `Map[&str, VecBuffer[u8]]`, `Slice[NonCopy]`, `[NonCopy; N]`, `RingBuf[NonCopy, 8]`, `ini.Document`)?

#### Option B: Keep `for x in expr` Strictly `Iterable → Iter` + Zero-Import `RefIterable.refs` *(Recommended)*

`resolve_for_iter` keeps existing `Iterable → Iter` dispatch and does **not** silently fall back to `RefIterable`. Instead:
- Because `RefIterable` is preloaded in `std/iter.tin`, callers borrow elements with **zero extra imports**:
  - Containers & slices: `for item in RefIterable.refs(&vec) { ... }`, `for e in RefIterable.refs(&map) { ... }`, `for x in RefIterable.refs(slice) { ... }` (and `std.RefIterable.refs(...)`, or `iter.refs(...)` with `import iter "std:iter"`, or `col.refs(...)` with `import col "std:col"`).
  - Fixed arrays: `for item in RefIterable.refs(arr[..]) { ... }` *(note: `RefIterable.refs(&arr)` does not work because array-to-slice coercion is loop-specific at `compiler/src/check/indexing.tin:203-230`, so slicing `arr[..]` is required)*.
- **Why Option B is recommended:**
  1. **Zero semantic regressions:** Preserves `evals/mainline/collections/diag_types_for_move_only_elements.tin` and `docs/LANGUAGE.md:863,870`.
  2. **Predictable element types:** Never silently flips `x` from `T` to `&T` when a struct gains a move-only field or across monomorphizations of `fun f[T](v: &VecBuffer[T])`.
  3. **Honest about `RefIterable`'s actual type-system contract:** `RefIterable` only requires `type RefIter: Iter` — it does not enforce that `RefIter.Item` is `&T` or borrows from `Self` (and even `Iterable.Item` is not currently checked against `Iter.Item` at `lower.tin:8020-8024`).
  4. **Avoids adding new `for` vs `std:col` divergence:** While `for` already accepts direct `Iter` values and loop-specific array slicing beyond `C: Iterable`, Option B avoids adding a new divergence where a non-`Copy` container works in `for x in c` while failing `col.count(&c)`, `col.fold(&c, ...)`, `col.each(&c, ...)`, and `col.to_vec(&c)`.
  5. **Handles large `Copy` structs with the exact same idiom:** `RefIterable.refs(&big_vec)` works identically for both move-only `T` and large `Copy` `T`.
  6. **Minimal compiler surface:** Needs no new standard-trait cache entry (`wellknown.tin`, `cache.tin`, `registration.tin`, `ownership.tin`) unless an optional `E0529` hint pointing to `RefIterable.refs` is added later.

#### Option A: Automatic `RefIterable` Fallback *(Alternative for human product decision — §8)*

If ergonomics for `for x in vec_of_vecs` / `for sec in ini_doc` outweigh the predictability concerns above, automatic fallback **must** obey these stricter rules:
1. **Precedence MUST preserve all valid existing programs:** `Iterable → legal direct Iter → RefIterable → E0529` (NEVER `Iterable → RefIterable → Iter`, which would hijack existing types implementing both `Iter` and `RefIterable`).
2. **Cache population:** Add `ref_iterable_trait` / `refs_fn` to `compiler/src/tables/wellknown.tin`, `ref_iterable_trait` to `compiler/src/check/cache.tin`, **populate it in `cache_standard_traits` (`compiler/src/check/registration.tin:89-108`)**, and expose `ownership.standard_ref_iterable_trait`.
3. **Cleanup registration:** Register `guard_borrowed_temporary` inside `call_ref_iterable_refs` identically to Fix 1.
4. **Text exclusion:** Guard `RefIterable` fallback against `ctype.is_any_text(c, target)` (`&str` and `&!str`; `String<s>` has no impl anyway).
5. **Honest documentation:** Document that fallback is general `RefIterable` dispatch (yielding whatever `RefIter.next` produces), that `x`'s type changes from `T` to `&T` depending on `T: Copy`, that generic code should still use `RefIterable.refs(&c)`, that `std:col` algorithms still require `Iterable`, and update `evals/mainline/collections/diag_types_for_move_only_elements.tin`.

#### Option C: Explicit Borrow-Binding Syntax (`for &x in expr` / `for ref x in expr`) *(Rejected)*

Adds parser, AST, formatter, linter, IDE, tree-sitter, Zed, and seed scope (`DECISIONS.md §11`), and `for &x in c` directly inverts Rust's pattern-destructuring meaning of `&x`. Not adopted.

---

## 6. Phased Implementation Plan

1. **Phase 1 — Relocate iteration traits and existing container impls:**
   - Move `RefIterable`, `refs`, `SliceRefIter[T]`, `VecIter[T]`, and `Slice`/`VecBuffer` impls unchanged into `std/iter.tin`.
   - Move `ChunkedBuffer`, `Map`, `Set`, and `Queue` iterator structs and `Iter`/`Iterable`/`RefIterable` impls into their defining modules.
   - Keep `std/col.tin` algorithms and add transparent generic aliases (`SliceRefIter`, `VecIter`, `MapIter`, `MapRefIter`, `SetIter`, `SetRefIter`, `QueueIter`, `QueueRefIter`).
2. **Phase 2 — Compiler `for`-loop correctness fixes (§5.1):**
   - Fix 1: register `guard_borrowed_temporary` directly inside `call_iterable_iter` (strict LIFO: item → iterator → temp source).
   - Fix 2: allocate a dedicated unaliased `iter_slot` for owned move-only values (direct iterators, forwarded expression results such as `comptime if`, and temporary owners/roots) before registering cleanup (fixing reassignment double-drop).
   - Fix 3: normalize `&!Slice[T]` (excluding `&!str`) with explicit element weakening when `via_shared`.
   - Fix 4: authoritative single-pass place/non-place lowering in `resolve_for_iter` with `lower_for_place_addr`, `via_shared` weakening (covering `Index` and `constraints.constrained`), and provenance-preserving `addresses.place_protocol_arg` / `place_load_ptr`.
   - *(Only if Option A is chosen in §8)*: add `RefIterable` fallback with `Iterable → legal direct Iter → RefIterable` precedence and `registration.tin` cache population.
3. **Phase 3 — Add missing stdlib container impls (§4):**
   - `std/ringbuf.tin`: `RingBufIter`, `RingBufRefIter`, `step_cursor`, private `@internal` `slot_ref`, `Iterable` + `RefIterable`.
   - `std/dir.tin`: `DirEntriesIter`, `PathListIter` reusing `len`/`get`/`path_len`/`path_get`, `Iterable` only.
4. **Phase 4 — Documentation updates:**
   - `docs/LANGUAGE.md`: add `std.RefIterable` to preloaded core aliases (~line 386); update `Container iteration` (~lines 855-875) to reflect direct impls on `Slice`, `VecBuffer`, `ChunkedBuffer`, `Map`, `Set`, `Queue`, `RingBuf`, and `Iterable`-only on `DirEntries`/`PathList`, zero-import `RefIterable.refs` (or Option A if chosen), and explicitly state why `&str`, `&!str`, and `String<s>` are intentionally non-`Iterable` (UTF-8 has no single unambiguous element unit — choose `str.chars`, `str.bytes`, `str.char_indices`, or `str.lines`, cross-linking [Strings](STRINGS.md#42-trait-implementations-and-collections)).
   - `docs/langref/generics-and-traits.md`: update preloaded core traits to include `RefIterable`; document zero-`std:col` container iteration, `RefIterable.refs`, and why text types (`&str`, `&!str`, `String`) require explicit `str.chars`/`str.bytes`/`str.lines`.
   - `docs/langref/control-flow.md`: update loop form 4 to reflect direct container iteration without `std:col` and mutable slices.
   - `docs/langref/stdlib-overview.md`: note `std:iter` preloaded traits/impls, add `std:ringbuf`, and note `Iterable` on `DirEntries` / `PathList` in `std:dir`.

*(Phases 1 and 3 are self-contained and can land independently ahead of Phase 2 if desired.)*

---

## 7. Verification Plan

### 7.1 Build & Fixed-Point Verification
- Full bootstrap & self-host chain (`scripts/selfhost.sh`, `bootstrap/build.sh` → `stage0` → `stage1` → `stage2` / `release2`) verifying:
  - Seed bootstrap evals (interpreted and C-compiled per `docs/DECISIONS.md:33`),
  - LLVM IR fixed points (`stage1.ll == release2.ll` and `stage2.ll == proof2.ll` per `scripts/selfhost.sh:502-513`),
  - Mainline evals (compiled debug, compiled release, and `--interpret`).
- `scripts/diagnostics-coverage.sh` and `python3 scripts/lint-sources.py`.

### 7.2 Isolation Requirement for Zero-Import / Zero-`std:col` Tests
Because the eval runner groups up to 32 cases into a single program (`docs/DECISIONS.md:34`) and trait impls are registered globally (`compiler/src/check/lower.tin:1826-1859`), another case in the same group importing `std:col` would mask a missing impl. **Every zero-import and zero-`std:col` eval MUST set `isolate=true` in its `.expect` file.** Verify newly supported forms (bare `VecBuffer`, `Map`, `Set`, `Queue`, `ChunkedBuffer`, `RingBuf`, `DirEntries`, `PathList`, bare `RefIterable.refs`) fail on `main` before the change, while keeping existing valid forms (`Slice`, `[T; N]`, `&vec`) as regression controls.

### 7.3 Adversarial Test Matrix

1. **Zero-`std:col` container coverage (`isolate=true`):**
   - Zero-import `for x in vec`, `RefIterable.refs(&vec)`, `RefIterable.refs(slice)`, `RefIterable.refs(arr[..])`, and `for x in mut_slice` (`&!Slice[T]`).
   - Without `std:col`: `ChunkedBuffer[T]`, `Map[K, V]`, `Set[K]`, `Queue[T]`, `RingBuf[T, CAP]` (empty, partial, full, wrapped, and `RingBuf[?usize, 3]` containing `none` elements), `DirEntries`, `PathList`, `ini.Section`, `ini.Document` (`RefIterable.refs(&doc)`).
2. **Ownership, lifetimes, and destructor ordering:**
   - Custom `Iterable` returning a linear iterator with a handwritten `Drop` (exhaustion, empty, `break`, `continue`, `return`, `?`, labeled exit, panic in `next`, panic in body) — proves destructor runs every time.
   - Cleanup ordering trace: yielded linear item → owned iterator → temporary owning source.
   - Direct move-only iterator reassignment (`it := Cursor{...}; for _x in it { it = Cursor{...}; break; }`, `for _x in (comptime if true { it } else { it }) { it = Cursor{...}; break; }`, `return`, whole-holder reinitialization `h = Holder { ... }`, panic after reinit, heap-owning iterator under memory instrumentation) — proves original drops once, replacement drops once, zero double-free/leak; plus negative test confirming `h.it = Cursor{...}` after moving `h`'s only linear field retains `E0411`.
   - Move-only, non-linear (arena-backed) custom iterator: moves cleanly (`is_move_only`), does not fail seeking a destructor (`is_linear == false`).
   - Post-loop state checks for copyable direct iterators (`it`, local `h.it`, indirect `r.it`) confirming preserved behavior.
   - `DirEntries` / `PathList`: yielded `DirEntry.name` / path slice outlives iterator while listing is live, and fails `E0419` when outliving a temporary or dropped listing.
3. **Place lowering & weakening:**
   - `holders[next_index()].vec` — asserts `next_index()` runs **exactly once**.
   - `make_holder().vec` and `make_containers()[i].vec` — linear temporary holder dropped at loop exit.
   - Reborrowed references (`for _x in &r` for `r: &VecBuffer[u8]` and `r: &RingBuf[u8, 3]`), nested projections, reference-valued fields, `*p`, constants and qualified constant arrays, partially moved structs (moved sibling field).
   - Copyable `Iter` field through `&Holder` (preserved valid) vs move-only `Iter` field through `&Holder` (rejected) vs `&!Iter` field through `&Holder`, `&Slice[Holder]` (`h[0].it`), `(*p).it`, constrained `Holder`, `if cond { h[0].it } else { h[1].it }`, `comptime if true { h[0].it } else { h[1].it }`, and `r := h[0].it; for _x in r {}` (all weakened and rejected `E0529`).
   - `&!Slice[T]`, `&!Slice[&!T]` through `&Holder` / indexed `&Slice[Holder]` — both direct (`for r in h.sl`) and wrapped (`s := h.sl; for r in s`, `for r in (if true { h.sl } else { h.sl })`, positive read-only + negative write-through-`r`), mutable references inside optional elements, indirect reference-valued mutable-slice fields, and `&!str` through `&Holder` (rejected `E0529`).
   - Genuine large `Copy` struct (`struct Big { data: [u64; 32]; }` with custom `Iterable`) iterated via `for x in s.big` under `--warn-copy` — asserts **zero `E0816` warnings**.
4. **Mutation during iteration:**
   - `VecBuffer` `truncate`/`clear`/`pop` (preserving `VecIter` behavior) and `push` (rejected `E0419` on `RefIterable.refs`).
   - `RingBuf` `push`/`pop` during by-value iteration (terminates cleanly and stays fused on empty slot; documents slot-reuse behavior) and during `RefIterable.refs` (rejected `E0419` if yielded `&T` is used after `pop`).
   - `Map` remove/rehash, `Queue` wrap/grow, `ChunkedBuffer` chunk roll.
5. **Non-goals, protocol edge cases, and backwards compatibility:**
   - `&str`, `&!str`, and `String<s>` remain rejected with `E0529`.
   - `for _c in &it` remains rejected (`diag_types_for_shared_iter.tin`).
   - Type implementing both `Iterable` and `Iter` (and all three protocols if Option A) follows documented precedence.
   - Separate local trait implemented for both `col.VecIter[T]` and `iter.SliceIter[T]` compiles without `E0309`, and `col.VecIter.buf` field access keeps working.
   - Existing `evals/mainline/collections/*` suite passes unchanged (including `col.refs`, `col.count`, `col.fold`, `col.each`, `col.to_vec`, `col.extend_from`, and `col.MapIter` / `col.SliceRefIter` aliases).

---

## 8. Open Decisions Requiring Human Input

1. **Non-`Copy` `for x in expr` policy (§5.2 — Option B vs Option A):**
   - **Option B (Recommended):** Keep `for x in expr` strictly `Iterable → Iter` and rely on zero-import `RefIterable.refs(&c)` (and `RefIterable.refs(arr[..])` for arrays). Zero silent `T`/`&T` flips, consistent with `std:col` algorithms and large `Copy` structs, preserves `diag_types_for_move_only_elements.tin`.
   - **Option A:** Automatically fall back to `RefIterable` (`Iterable → legal direct Iter → RefIterable`) so `for x in vec_of_vecs` / `for sec in ini_doc` work without `.refs(...)`, accepting silent `T` vs `&T` shifts and updating `diag_types_for_move_only_elements.tin`.
2. **Qualified `col.RefIterable` backwards compatibility (§3.1):**
   - Accept removing the `col.RefIterable` spelling (0 repo usages; `RefIterable` and `std.RefIterable` work everywhere without imports, matching `Iter`/`Iterable`), **or** invest in extending `find_trait` to resolve trait type aliases (with full coherence and alias-cycle checks).
