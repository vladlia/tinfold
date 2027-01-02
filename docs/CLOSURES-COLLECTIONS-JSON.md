# Closures, Owned Collection Keys, and Streaming JSON Codec

**Status:** Approved specification (peer-reviewed with Codex across 3 rounds; decisions confirmed).
**Related docs:** [Language](LANGUAGE.md) · [Memory and ownership](MEMORY.md) · [Multithreading](MULTITHREADING.md) · [Strings](STRINGS.md) · [Comptime](COMPTIME.md) · [JSON](JSON.md) · [Diagnostics](DIAGNOSTICS.md) · [Decisions](DECISIONS.md)

## 1. Problem Statement and Ground-Truth Audit

This specification addresses three ergonomic and expressiveness constraints in Tinfold while staying faithful to [Decisions §13](DECISIONS.md#13-what-every-solution-optimizes-for) (speed, low memory use, compact source, Tinfold idioms, human readability) and Tinfold's explicit-ownership / zero-hidden-allocation contracts:

1. **Closures:** Narrowing remaining precision gaps in closure effect summaries, completing closure result storage tags, and confirming the idiomatic solution for move-only state (`E0473`).
   - *Codebase correction:* `docs/LANGUAGE.md` (§Closures) is stale on thread/worker closures. `std:thread.spawn_in`, `spawn_in_with_stack`, `spawn_in_pending` (`std/thread.tin:60-85`) and `std:worker.run` (`std/worker.tin:10`) **already accept `&fun(A) -> R`** (Stage B of `docs/MULTITHREADING.md` landed, and legacy `thread.spawn` was removed in Stage A). Much of capture-effect tracking (`compiler/src/borrow/capture_regions.tin`, `closure_calls.tin:94-204`, `summary/values.tin:515-553`) has also already landed.
2. **Owned keys in `Map` and `Set`:** `Map[K: Copy + Hash + Eq, V]` and `Set[K: Copy + Hash + Eq]` currently reject move-only keys such as `String<heap>` or `VecBuffer[u8]<heap>`, forcing callers into arena-backed `&str` / `&Slice[u8]` keys even for long-lived mutable maps where arenas cannot reclaim deleted keys.
3. **`std:json/codec` gaps:**
   - Decoding structs with nested `VecBuffer` (or `Map`) fields hits `E0437` (`borrow of '{a}' does not live long enough for the destination arena`), forcing workarounds like `json.Raw` in `benchmarks/langs/tinfold/json_bench.tin`.
   - Structs and enums lack declarative wire-format customization (field renaming, `rename_all`, `skip`, `default`, and internally/adjacently tagged enums), forcing either non-idiomatic camelCase field names (as in `evals/mainline/json/json_tinstudy_protocol.tin`) or handwritten `JsonEncode`/`JsonRead` impls.

---

## 2. Pillar 1: Closures — Remaining Contract Gaps & Move-Only State

### 2.1 Completing the Existing Closure Contract

The design in [Decisions §10](DECISIONS.md#10-closures) is settled. Separate the three callback categories explicitly in all analysis and tests: **synchronous callbacks** (`&fun` called during a call), **scoped asynchronous callbacks** (`&fun` lent to `thread.spawn_in` across a `with workers` lifetime), and **escaping callbacks** (`fun<heap>`).

1. **Doc sync:** Update `docs/LANGUAGE.md` (§Closures) to remove `thread.spawn`, `thread.spawn_in`, `worker.run`, `map.new_with`, and `set.new_with` from the "Planned" list (`thread.spawn_in` and `worker.run` already accept `&fun`; `map.new_with` / `set.new_with` were obsoleted by `Hash + Eq` traits).
2. **Narrow closure effect precision fixes (building on existing `capture_regions.tin` / `closure_calls.tin:94-204` / `summary/values.tin:515-553`):**
   - **Whole-receiver interprocedural field effects:** Allow safe patterns like `col.each(&c.items) |x| { visit(c, x); }` (where `c := &!cc` and `visit` neither grows, clears, replaces, moves, shrinks, nor invalidates `c.items` or its elements). Every precision improvement MUST preserve the full invalidation set (including `clear` as tested in `evals/mainline/closures/diag_closures_call_moves_captures.tin:35-43`) and ship with positive and negative twin evals.
   - **Alias-sensitive callback-field tracking:** Distinguishing sibling callback fields (`h.work(&a)` vs `h.save(&a)`) must handle shared initialization, post-branch overwrites, `&!h` passed to unknown helpers, indirectly invoked callbacks storing callbacks, recursive callback graphs, and closures borrowing other fields of the same object—falling back conservatively whenever the target or projection is unknown.
   - **Scoped-thread exclusivity & escape criterion:**
     - Distinguish `closure.heap` conversion (which may legitimately retain tracked local borrows per `std/closure.tin:3-6`) from unrestricted escape / thread sendability (`E0421`): the soundness criterion for unrestricted escape and sending is **borrow-free captures** (no non-static borrows / frame or arena references held in the capture set—every permitted capture is already `Copy`, including `&T` and `&!T`, so `Copy` is never an escape criterion).
     - For scoped threads (`thread.spawn_in`), two aliases of the same writing callable must retain exclusive access over the entire task lifetime, preserving existing regressions (`evals/mainline/closures/diag_closures_scoped_aliased_pair_bypass.tin:18`, `diag_closures_scoped_branch_join_bypass.tin:17`).
3. **Result storage tags (`|<src> ...|` and `<out>`):**
   - Parse and format parameter storage tags on closure literals: `|<src> s: &<src>Slice[u8]| -> &<src>Slice[u8] { return s[0..1]; }`.
   - Allow `<out>` results on closures and function values (`&fun(usize) -> &<out>Slice[u8] ! AllocErr`).
   - **Type identity & compatibility across all compiler paths:** Storage contracts (`&fun(&Slice[u8]) -> &<static>Slice[u8]` vs `&fun(&Slice[u8]) -> &<out>Slice[u8]`) must be preserved across:
     - `compiler/src/check/intern.tin:259-285` (both `same_fun_type` and range-based interning),
     - `compiler/src/check/callscope.tin:110-140` (indirect-callee matching),
     - `compiler/src/check/return_tags.tin:63-87` (storage and heap eligibility),
     - coercion, aggregate storage, indirect invocation, `closure.heap`, and specialization.
   - **Compatibility rule:** An indirect call may never assume stronger lifetime guarantees than every possible target provides. Only narrow `E0427` (to `proven` bodies, `where` clauses, and static-element parameters) once `E0438` (heap selection for `<out>` borrowed results, including through callees) and the compatibility rules above are enforced.
4. **Ergonomics & specialization (independent, later gates):**
   - Propagate expected closure types through postfix `!` (`c: fun<heap>() -> usize = (|| x)!;`).
   - Support `&?T` conditional binding (`if cb := &s.maybe_cb { cb(x); }`) uniformly for all optionals.
   - Specialize through closure object headers in `mir/specialize.tin` so `col.each` / `sort.sort_by` eliminate indirect calls (verified by IR/benchmark measurements with zero semantic changes).

### 2.2 Move-Only Captures (`E0473`): Keep `E0473` and Use Explicit State Structs

**Why `E0473` stays (`DECISIONS.md` §10):**
- `&fun` is `Copy` (a pointer to a frame slot), and both `closure.heap(f)` and scoped thread submission (`thread.spawn_in`) copy callable object bytes using the header size word.
- Both `&fun` and `fun<heap>` are multi-call and read-only on captures (`E0476`), avoiding Rust's 3-trait closure split (`Fn` / `FnMut` / `FnOnce`).

**Idiomatic Tinfold patterns for the three real use cases:**

| Use case | Idiomatic Tinfold pattern |
| --- | --- |
| **A. Use an owner inside a synchronous or scoped callback** (`col.each`, `sort`, `worker.run`, `thread.spawn_in`) | Capture an explicit borrow (`b := &buf;` or `b := &!buf;`). |
| **B. Transfer a move-only owner to a worker/thread** | Pass ownership via the explicit `arg: A` parameter (`thread.spawn_in(&!g, buf, \|b\| { ... })`) or `spawn_in_pending(&!g, &!pending, ...)`, preserving `DropSafe` / `&!?A` failure recovery. |
| **C. Escaping callback owning heap/linear state** (e.g., an event handler owning a `String<heap>` or `Sender[T]`) | Use an explicit owning state struct paired with a plain function pointer (or a dynamic trait object if/when `dyn Trait` lands). |

**Rejected alternative (owning `fun<heap>` closures with drop-thunks):** Allowing move-only `DropSafe` captures in direct `fun<heap>` literals would require adding drop-thunk headers, auditing both `closure.heap` and `thread.spawn_in` byte-copy paths, handling partial environment initialization and unwind on allocation failure, and either forbidding `&c` on owning `fun<heap>` or splitting `&fun` into cloneable vs. non-cloneable types—all while read-only captures (`E0476`) would still prevent mutating captured `VecBuffer`s. Explicit state structs solve Case C cleanly without any of this complexity.

---

## 3. Pillar 2: Owned Keys in `Map[K, V]` and `Set[K]`

### 3.1 When to Use Arena `&str` vs. Owned `String<heap>` Keys

Per [Decisions §13](DECISIONS.md#13-what-every-solution-optimizes-for), arena-backed borrowed keys and owned keys serve distinct lifetimes:

- **Request / phase / batch-scoped maps:** `Map[&<a>str, V]` with `str.copy(s)<a>` remains faster and uses less memory (16 B per key inline, zero per-key heap allocations, bulk O(1) reclamation on arena exit).
- **Long-lived, dynamically mutated maps (caches, registries, session tables with removals):** An arena cannot reclaim individual deleted keys. Here, `Map[String<heap>, V]` and `Set[String<heap>]` are the right Tinfold idiom.

### 3.2 Phase 2A — By-Reference `Eq` and `Hash` (Defer `Ord`)

Change `Eq` (`std/cmp.tin`) and `Hash` (`std/hash.tin`) to borrow `Self`:

```tin
// std/cmp.tin
pub type Eq trait {
    fun eq(a: &Self, b: &Self) -> bool;
}

// std/hash.tin
pub type Hash trait {
    fun hash(v: &Self) -> usize;
}
```

- **Why defer `Ord`:** `Map` and `Set` only require `Hash + Eq`. `std/sort.tin` (`sort.tin:9-40,157-206`) still requires `Copy` independently of `Ord.less`, so migrating `Ord` adds blast radius and perf risk without enabling move-only sorting.
- **Unsized view types (`str`, `Slice[u8]`):** Verified against both the self-hosted compiler (`compiler/src/check/lower.tin:1723-1732`) and the C11 seed (`bootstrap/src/check/traits.c:138-144,297-325`): `impl Eq for str` and `impl Eq for Slice[u8]` with `a: &Self, b: &Self` (where `Self` is the 16-byte view, so `&Self` is `&&str` / `&&Slice[u8]`) compile cleanly in both compilers.
- **Standard owning impls (verified spelling, respecting orphan rule `E0310`):**
  - `impl Eq for String` and `impl Hash for String` in `std/str.tin` (delegating to `str.as_str`, using the exact same `hash.bytes` as `impl Hash for str`; `String` is declared without backing parameters at `std/str.tin:776-778` and `compiler/src/check/contracts.tin:53-74` rejects `impl<s> ... for String<s>` with `E0479`).
  - `impl Eq for VecBuffer[u8]` and `impl Hash for VecBuffer[u8]` in `std/vec.tin` (built-in buffer impls omit `<s>` on the `impl` header, matching `std/json/codec.tin:191,217`; `impl<s> ... VecBuffer[u8]<s>` is `E0479`).
- **Bootstrap & performance gate:** Because `compiler/src/` uses `Map` and defines `Eq`/`Hash` for `SymKey`, `TypeKey`, `SiteKey`, and `LocKey`, this change requires a clean seed -> stage 0 -> stage 1 -> stage 2 fixed-point verification and release benchmarks across primitive keys, slice keys, struct keys, collision-heavy probes, and compiler self-builds to confirm `&Self` does not regress scalar replacement.

### 3.3 Phase 2B — Dropping `K: Copy` from `Map` and `Set`

```tin
pub type Map[K: Hash + Eq, V]<s> struct { ... }
pub type Set[K: Hash + Eq]<s> struct { ... }
```

#### Ownership Bounds Table

| Operation | Required bounds | Notes |
| --- | --- | --- |
| `new`, `with_cap`, `len`, `is_empty`, `entry_end`, `next_entry_index`, `entry_ref_at`, `entry_capacity`, `slot_count`, `drop_with` | `K: Hash + Eq` | Works for all `K` and `V`, including manual-drop linear keys/values. |
| `insert_pending`, `insert_owned_pending`, `take_by`, `take_entry_at` | `K: Hash + Eq` | Ownership-preserving on duplicate/OOM/removal; works for manual-drop `K` and `V`. |
| `insert_owned` | `K: Hash + Eq`, `V` (`@require_drop` audit) | Audit `std/map.tin:1152-1154`: remove unnecessary `@require_drop` where rejected entries are returned in `MapInsertResult`, or document the exact bound consistently. |
| `insert`, `insert_if_absent` | `K: DropSafe + Hash + Eq`, `V: DropSafe` (`@require_drop(key)` and `@require_drop(value)`) | Drops incoming duplicate key or failed-growth key/value automatically. |
| `remove` | `K: DropSafe + Hash + Eq` | Drops removed key, returns `?V` (exact-key version takes `key: &K` or `Copy` `key: K`, see §3.4). |
| `clear` | `K: DropSafe + Hash + Eq`, `V: DropSafe` | Fast O(groups) control-byte clear only when `meta.implements[K, Copy]() && meta.implements[V, Copy]()`; otherwise drains and drops initialized entries. |
| `rehash` | `K: Hash + Eq` | Uses `K.hash(&entry.key)` and `@slot_take`/`@slot_init`. `rehash_double_copy` guards with `meta.implements[K, Copy]() && meta.implements[V, Copy]()`. |
| `get`, `entry_at` | `V: Copy` (and `K: Copy` for `entry_at`) | By-value copy out of the map. |
| `from_static_entries` (comptime map literals) | `K: Copy + Hash + Eq`, `V: Copy` | Static publication rejects `Drop`/linear owners (`COMPTIME.md` §3 Stage 1B). |

#### Mandatory Destruction & Audit Checklist (Known Current Leak Sites)

Implementing owned keys MUST fix all six existing `Copy`-key assumptions in `std/map.tin` and `std/set.tin`:

1. `std/map.tin:215-223`: `Drop for Map` currently only drains entries if `V` is linear—must drain if **either `K` or `V`** needs destruction (otherwise `Map[String<heap>, usize]` leaks every key).
2. `std/set.tin:112-116`: `Drop for Set` currently frees raw backing directly—must drain and drop live entries when `K` needs destruction.
3. `std/set.tin:131-139`: `set.clear` currently clears only control bytes—must drain and drop live entries when `K` is non-`Copy`.
4. `std/set.tin:464-469`: `Set` speculative small-entry copy path must guard with `meta.implements[K, Copy]()`.
5. `std/map.tin:1048-1053` and `std/map.tin:1075-1080`: both `insert_pending` and `insert_owned_pending` currently copy `input.key` out of a borrowed pending pair—must borrow `&input.key` for probing and move `MapPair` only upon insertion.
6. `std/map.tin:1152-1154`: audit `insert_owned`'s `@require_drop` requirement so it matches its ownership-returning contract.

#### Panic-Safety Invariant for `rehash` and `clear`

`std/map.tin:622-660` and `std/set.tin:242-258` mutate control bytes and take entries while calling user-provided `K.hash(&entry.key)`. Before supporting owned keys (and to harden move-only values), `rehash` and `clear` MUST uphold this unwind invariant:

- **No-displaced-manual-drop invariant at every unwind point:** **No potentially unwinding operation (`K.hash`) may execute while a manual-drop entry is outside a recoverable initialized slot.** Every initialized entry must remain in a slot whose control byte satisfies `mapindex.is_initialized(ctrl)` (including `0xff` relocate-pending slots) across every potentially panicking call—or, for `DropSafe` entries only, held in a live stack local whose destructor runs on unwind while its vacated slot is already marked empty (`0x80`).
- Specifically, in `relocate_chain` (`map.tin:622-638`, `set.tin:242-258`): precompute hashes before destructive relocation (note that computing only a victim's hash before swapping is still insufficient if `cur` is already displaced and holds a manual-drop key or value), so a panic in `K.hash` never strands a manual-drop entry outside the table. If manual-drop relocation cannot guarantee this without overhead, initially restrict owned keys to `K: DropSafe + Hash + Eq` and resolve existing manual-drop values before relaxing the bound.
- In `clear`: mark each slot empty/deleted *before* dropping its taken entry so a panicking key/value destructor leaves the map in a clean, destructible state without revisiting the dropped slot.
- **Required acceptance tests:** Counting destructors for key-only, value-only, and both-linear combinations across replacement, rejected insertion, OOM, removal, `clear`, ordinary `Drop`, tombstone reuse, `rehash`, and panic-during-`K.hash`/destructor unwind.

### 3.4 Borrowed-Key Lookup (Zero-Allocation)

- **Initial implementation (zero compiler/seed changes):**
  - Relax `K: Copy` on the existing heterogeneous lookup primitives in `std/map.tin` (`probe_by_hit:371`, `get_ref_by:455`, `get_mut_by:481`, `take_by:1201`) and add symmetric `contains_by` / `take_by` on `std/set.tin`.
  - Keep existing `map.get(&m, key: K)`, `get_ref`, `get_mut`, `contains`, `remove` with `K: Copy + Hash + Eq` (zero breaking changes for existing `Copy`-key callers).
  - Add exact-ref lookups (`get_ref_k(&m, &key)`, `contains_k`, `remove_k`) for arbitrary owned `K`, plus ergonomic zero-allocation helpers for the dominant owned-key types (`String<s>` by `&str`, `VecBuffer[u8]<s>` by `&Slice[u8]`): e.g., `map.get_ref_str(&m, "alice")`, `map.get_mut_str(&!m, "alice")`, `map.contains_str(&m, "alice")`, `map.remove_str(&!m, "alice")` (and `*_bytes` / `set.*_str` counterparts).
- **Deferred follow-up (`KeyQuery` trait):**
  - A general associated-type trait:
    ```tin
    pub type KeyQuery trait {
        type Query: Copy;
        fun query_hash(q: Self.Query) -> usize;
        fun eq_query(key: &Self, q: Self.Query) -> bool;
    }
    ```
    (Note: Tinfold's parser currently accepts only a single bound on associated types—`type Query: Copy + Hash + Eq` is `E0201` in `compiler/src/syntax/declarations.tin:306-326`—and `K.Query` in parameter position is accepted by the self-hosted compiler but rejected by the C11 seed with `UNKNOWN_TYPE: K.Query`.)
  - Defer `KeyQuery` until real usage across multiple owned-key types justifies updating the C11 seed (or gating `KeyQuery` outside bootstrap-imported modules).

---

## 4. Pillar 3: `std:json/codec` — Nested `VecBuffer` (`E0437`) & Declarative Wire Mapping

### 4.1 Fixing `E0437` on Nested `VecBuffer` and `Map` Fields

#### Verified Failure & Compiler Behavior

Isolated probes against `HEAD` (`bbc966f`) show:

| Case | Current result |
| --- | --- |
| `codec.decode_into` into a preinitialized `Item<a> { tags: VecBuffer[&Slice[u8]]<a> }` | **Accepted** |
| `codec.decode[Item<a>](&!buf)<a>` | **E0437** (reported along `codec.tin:823 -> 810 -> 781 -> 765 -> 745 -> 732`, anchored on `decode_struct_into`) |
| `codec.decode_into` into `Doc<a> { items: VecBuffer[Item<a>]<a> }` | **E0437** |
| `codec.decode[Item<heap>](&!buf)<heap>` | **E0437** |

Every Tinfold function already receives an implicit `entry_arena` parameter (`compiler/src/check/lower.tin:9655-9667`, `callvalues.tin:40-70`), and the borrow checker already identifies the output region independently of the return tag spelling (`facts.tin:726-728`, `lifetimes.tin:49-60`). The failure is **not** that unqualified `vec.new[T]()` defaults to the thread arena; rather, it is **missing modular lifetime evidence** proving that the borrowed slices extracted from `buf` outlive the destination backing of freshly default-constructed nested containers inside `decode_struct_val` / `JsonRead` / `JsonDefault`.

#### Soundness Invariants (Must Not Be Weakened)

Any fix MUST preserve three existing Tinfold memory-safety invariants:

1. **Never auto-satisfy `outlives` for `<heap>`:**
   - `compiler/src/borrow/bounds.tin:29-36` and `effects.tin:327-343` check heap-selected element bounds against `static_region` because a heap owner can move, be returned (`fun make() -> Item<heap>`), or be inserted into another container.
   - Decoding borrowed `&Slice[u8]` views of a non-static `buf` into `<heap>`-backed nested containers MUST remain rejected unless the returned owner's borrow dependency on `buf` is fully tracked by the escape checker (`E0418`/`E0420`) without weakening `bounds.tin`. For long-lived `<heap>` storage without borrowing `buf`, callers either decode into a lexical arena `<a>` outlived by `buf` or decode into owned `String<heap>` fields (note: `std/json/codec.tin:773-782` does not yet provide built-in `JsonRead`/`JsonDefault` impls for `String`, so owned-`String` decoding requires either adding those standard impls or a custom codec).
2. **Distinguish receiver backing from invocation scope in `decode_into`:**
   - In `with arena outer { doc: ApiDoc<outer> = ...; with arena scratch { codec.decode_into(&!doc, &!buf)?; } }`, `doc.items` belongs to `outer`, whereas the active invocation scope is `scratch`. Allocating nested `Item.tags` in `scratch` and pushing them into `doc.items` (`outer`) would dangle when `scratch` exits!
   - **Initial contract (uniform backing):** Require **both** (a) **exact backing identity** for allocations governed by the same declared storage parameter (`LANGUAGE.md:304,326`—an outer arena outliving an inner arena does *not* satisfy backing identity for `Item<inner>`), and (b) **outlives compatibility** for borrows stored inside those allocations. Reject mismatched/mixed-storage destinations until independent per-field storage relationships are explicitly modeled.
3. **Check borrow origin and invalidation, not lexical declaration order:**
   - Negative `E0437` evals must test the actual borrow origin and invalidation (`effects.tin:280-324,366-380`), including local descriptors holding static, outer-arena, current-arena, and heap-owned slices.

#### Design Path (Building on Existing Factory Machinery)

Rather than inventing an ad-hoc trait syntax (`fun json_read<out>... where buf outlives out`, which neither parses in `compiler/src/syntax/declarations.tin:270-298` nor matches Tinfold's named-storage-tag `where` convention in `std/ini.tin:37`), build on the compiler's existing generic-factory machinery (`docs/LANGUAGE.md:328`, `compiler/src/check/contracts.tin:25-39,100-127`, `generic_backing.tin:12-19`):

1. **Step 1 (Investigation & minimal repro):** Add a minimal reproduction fixture for `decode[Item<a>]` and `decode_into[Doc<a>]`, and trace the exact borrow-summary provenance loss from `JsonDefault.json_default` -> `default_val` -> `decode_struct_val` -> `decode_struct_into` -> caller.
2. **Step 2 (Separate allocator forwarding, factory result substitution, and borrow obligation):**
   - Extend the existing `Self<out>` / named-tag `where <src> outlives out` contract so a reflective generic decoder can express: "if `T` allocates in the inherited scope, borrows from `<src>` (i.e. `buf: &!<src>Slice[u8]`) are valid in that scope only when `<src> outlives out`."
   - Enforce storage-argument matching on `decode[Item<a>](...)<b>` (which currently compiles for scalar vectors without rejecting the `<a>` vs `<b>` mismatch).
3. **Step 3 (`std/json/codec.tin` update):** Update `JsonDefault` / `JsonRead` for `VecBuffer[T]` and `Map[K, V]` to construct in `<out>`, migrate `benchmarks/langs/tinfold/json_bench.tin` `tags` from `json.Raw` to `VecBuffer[&Slice[u8]]<s>`, and add positive + negative `E0437` evals for both `decode` and `decode_into`.

---

### 4.2 Declarative Field Renaming & Defaults (`JsonMeta`, Pure Comptime)

Tinfold has no `#` sigils or proc-macros ([Decisions §11](DECISIONS.md#11-comptime-const-generics-and-reflection)). Instead, `std:json/codec` uses a **comptime-evaluated metadata trait** (`JsonMeta`).

#### 4.2.1 Public Schema Types & Trait (`std:json/codec`)

```tin
pub type Case enum[u8] {
    AsIs = 0;
    Camel = 1;          // user_id -> userId
    Snake = 2;          // userId  -> user_id
    Kebab = 3;          // user_id -> user-id
    Pascal = 4;         // user_id -> UserId
    ScreamingSnake = 5; // user_id -> USER_ID
}

pub type FieldRule struct {
    field: &<static>str;     // Tinfold struct field name (validated at comptime)
    rename: ?&<static>str;   // explicit wire name (overrides rename_all)
    skip: bool;              // omit from encode/decode wire format
    default_missing: bool;   // on missing key in JSON, reset to default_val instead of MissingField
}

pub type VariantRule struct {
    variant: &<static>str;   // Tinfold enum variant name (validated at comptime)
    rename: ?&<static>str;   // explicit wire name (overrides rename_all)
}

pub type AdjacentTag struct {
    tag: &<static>str;
    content: &<static>str;
}

pub type EnumTag enum {
    External;                // default: "Unit" / {"Variant": payload}
    Internal: &<static>str;  // {"type": "Variant", ...struct fields...} (Phase 4B)
    Adjacent: AdjacentTag;   // {"t": "Variant", "c": payload} (Phase 4B)
}

pub type TypeMeta struct {
    rename_all: Case;
    enum_tag: EnumTag;
    deny_unknown: bool;
    fields: &<static>Slice[FieldRule];
    variants: &<static>Slice[VariantRule];
}

pub type JsonMeta trait {
    fun json_meta() -> TypeMeta;
}
```

#### 4.2.2 Respecting Comptime Publication Boundaries (Verified Against Compiler)

In Tinfold's current comptime evaluator (`compiler/src/check/comptime_query.tin:129-157`), returning an aggregate containing `&<static>str` or slices across the `comptime` boundary fails with **`E0714`**, and passing a runtime local `x := comptime ...` into a second `comptime ...` expression fails with **`E0401`** (`docs/COMPTIME.md:99`).

Therefore, `TypeMeta` **never crosses the comptime boundary**:

- `JsonMeta.json_meta[T]()` is called **only inside comptime helper functions** in `std/json/codec.tin`.
- Each comptime query performs all validation and transformation inside a **single `comptime` evaluation** and returns only a scalar (`bool`, `u8`) or a single published static slice (`&<static>Slice[u8]` via `meta.publish_slice`):
  - `comptime validate_struct_meta[T]() -> bool` (checks unknown field names, duplicate rules, wire-name collisions, `skip` defaultability; calls `meta.error` on any violation).
  - `comptime wire_field_name[T](f.name) -> &<static>Slice[u8]` (applies `FieldRule.rename` or `rename_all`, published via `meta.publish_slice`).
  - `comptime wire_field_prefix[T](f.name) -> &<static>Slice[u8]` (single-shot evaluation combining wire-name resolution + JSON escaping; preserves the existing >40-byte runtime-escaping fallback in `codec.tin:354-357,413-418`).
  - `comptime field_flags[T](f.name) -> u8` (bitmask of `SKIP`, `DEFAULT_MISSING`).
  - `comptime deny_unknown[T]() -> bool`.

#### 4.2.3 Exact Semantics (Streaming, Reuse, and DOM Consistency)

All three codec paths—`to_json`, streaming `decode`/`decode_into` (both `<= 64` and `> 64` field paths), and DOM `from_json_val` (`codec.tin:827-857`)—share the same comptime wire-name resolver:

- **`default_missing: true`:** When a key is absent from the JSON object, both `decode` and `decode_into` reset the field to `default_val[f.Type]()` (dropping any previous owned value in `decode_into`, matching optional-field reset semantics in `codec.tin:634-642`). Explicit JSON `null` on a non-optional `default_missing` field returns `JsonErr.InvalidToken` (only *absence* triggers the default).
- **`skip: true`:** Omitted from `to_json`. On `decode`, initialized via `default_val`. On `decode_into`, preserved untouched (since it is not part of the wire format). If the incoming JSON contains a key matching a skipped field's name, it is treated as an unknown key (skipped normally, or rejected when `deny_unknown: true`).
- **Repeated keys:** Last value wins, replacing and dropping any previous owned value. Note the streaming vs. DOM difference on invalid earlier duplicates (e.g. `{"n":"bad","n":42}` for numeric `n`): streaming `decode`/`decode_into` validates every occurrence in order (returning `InvalidNumber` on `"bad"`), whereas DOM `json.object_get` (`std/json.tin:1281`) resolves the last occurrence; document this explicitly.
- **`deny_unknown: true`:** Unknown object keys (including keys matching a `skip: true` field) return a dedicated `JsonErr.UnknownField` variant.
- **Custom trait overrides:** Custom `JsonEncode`, `JsonRead`, `JsonReadInto`, or `JsonDecode` impls take precedence over reflective `JsonMeta`.
- **Performance & compile-time measurement:** Measure compile time, peak compiler memory, generated binary/static-data size, and encode/decode throughput on structs with 64, 65, and 256 fields and long escaped wire names (do not assume zero code-size delta without measurement).

### 4.3 Tagged Enums (`EnumTag.Internal` and `EnumTag.Adjacent`) — Separate Phase

Tagged enums ship **after** field renaming/defaults and require a **genuinely read-only string scanner/comparator** first:

1. **Non-mutating scan invariant (critical):**
   - `std/json/reader.tin:249-260` mutates `buf` in place when unescaping strings (`unesc.read_string_slow`). Calling `next_object_key` before deciding whether to rewind would corrupt escaped keys like `{"user\u005fid":42,"type":"started"}`!
   - Therefore, **no speculative pass may mutate bytes that a later pass will parse.** Implement a read-only JSON string scanner/comparator (no arbitrary 128-byte cap; respects `st.limits.max_string`) used from the first key onward. Commit to the mutating in-place reader only *after* the variant and decode strategy are chosen.
2. **Restrict `EnumTag.Internal(tag)` to reflective struct payloads:**
   - A struct with a custom `JsonEncode` or `JsonRead` impl (such as `json.Raw`) need not encode as a JSON object. Validate at comptime that every payload variant of an internally tagged enum is a struct with `!meta.implements[P, JsonEncode]() && !meta.implements[P, JsonRead]()` (and no field wire-name collision with `tag`).
3. **Reader limits & edge cases (must match tag-first and tag-last identically):**
   - The discriminator counts toward `max_items` like every other object member.
   - Define and test: depth inheritance on temporary adjacent-content cursors (bounded strictly to the skipped value's byte range), duplicate discriminator/content keys (rejected with `JsonErr.InvalidToken`), unknown fields before/between/after known keys, and errors inside deferred content.
   - Note that deeply nested out-of-order tagged enums can scan quadratically (`O(depth * size)`): document this clearly and consider shipping ordered/tag-first or `Adjacent` first if profiling warrants it.
4. **Why `EnumTag.Untagged` stays deferred:** Speculative multi-variant decoding cannot safely roll back in-place string unescaping in `buf: &!Slice[u8]`. Deferred until a read-only decoder exists; callers needing untagged dispatch can decode `json.Raw` or implement `JsonRead`.

---

## 5. Staged Implementation Plan

Each step is a focused PR with its own acceptance gate:

| Order | Change | Acceptance gate |
| --- | --- | --- |
| 1 | Closure doc sync (`docs/LANGUAGE.md`) + minimal regression fixtures reproducing every remaining gap against `HEAD` | Docs match `HEAD`; repro fixtures isolate each gap |
| 2 | Narrow closure effect precision fixes (whole-receiver interprocedural field effects, alias-sensitive callback fields, borrow-free escape check) | Positive + negative twin evals; all existing scoped-thread regressions pass |
| 3 | Inherited-scope `E0437` investigation + sound uniform-backing nested `VecBuffer`/`Map` decoding (`std:json/codec`) | Sound provenance fix (preserving `<heap>` & `decode_into` invariants); `json_bench.tin` `tags` migrated from `json.Raw`; positive + negative `E0437` evals |
| 4 | By-reference `Eq` and `Hash` (`&Self`, deferring `Ord`) | Clean seed -> stage 0 -> stage 1 -> stage 2 fixed point; release `map`/self-build benchmarks show no regression |
| 5 | Owned keys in `Map` and `Set` (`String<s>`, `VecBuffer[u8]`) + destruction/rehash-unwind audit + heterogeneous `*_str`/`*_bytes` helpers | Counting-destructor evals (key-only, value-only, both-linear) across replace, OOM, remove, clear, drop, tombstone, rehash, and panic unwind |
| 6 | Comptime `JsonMeta` field renaming, `skip`, `default_missing`, `deny_unknown` (shared across streaming + DOM) | Comptime validation evals (`meta.error`), `decode_into` reuse evals, DOM/streaming parity, compile-time & binary-size measurements |
| 7 | Closure result storage tags (`\|<src> ...\|`, `<out>`) across `intern.tin`, `callscope.tin`, `return_tags.tin` (plus deferred ergonomic follow-ups: postfix `!` expected-type propagation and `&?T` conditional binding in separate small PRs) | Indirect-call compatibility + `E0438` heap-rejection evals before narrowing `E0427` |
| 8 | Tagged enums over a genuinely read-only key/value scanner (arbitrary-order `Adjacent` first, then `Internal`) | Escaped-key out-of-order evals, limit-equivalence (`max_items`/`max_depth`) evals, custom-codec struct rejection |
| 9 | Closure per-literal specialization (`mir/specialize.tin`) | Measured throughput gain on `col.each` / `sort.sort_by` with zero semantic changes |

---

## 6. Resolved Decisions

1. **Borrowed-key lookup ergonomics (Step 5):** Ship typed zero-allocation helpers (`map.get_ref_str`, `map.get_ref_bytes`, etc.) alongside relaxed `*_by` primitives. Defer `KeyQuery` until real usage across multiple owned-key types justifies adding associated-type parameter support to the C11 seed.
2. **`JsonErr` for `deny_unknown` (Step 6):** Add a dedicated `JsonErr.UnknownField` variant.
3. **Tagged enum rollout (Step 8):** Ship arbitrary-order `Adjacent` first over the read-only scanner, then `Internal`.
4. **Field metadata ergonomics (Step 6+):** Keep `impl codec.JsonMeta for MyType` until another serializer (`ini`, `fmt`, etc.) demonstrates a concrete need for shared language-level metadata syntax.
