# Payload `error` types (`T ! E`)

**Status:** Draft specification (Revision 3 — peer-reviewed, ready for implementation).

This specification extends Tinfold's `error` declarations (`type Name error { ... }`) to carry optional variant payloads — reusing the unified `enum` variant grammar ([Enums](ENUMS.md)) and internal `PayloadEnum` machinery — while preserving `E0538`, zero-cost flat `error` codes, explicit allocation scopes, and sound `Drop` / borrow checking.

Implementation is split into **two independently reviewable stages**:
- **Stage 1: Copyable payload `error` types** (scalars, fixed arrays, borrow-free copyable structs/enums, acyclic nested errors, and static text with transitive provenance checks).
- **Stage 2: Heap-owning payload `error` types** (`String<heap>`, `VecBuffer[T]<heap>`, `Map[K, V]<heap>`, and structs/enums owning `<heap>`-pinned buffers, with full consuming-operator cleanup, return-proof separation, and unwind safety).

Adopting this specification requires an explicit revision of [DECISIONS.md](DECISIONS.md) §8 and [LANGUAGE.md](LANGUAGE.md) (Result types) before implementation begins.

---

## 1. Problem statement

Today ([DECISIONS.md](DECISIONS.md) §8, [LANGUAGE.md](LANGUAGE.md), `E0538`), `E` in `T ! E` must be a flat `error` type: a 2-byte `u16` tag (`0..65535`) with no variant data.

This works well for low-level `std/` and runtime failures (`AllocErr`, `IoErr`, `Utf8Err`, `JsonErr`), where callers branch on a flat code and hot paths must not pay for large error values.

It creates heavy friction for domain and persistence layers (such as Sacred Parlor) that carry structured failure data across many call boundaries:

1. **Typed identifiers and scalars:** `NotFound { order_id: u64 }`, `RateLimited { retry_after_sec: u32 }`.
2. **Persistence / DB details:** SQLSTATE `[u8; 5]`, constraint name, and diagnostic detail.
3. **Structured validation collections:** a `VecBuffer[FieldIssue]<heap>` (or a `Map` keyed by a copyable field enum/ID; note `std:map.Map[K: Copy + Hash + Eq, V]` requires copyable keys, so `String` cannot be a map key).
4. **Causal error chains:** wrapping a lower-level error (`OrderErr.Db(DbErr)`, `CheckoutErr.Order(OrderErr)`) explicitly, with exhaustive matching and no dynamic dispatch.

Without payloads on `T ! E`, callers have two existing workarounds:

- **Caller-owned out-parameter (`&!ErrorDetail` or `&!?OrderFailure`):**
  - A flat struct out-parameter like `libs/web`'s `ErrorMeta` (`libs/web/error.tin:37-47`) solves additional HTTP-edge requirements (private internal `cause_buf`, bounded 296-byte allocation-free storage, explicit `retry_after_sec`), and remains the right idiom at that edge.
  - A caller-owned optional payload enum (`failure: &!?OrderFailure` alongside `-> Order ! LoadErr`, matching `*_pending` in [MEMORY.md](MEMORY.md)) preserves variant-to-payload coupling and caller-chosen arena backing, and remains a supported idiom when diagnostics are hundreds of bytes and only needed at one boundary.
  - However, across multi-layer call graphs, both still pollute every intermediate signature with an extra `&!` parameter, require local scratch slots and manual bridging at every layer boundary, and rely on convention to keep the `error` code and out-parameter in sync.
- **Tagged `enum` return type (`type OrderOutcome enum { Ok: Order; Err: OrderErr; }`):**
  - Loses `?`, `or (err) { ... }`, `or (err) expr`, `!`, and `DiscardedResult` ergonomics across every call site.

---

## 2. Design space and rejected alternatives

| Option | Summary | Why rejected / tradeoffs |
| --- | --- | --- |
| **A. Lift `E0538` (allow any `enum` / `struct` as `E`)** | `T ! E` accepts arbitrary types like Rust's `Result<T, E>`. | Destroys the nominal `error` kind; drags non-static borrows (`&T`, `&!str`), arena-scoped buffers, `MutexGuard`s, and closures into `E`; widens bare-value wrapping ambiguity (`compiler/src/check/literals.tin:327-328`) across all types. |
| **B. Generalized `?` / `or` on user `enum`s (`Try` trait)** | Keep `T ! E` flat; add a protocol so custom `enum Outcome[T, E]` works with `?`. | Reinvents a second `Result` type with worse syntax, splits the ecosystem, and still requires solving the same linear-error and ABI problems. |
| **C. Implicit out-parameter / hidden context channel** | Compiler threads `&!ErrorDetail` invisibly. | Violates Tinfold's explicit-dataflow principle and hides ABI/stack costs. |
| **D. Staged payload `error` types (this spec)** | Extend `type Name error { ... }` with `enum`-style variant payloads, reusing `PayloadEnum` machinery internally with nominal `error` identity, staged across Stage 1 (copyable) and Stage 2 (heap-owning). | Preserves `E0538`, zero-cost flat `u16` errors, nominal error identity, explicit cross-boundary mapping, and full `?` / `or` / `!` / `match` ergonomics with zero hidden allocations. |

---

## 3. Core design: Payload `error` types

### 3.1 Grammar

Extend `error` declarations to reuse the unified `enum` variant grammar ([Enums](ENUMS.md) §2.1):

```ebnf
error_decl      := [ "pub" ] "type" IDENT "error" "{" error_variant+ "}" ;

error_variant   := IDENT ";"
                 | IDENT ":" type_ref ";"
                 | IDENT "{" struct_field+ "}" [ ";" ] ;
```

Rules matching [Enums](ENUMS.md):
- **Non-empty (`error_variant+`)** and **non-empty inline struct variants (`struct_field+`)**; `Foo {}` is rejected (write unit variant `Foo;`).
- **No `priv` on inline struct variant fields** (fields share the visibility of the enclosing `error` type).
- **No explicit `[repr_ty]` or `= discriminant` clauses** on `error` types (error tags are compiler-assigned dense indices; flat errors remain `u16`).
- **Generic parameters on `error` declarations (`type ParseErr[T] error { ... }`):** Permitted in principle and documented as follow-up work; deferred from Stage 1–2 to keep initial rollout bounded (generic functions `fun f[T](...) -> T ! ConcreteErr` work immediately in Stage 1).
- **No handwritten `impl Drop for MyErr`** on the outer `error` type in Stage 1–2 (synthesized field/variant cleanup runs automatically; outer handwritten `Drop` would break external destructuring per [Enums](ENUMS.md) §3.4).

### 3.2 Concrete examples

**Stage 1 (copyable payload errors):**

```tin
pub type DbErr error {
    Constraint { sqlstate: [u8; 5]; code: u16 }
    NotFound;
    ConnectionLost;
    OutOfMemory;
}

pub type OrderErr error {
    NotFound { order_id: u64 }
    RateLimited { retry_after_sec: u32 }
    Db: DbErr;
    OutOfMemory;
}
```

**Stage 2 (heap-owning payload errors):**

```tin
pub type DbDetailErr error {
    Constraint { sqlstate: [u8; 5]; constraint: String<heap>; detail: String<heap> }
    NotFound;
    ConnectionLost;
    OutOfMemory;
}

pub type FieldIssue struct {
    field: &<static>str;
    message: String<heap>;
}

pub type OrderDetailErr error {
    NotFound { order_id: u64 }
    Validation { issues: VecBuffer[FieldIssue]<heap> }
    Db: DbDetailErr;
    OutOfMemory;
}
```

### 3.3 Construction and pattern matching

Payload `error` variants reuse existing payload `enum` construction and matching rules ([Enums](ENUMS.md) §2.2–2.3, `compiler/src/syntax/unpack.tin:332-426`). No nested pattern syntax or bare inline struct patterns are added by this spec:

```tin
// Construction (implicit Err wrapping in `-> Order ! OrderDetailErr`):
return OrderDetailErr.NotFound { order_id };
return OrderDetailErr.Db(db_err);
return OrderDetailErr.OutOfMemory;

// Same-error propagation:
order := load_order(conn, id)?;

// Cross-boundary wrapping (explicit, zero hidden `From` magic):
row := db.query_order(conn, id) or (e) { return OrderDetailErr.Db(e); };

// Borrowed exhaustive matching (preserves ownership and allows `..` over linear fields):
match &err {
    OrderDetailErr.NotFound { order_id } -> { ... }
    OrderDetailErr.Validation { issues } -> { ... }
    OrderDetailErr.Db(db) -> {
        match db {
            DbDetailErr.Constraint { sqlstate, .. } -> { ... }
            _ -> { ... }
        }
    }
    OrderDetailErr.OutOfMemory -> { ... }
}
```

At an HTTP boundary (`libs/web`), domain errors translate explicitly into `WebErr` + `ErrorMeta` so internal DB details never leak to clients:

```text
Domain failure (OrderDetailErr)
    ↓ explicit handler mapping
WebErr + ErrorMeta (bounded, private cause_buf)
    ↓ existing HTTP error policy
Client response
```

### 3.4 Internal compiler representation (avoiding `TypeKind.PayloadError` traps)

Do **not** add a separate `TypeKind.PayloadError` variant: many switches across `compiler/src/check/properties.tin` (`is_move_only`, `is_linear`, `is_sendable`, `finds_borrow`) and `drop_coverage.tin` have permissive defaults where a missed `TypeKind` silently disables move, drop, or borrow checking.

Instead:
1. **Flat `error` (no payload variants):** stays `TypeKind.Error` — a 2-byte `u16` scalar (`0..65535`), niche `count..=65535` (`compiler/src/check/layout.tin:108-115`), `Copy`, comparable with `==`/`!=`. Zero change to existing `std/` or `libs/` flat error types, or to the `Panic` runtime table validation in `compiler/src/check/system.tin:372-387`.
2. **Payload `error` (at least one variant carries a payload):** uses `TypeKind.PayloadEnum` backed by `EnumDef` / `EnumVariantDef` with a nominal discriminator `EnumDef.is_error = true` (and `repr = u8` when `variants_len <= 256`, `u16` when `257..=65535`, rejected above `65535`).
3. Centralize two predicates:
   - `is_error_type(c, ty)`: `ty.kind == TypeKind.Error || (ty.kind == TypeKind.PayloadEnum && c.enum_defs[ty.id].is_error)` — used for `E0538`, error-specific diagnostics, and public `std:meta` `TypeKind.Error` identity.
   - `is_payload_sum(c, ty)`: `ty.kind == TypeKind.PayloadEnum` — automatically inherits all layout, niche, match/exhaustiveness, drop synthesis, move-only, borrow-replacement, structural equality (`compiler/src/check/compare.tin:61-90`), `ast_handles`, `indirect_caps`, `shapes`, `aggregate` visibility, and comptime publication machinery.
   - **Enum-only operation audit:** Operations that explicitly exclude `error` types — notably `@enum_tag` ([Enums](ENUMS.md) §2.1 / line 147) — must check `!is_error_type(c, ty)` so payload `error` types do not silently inherit enum-only intrinsics.

### 3.5 Layout, sizes, and ABI honesty

`Result` layout (`compiler/src/check/intern.tin:228-256`) is `{ tag: u8, pad, union(T, E) }`.

Because `VecBuffer[T]` is **32 bytes** (`compiler/src/check/properties.tin:83-85`), `String` is **32 bytes** (`std/str.tin:776-778`), and `Map[K, V]` is **80 bytes** (`std/map.tin:42-50`), realistic sizes on 64-bit targets are:

| Type | Physical size (64-bit) |
|---|---:|
| Flat `error` (`WebErr`, `AllocErr`) | **2 B** |
| Stage 1 `DbErr` (`[u8; 5] + u16`) | **10 B** (2-byte aligned) |
| Stage 1 `OrderErr` (`max_align = 8`, `max_size = 10`, `poff = 8`) | **24 B** |
| `u64 ! OrderErr` (Stage 1) | **32 B** |
| `FieldIssue` (`&<static>str` 16 B + `String` 32 B) | **48 B** |
| Stage 2 `DbDetailErr` (`[u8; 5]` + 2× `String`) | **80 B** |
| Stage 2 `OrderDetailErr` (wraps `DbDetailErr`) | **88 B** |
| `u64 ! OrderDetailErr` (Stage 2) | **96 B** |

Notice two important performance realities:
1. **Nested wrapping adds alignment-sized tag overhead** (up to 8 bytes per 8-byte-aligned wrapper layer), and every variant of `OrderDetailErr` (even `OutOfMemory`) occupies the full 88 bytes. Even the motivating Stage 1 `u64 ! OrderErr` (32 B) exceeds the current 24-byte LLVM split-return ceiling.
2. **Narrow ABI guarantees:**
   - `compiler/src/check/literals.tin:339-345` uses `mir.store_none_tag_only()`, which guarantees **no mandatory full-union zeroing during ordinary result construction**, NOT zero-touch returns across all paths (defer ladders in `lower.tin:8397-8400`, non-forwarded aggregate returns in `llvm/calls.tin:427-442`, and the interpreter in `interp/loop.tin:375-379` still move full `ret_width` bytes).
   - Direct split-struct returns (`compiler/src/llvm/calls.tin:66-89`) apply only to direct, non-address-taken, non-closure calls without shared return epilogues or copy profiling, and specifically exclude 16-byte aggregates (only scalar widths or 24-byte `{ i8, i64, i64 }`). Physical register assignment remains target-dependent.
3. **Dedicated representation-size lint (follow-up, not `large_copies`):** `compiler/src/check/large_copies.tin:75-93` intentionally skips move-only values, non-places, and library modules, so it would miss owning `OrderDetailErr` altogether. If Stage 2 measurements warrant it, introduce a separate opt-in/lint-level representation-size diagnostic reporting `sizeof(E)`, `sizeof(T ! E)`, and the largest contributing variant (starting at `> 64 bytes` without imposing a hard language limit; see §8).

---

## 4. Payload contracts (Stage 1 vs. Stage 2)

### 4.1 Acyclic payload graph (Stage 1 & Stage 2)

**All recursive `error` payload graphs are rejected** in Stage 1–2:
- Direct cycles (`type E error { Cause: E; }`), optional cycles (`Cause: ?E;`), and mutual cycles (`A -> B -> A`) are rejected by the layout cycle checker (`compiler/src/check/lower.tin:1163-1195,1235-1265`).
- Indirect cycles through containers (`type E error { Children: VecBuffer[E]<heap>; }`) are also rejected at declaration time so recursive property queries (`is_sendable` in `compiler/src/check/properties.tin:616-662`, storage checks) cannot diverge. Finite acyclic error chains (`CheckoutErr -> OrderErr -> DbErr`) remain fully supported.
- Ensure `ensure_layout` completes `E`'s layout before `intern_result` caches `ResultDef` width/alignment (`compiler/src/check/intern.tin:228-256`).

### 4.2 Forbidden payload types (Stage 1 & Stage 2)

The following are rejected transitively at `error` declaration time:
- Non-static borrows: `&T`, `&!T`, `&str`, `&!str`, `&Slice[T]`, `&!Slice[T]`, `any`.
- All callable types: `&fun(...)`, `fun<heap>(...)` (**critical:** `fun<heap>` can capture non-static borrows per [DECISIONS.md](DECISIONS.md) §10 and `properties.tin:217`), and plain `fun(...)` (avoids comptime/reflection edge cases in v1).
- Synchronization and non-linear move-only handles: `Atomic`, `Mutex`, `Guard`, `Scope`, `Scoped`, `Thread`, `Channel`, `Sender`, `Receiver` (move-only non-linear types like `Atomic` have no compelling error use case and complicate move vs. drop invariants).
- Manual-consume linear types without `Drop` (`drop_coverage.resolve == Absent`).
- Compile-time AST handles (`compiler/src/check/ast_handles.tin`).

### 4.3 Stage 1 allowed payloads (Copyable)

- Primitives, scalars, fixed arrays `[T; N]`, tuples, optionals, copyable borrow-free structs and enums, and acyclic nested Stage 1 `error` types.
- `&<static>str` and `&<static>Slice[T]` **only** when transitive static provenance is verified at every construction/mutation site (not just by declaration syntax).
- Every Stage 1 `error` is `Copy` and non-linear. **Sendability (`Send`) is derived through existing compiler rules (`compiler/src/check/properties.tin:551-553,616-662`, `syncops.tin:14-16`)** — notably, `SliceU8` (`&str` / `&Slice[T]`) is currently classified as non-sendable even when `<static>`, so a Stage 1 `error` containing `&<static>str` is not `Send` unless a separate language change makes proven-static slices sendable.
- **Shared Stage 1 + Stage 2 return-tag and borrow-proof integration:** `compiler/src/check/return_tags.tin:15-21` (`plain = is_error_type(c, result.err)`) and `compiler/src/borrow/returnproof.tin:156-187` / `returns.tin` must be updated in **Stage 1** (since Stage 1 already introduces `PayloadEnum`-backed errors and `&<static>str` payloads), keeping `r.ok`'s return proof independent and never weakening `allow_heap_fields` for `r.ok`.

### 4.4 Stage 2 allowed payloads (Heap-owning)

Stage 2 additionally permits heap-owning buffers and containers (`String<heap>`, `VecBuffer[T]<heap>`, `Map[K, V]<heap>`, `Set[T]<heap>`, `Queue[T]<heap>`, and structs/enums owning `<heap>`-pinned fields) subject to **both** a declaration contract AND a construction/specialization proof:

1. **Declaration contract:** Every owning buffer/container transitively reachable in a variant payload must be `<heap>`-pinned, and every element type must recursively satisfy the Stage 2 error payload rules (no arena-backed elements inside a `<heap>` vector, no `<_>` existential backing unless concretely proven heap-only, no non-static borrows).
2. **Construction, specialization, and mutation proof:** Because Tinfold distinguishes shape compatibility from concrete storage backing (`compiler/src/check/compatibility.tin:4-35`, `scoped_fields.tin:137-262`, `backing.tin:27-38`), checking the declaration alone is insufficient. Every value entering a payload `error` variant (at construction, generic instantiation, assignment, or `&!` mutation) must be proven to have concrete `<heap>` backing across all transitive fields and elements — including nominal wrappers like `String<heap>` (`std/str.tin:776-778`), not just bare `VecBuffer` fields.
3. **No hidden allocations:** Constructing a Stage 2 error never allocates implicitly; the failing branch allocates explicitly under `with heap` / `<heap>` and handles `AllocErr` explicitly (e.g., returning `OutOfMemory`).

---

## 5. Ownership, `Drop`, borrow proofs, and control-flow soundness (Stage 2)

### 5.1 Consuming-operator ownership transfer (`!`, `?`, `or`)

In Tinfold, `Lowering.expression` (`compiler/src/check/lower.tin:6231-6239`) already calls `ownership.mark_moved` (clearing the drop flag and marking the local unavailable) when a move-only local is read as an expression operand. Therefore, **evaluating a consuming operator (`!`, `?`, `or`) transfers ownership of the entire `Result` operand to the operator**, regardless of whether the operand came from a local, a call temporary, a field, or a nested expression. Operator lowering must never depend on inspecting or preserving the operand's prior drop flag.

1. **Unwrap `!` (`compiler/src/check/operators.tin:115-175`):**
   - On the `Err` branch, if `ctype.is_linear(c, rdef.err)`, emit explicit `Drop` for the active `rdef.err` payload at `val.place.offset + rdef.payload_offset` **before** `MirOp.Panic` — unconditionally, whether `val` originated from a local or a temporary.
   - On the `Ok` branch, move `rdef.ok` into `dst`.
2. **Propagation `?` (`compiler/src/check/lower.tin:4979-5018`):**
   - On the `Err` branch, copy `rdef.err` into `ret_place` and call `emit_fn_return`.
   - **Manual-consume `Ok` + owning `Err` unwind hazard:** `compiler/src/check/drop_coverage.tin:154-157` requires coverage of *both* `Ok` and `Err` before synthesizing whole-result `Drop`. For `fun acquire() -> ManualResource ! RichErr`, `prepare_drop(c, ret_place)` at `lower.tin:8384-8399` returns `none`, so if an enclosing `defer` panics during `emit_fn_return`, the active `RichErr` in `ret_place` would leak!
   - **Fix (static AND dynamically selected `Result` returns):**
     - For `?` and statically known `Err` returns where whole-result `prepare_drop` returns `none`, register pending cleanup directly for the known active `rdef.err` payload (`ret_place.offset + fn_rdef.payload_offset`, typed `fn_rdef.err`) before running defers.
     - For dynamically selected `Result` returns where the active variant is unknown at compile time (e.g., `fun forward() -> ManualResource ! OwnedErr { defer may_panic(); return acquire(); }`, forwarding a local `Result`, or returning a branch-selected `Result`), either emit active-variant-aware pending cleanup (checking the result tag on unwind and dropping `OwnedErr` if `Err`, while rejecting if a manual-consume `Ok` would be abandoned) or reject returning a `ManualResource ! OwnedErr` across an enclosing defer ladder until active-variant pending cleanup is implemented.
3. **Diverging `or` (`compiler/src/check/lower.tin:5096-5145`):**
   - **Bound `or (e) { ... }`:** `lower_fallback` -> `lower_bound_block` (`lower.tin:8418-8423`) **already** calls `register_drop` on newly introduced bindings. Do **not** double-register; verify that `rdef.err` participates in `drop_target` and that moving `e` inside the block clears its drop flag.
   - **Unbound `or { ... }`:** On the `Err` branch, if `ctype.is_linear(c, rdef.err)`, emit `Drop` for `rdef.err` before entering the fallback block.
4. **Value-producing `or` (`compiler/src/check/operators.tin:201-290`):**
   - **Unbound `or fallback`:** On the `Err` branch, emit `Drop` for linear `rdef.err` before evaluating `fallback`.
   - **Bound `or (e) fallback`:** Establish a real cleanup scope (`base := c.defer_count; top := c.unwind_top; register_drop` for `e`), evaluate `fallback` **into `dst` before** running cleanup for `e`, and **keep `dst` unwind-protected throughout `e`'s cleanup** (registering pending cleanup for `dst` if `dst` is `DropSafe` linear, and rejecting if `dst` is a manual-consume non-`DropSafe` owner that could be abandoned if `e`'s destructor panics, per `lower.tin:8327-8344` and `ownership.tin:548-579`). Transfer ownership of `dst` to the surrounding expression only after `e`'s cleanup succeeds. Reject any borrow of `e` that escapes through `dst` (e.g., `or (e) borrow_msg(&e)`). If `fallback` panics or `?`-returns early, unwind/defer runs `e`'s registered drop once.
5. **Partial construction and destructor panics:**
   - Reusing payload `enum` inline-struct construction ensures that if a second field expression fails or panics (e.g., `DbDetailErr.Constraint { sqlstate, constraint = copy1()<heap> or ..., detail = copy2()<heap> or ... }`), earlier initialized owning fields are dropped once, the incomplete variant is never dropped as initialized, and destructor panics follow standard unwind rules.

### 5.2 Borrow return proofs (`compiler/src/borrow/returnproof.tin` & `returns.tin`)

`compiler/src/borrow/returnproof.tin:156-187` explicitly assumes *"Error results and `none` carry no bytes"*, and `compiler/src/check/storage.tin:437-464` sets `MirFun.allow_heap_fields` based on `r.ok`.

- **Do NOT** set `allow_heap_fields = true` for functions merely because `r.err` has `<heap>` fields — that would weaken the return proof for `r.ok`!
- Instead, preserve the `r.ok` return proof independently, and treat `r.err` as storage-valid whenever it satisfies §4.3–§4.4 (all borrows static, all owners `<heap>`-pinned):
  - `compiler/src/check/return_tags.tin:15-21`: update `plain = is_error_type(c, result.err)`.
  - `compiler/src/borrow/returnproof.tin` / `returns.tin`: keep `known_error` tracking for `StoreNone` + whole-value `Result` copies so a function with `<out>` or `<param>` return tags can still return `Err(e)` without violating `r.ok`'s region proof, while validating that any error payload construction carries only static borrows / `<heap>` owners.

### 5.3 `match`, `if ... is`, and `E ! E` compatibility

- **`match` and `if ... is`:** With linear `rdef.err`, both `Ok` and `Err` arms of `T ! E` can be linear. Consuming `if res is Err(e)` (or `if res is Ok(v)`) follows existing linear-enum rules (`compiler/src/check/conditions.tin:195-208`, `lower.tin:7242-7248`): a non-exhaustive consuming binding pattern over a result whose *other* arm is linear is rejected (use exhaustive `match`, `?`, or `or`). Note: `compiler/src/check/conditions.tin:66-74` currently unwraps `&` references only for `Enum` and `PayloadEnum`, not `Result`; therefore borrowed `match &err` works on payload `error` values (which are `PayloadEnum` internally), while borrowed `match &res` / `if &res is ...` on a `Result` is out of scope unless `conditions.tin` is extended to unwrap `&Result` as well. Failed `match` guards and failed `&&` clauses must leave the scrutinee/error intact or properly cleaned up per [MEMORY.md](MEMORY.md).
- **`E ! E` and `?E ! E` compatibility:** Preserve existing bare-value wrapping precedence in `compiler/src/check/literals.tin:325-359` rather than retroactively banning `E ! E` (which could break existing flat-error or generic `T = E` code). Document the existing precedence explicitly; any explicit `Ok(...)`/`Err(...)` disambiguation is a separate decision.

---

## 6. Reflection (`std:meta`), `fmt.debug`, comptime, seed, and tooling

### 6.1 Prerequisite fix: existing `error_defs` reflection indexing

Before extending reflection, fix and test an existing discrepancy: `compiler/src/check/registration.tin:62-69` and `variants.tin:46-50` index `c.error_defs` by full `ty.id` (with 2 built-in placeholders at `lower.tin:9695-9721`), whereas `compiler/src/check/descriptors.tin:13,27` and `meta_info.tin:362,417` subtract `c.t.errors.len`. Add a regression eval with >= 3 user-defined flat errors + built-in errors comparing `@variants[E]()` and `meta.type_info[E]()` against `match`.

### 6.2 `std:meta` and `fmt.debug`

- **Staged reflection schema:** Keep `TypeKind.Error = 7`. In Stage 1, preserve flat `ErrorInfo` initially and expose payload error variant descriptors via `@variants[E]()` (reusing `EnumVariantInfo` / `EnumDef`); migrate `std:meta.ErrorInfo` atomically (updating `std/meta.tin:117` and all blob writers in `compiler/src/check/meta_info.tin:352-483` with exact metadata tests) only if callers require it (see §8).
- **`std:fmt` (`std/fmt/inspect.tin:223-241`):** Today `inspect.tin` checks `has_drop` and prints `<opaque>` for any enum with a destructor, and has no `TypeKind.Error` branch. Add `TypeKind.Error` handling, and distinguish synthesized fieldwise `Drop` (inspectable fields, respecting `priv`) from handwritten `Drop` (`<opaque>`) if Stage 2 errors should render their fields in `fmt.debug`.

### 6.3 Comptime & static publication

Because Stage 1 permits `&<static>str` / `&<static>Slice[T]` payloads, payload `error` types must route through the existing payload-enum comptime and publication paths (`compiler/src/check/comptime_query.tin:212-293,373`, `compiler/src/check/publication.tin:28-110`):
- **Ordinary comptime return:** applies existing pointer-free and linearity checks.
- **Explicit static publication (`meta.publish_value` / `publish_slice`):** recursively relocates permitted static references using discriminant-guarded plans; never reads inactive variant bytes; deterministically zeros padding and unused union tails. Explicitly cover payload `error`s nested inside `?E` optionals and `T ! E` results (`compiler/src/check/publication.tin:68-110` must emit recursive publication spans for those wrappers rather than falling back to raw bytes).
- **Stage 2 heap-owning errors:** rejected for comptime escape and static publication.

### 6.4 C11 seed, backend parity, and tooling

- **C11 seed (`bootstrap/`, [DECISIONS.md](DECISIONS.md) §1):** `compiler/src` does not use payload `error` types (it uses `Fail` + `&!Pending`), so `bootstrap/` does not need payload `error` support.
- **Native, interpreter, and MIR parity:** Verify tag width transitions (255/256/257 variants), nested optional niches, `compiler/src/mir/buffers.tin` optimization assumptions, direct/indirect/closure calls, and identical results across native, interpreter, and comptime engines.
- **Tooling (shipped with Stage 1 per [DECISIONS.md](DECISIONS.md) §11):** `compiler/src/format/`, `compiler/src/lint/`, `compiler/src/ide/`, `tools/tree-sitter-tinfold/`, and `tools/zed/`.

---

## 7. Required adversarial eval matrix

Every stage requires positive, negative, and exact-message (`diag_*`) evals in `evals/mainline/` with `scripts/diagnostics-coverage.sh` passing. Stage 2 ownership cases must verify **both** allocation/leak counts (`std:mem`) **and** destructor call counts/ordering.

### Stage 1 (copyable payload errors)
- Flat `error` regression: 2-byte size (`std:meta.size_of`), reflection indexing (>= 3 user errors + built-in errors), `Panic` runtime table validation.
- Exact layout evals (`std:meta.size_of`) for Stage 1 `DbErr` (10 B), `OrderErr` (24 B), `u64 ! OrderErr` (32 B).
- Unit, single-payload, and inline struct error variants: construction, `?`, `or`, `or (e)`, `!`, `match`, `match &err`, `is`; `@enum_tag` rejected on payload `error`.
- Tag widths and optional niches at 255, 256, and 257 variants.
- Direct, optional (`?E`), and mutual (`A <-> B`) recursive error cycle diagnostics.
- Rejection of non-static borrows (`&T`, `&str`, `&!str`), `any`, `&fun`, `fun<heap>`, `fun`, `Atomic`/`Mutex`/`Guard`/`Scope`, AST handles, empty `Foo {}`, `priv` variant fields, and outer handwritten `Drop`.
- Static slice payload: provenance check, comptime static publication (standalone, inside `?E`, and inside `T ! E`) with relocation and zeroed padding, inactive variant untouched.
- Thread-transfer (`Send`) positive eval (scalar/struct payload `error`) and negative eval (`&<static>str` payload `error` rejected under current `is_nonsendable_kind` rules).
- Generic function `fun f[T](...) -> T ! E` instantiated with `T = E`.
- Direct, indirect, and closure calls; native, interpreter, and comptime parity.

### Stage 2 (heap-owning payload errors)
- Exact layout evals (`std:meta.size_of`) for Stage 2 `DbDetailErr` (80 B), `OrderDetailErr` (88 B), `u64 ! OrderDetailErr` (96 B).
- `r := make(); r!` and `make()!` with an owned error: error dropped exactly once on panic unwind.
- `r?` followed by reuse: use-after-move diagnostic.
- `?` with a panicking enclosing `defer`: pending error dropped exactly once.
- `?` in `fun f() -> ManualResource ! OwnedErr` with a panicking enclosing `defer`: active `OwnedErr` dropped once despite non-`DropSafe` `Ok` type.
- Dynamically selected `return acquire()` / local-result return of `ManualResource ! OwnedErr` across a panicking `defer`: active `OwnedErr` dropped once (or rejected safely where active-variant cleanup is unavailable).
- Unbound block `or { ... }` and unbound value `or fallback`: error dropped once before fallback.
- Bound block `or (e) { return Outer.Inner(e); }`: ownership transferred once, no double-drop.
- Bound value `or (e) extract_owned(e)`: returned owner survives binding cleanup.
- Bound value `or (e) make_owned_fallback()` where `e`'s destructor panics: `dst` fallback owner is dropped on unwind (not leaked), and manual-consume fallback owners are rejected safely.
- Bound value `or (e) borrow_msg(&e)`: borrow escape rejected.
- Bound value `or (e) panics()`: error dropped exactly once on unwind.
- Partial inline-variant construction (`DbDetailErr.Constraint { ..., constraint = ok_alloc, detail = fail_alloc }`): first field dropped once, incomplete variant never dropped.
- Destructor panic inside nested error: remaining cleanup follows reverse unwind order.
- Both `Ok` and `Err` linear: exhaustive `match`, consuming `if res is Err(e)` rejected when `Ok` is linear, failed `match` guard leaves scrutinee intact.
- Replacing a local `Result` while its payload is borrowed: invalidation diagnostic.
- Storage-proof rejection: `String` from `<scratch>` into `String<heap>` error variant; `<heap>` `VecBuffer` containing arena-backed owners; generic wrapper with `<_>` existential backing; `&!` mutation attempting to store arena owner into error payload.
- Indirect recursive error (`VecBuffer[E]<heap>`): rejected cleanly without compiler recursion.
- Zero-sized payload with `Drop`: destructor still runs.

---

## 8. Decisions and follow-up work

Agreed direction (incorporating user preferences and peer review):
1. **Staged rollout:** Ship in two independently reviewable stages — **Stage 1** (copyable payload `error` types + reflection-indexing fix + comptime/tooling) followed by **Stage 2** (heap-owning payload `error` types + consuming-operator cleanup, unwind protection, and construction-time storage proofs) — with follow-up items documented below.
2. **Revise [DECISIONS.md](DECISIONS.md) §8 & [LANGUAGE.md](LANGUAGE.md):** Update §8 before Stage 1 implementation to allow borrow-free, `<heap>`-or-value payload `error` types while retaining flat `error` codes and `&!ErrorMeta` / `&!?Failure` as idiomatic choices for zero-alloc edges and giant single-boundary diagnostics.
3. **Cross-boundary error mapping:** Keep explicit `or (e) { return Outer.Inner(e); }` (no implicit `From` trait magic on `?`, no new syntax).
4. **Reflection (`std:meta.ErrorInfo`):** Preserve flat `ErrorInfo` initially and expose payload error variant descriptors via `@variants` first; migrate `ErrorInfo` only if callers need it.
5. **Documented follow-up work (introduce only if measured/needed):**
   - **Generic `error` declarations** (`type ParseErr[T] error { ... }`): acceptable in principle; add as follow-up if concrete generic error use cases emerge.
   - **Representation-size lint:** introduce an opt-in/lint-level warning (starting at `> 64 bytes` for payload `error` and `T ! E`) once Stage 2 real-world error sizes are measured.
   - **Companion `std:box` / `Heap[T]`:** defer until Stage 2 measurements show inline error sizes need 8-byte indirection (noting a boxed payload `error` is still 16 B with its tag, and `u64 ! E` is 24 B).
   - **Borrowed `match &res` / `if &res is ...` on `Result`:** follow-up if needed by extending `compiler/src/check/conditions.tin:66-74`.
   - **Proven-static slice `Send`:** separate language change if `&<static>str` errors must cross threads.
