# Dynamic Trait Dispatch (`dyn Trait`)

**Status:** agreed (design locked; ready for Stage 1 implementation)  
**Related:** [Language — Traits](LANGUAGE.md#traits) · [Closures](DECISIONS.md#10-closures) · [Memory and ownership](MEMORY.md) · [Web framework](WEB.md) · [Multithreading](MULTITHREADING.md) · [LLVM lowering](COMPILER.md#4-calls-and-functions) · [Design decisions](DECISIONS.md#13-what-every-solution-optimizes-for)

## 1. Problem

Tinfold trait dispatch is currently 100% static and monomorphized ([LANGUAGE.md](LANGUAGE.md#trait-dispatch)). That is ideal for hot-path generic algorithms and containers (`Iter`, `Push`, `Hash`, `Eq`), where zero-cost specialization matters.

It creates heavy friction at **dependency-injected application boundaries** — such as hexagonal web services over [`libs/web`](WEB.md) where an `AppState` holds 10+ port traits (`OrderStore`, `StorefrontStore`, `PaymentGateway`, `EmailSender`, …) backed by PostgreSQL/HTTP adapters in production and by in-memory fakes, spies, or fault injectors in tests.

### Comparison of existing approaches in Tinfold

| Approach today | Strengths | Where it breaks down |
| --- | --- | --- |
| **Monomorphized `AppState[S1, ..., S10]`** (or generic composition root over `trait Stores`) | Zero indirect calls; runtime backend selection is still possible at the outermost composition root before entering the specialized server. | Forces every route handler (`fun get_order[S: Stores](req: &web.Req[S], res: web.Res)`) and route group to be generic; duplicates compiled handler IR per concrete prod/test wiring; prevents heterogeneous collections of adapters. |
| **Closed `enum` dispatch** (`enum OrderStore { Pg(..), Fake(..) }`) | Zero indirect calls; inline storage; works today. | Violates dependency inversion (the production enum must import or know every test fake/spy); sizes every value to the largest variant; requires `O(traits × methods)` manual `match`-forwarding boilerplate. |
| **Struct of closures (`&fun` / `fun<heap>`)** | No new language feature. | Safe Tinfold has no raw `ptr` erasure. A struct of `&fun` costs `N` frame slots and `N × 8 B` per store; a struct of `fun<heap>` costs `N` separate heap allocations per store **and cannot own move-only state** (`PgPool`, `Mutex[FakeState]`) because closures forbid move-only captures (`E0473`). |
| **Context `any` + plain function table** | Avoids per-method heap closures by passing a borrowed context `any` to plain `fun` pointers. | Requires a runtime `match` type-check in every adapter method, manual adapter boilerplate per trait/impl, and inherits `any`'s lifetime/sendability limits (and cannot own move-only state). |

### Why not `Arc<dyn Trait>`?

Rust web servers commonly inject `Arc<dyn OrderStore>`. Tinfold intentionally has **no reference counting** ([DECISIONS.md §10](DECISIONS.md#10-closures)). Instead, `libs/web` and `std:http` own `state: AppState` in `main` (or a test frame) and lend `&AppState` across `with workers` network threads via `web.routes(&state, &cfg)` (note that `web.route[S]` still boxes one per-route `fun<heap>` closure on `http.Router`, and `std:thread` uses `Workers`/`Worker[R]`). Shared mutable state inside adapters uses `Mutex[T]`, `Atomic[T]`, or `Channel[T]`.

Tinfold therefore does not need `Arc`. It needs **trait objects that mirror Tinfold's ownership model** (paralleling `&fun` and `fun<heap>` in [DECISIONS.md §10](DECISIONS.md#10-closures)):

| Closures (existing) | Trait objects (proposed) | Stage | Ownership & allocation |
| --- | --- | --- | --- |
| `fun(T) -> R` | concrete `T` / static dispatch | existing | Zero-cost static dispatch |
| `&fun(T) -> R` | `&dyn Trait` | **Stage 1** | Shared borrowed trait object; `Copy`; 0 heap allocations |
| — | `&!dyn Trait` | **Stage 2** | Mutable borrowed trait object; 0 heap allocations |
| `fun<heap>(T) -> R` | `dyn<heap> Trait` | **Stage 3** | Self-contained move-only heap owner; compiler-provided `Drop`; explicit `! AllocErr` |

Staging `&dyn Trait` first delivers zero-allocation hexagonal dependency injection for `libs/web` and tests immediately with a small, tractable soundness surface, before expanding to mutable dispatch (Stage 2) and owned heap erasure (Stage 3).

---

## 2. Syntax, Grammar, and Coercions

### 2.1 Contextual `dyn` (Zero New Reserved Keywords)

`dyn` is **contextual in type position**, not a reserved keyword (preserving existing identifiers such as `dyn` in `evals/mainline/gzip/deflate_edge_cases.tin:47`).

Three trait-object types are defined across Stages 1–3:

1. **`&dyn Trait`** (and `&<tag>dyn Trait`) — shared borrowed trait object (16 bytes, `Copy`). *(Stage 1)*
2. **`&!dyn Trait`** (and `&!<tag>dyn Trait`) — mutable borrowed trait object (16 bytes, same copy/alias rules as `&!T`). *(Stage 2)*
3. **`dyn<heap> Trait`** — heap-owned trait object (16 bytes, move-only, linear with compiler-provided `Drop`). *(Stage 3)*

**Exact parser lookahead (`compiler/src/syntax/types.tin:417–455`, `648–657`):**
- After `&` or `&!` (and optional `<tag>`): if the current token is identifier `dyn` **and** the next token starts a trait path **without** a dot immediately after `dyn` — specifically, `Ident` (not `.`), so `&dyn.X` continues to parse as a reference to module-qualified type `dyn.X`, and `&dyn` followed by `,`, `)`, `;`, `]`, `}`, `=`, `->`, `!` continues to parse as a reference to a type named `dyn` — then parse `&dyn <TypePath>` / `&!dyn <TypePath>`.
  - To support root-qualified trait paths (`.mod.Trait`) without colliding with `&dyn.X`, either require module-imported alias names (`ports.OrderStore`) or parenthesize/resolve when `dyn` is followed by `Ident` (and if `.mod.Trait` is needed, a follow-up check verifies whether `dyn` is a known module import; if not, treat `.` as root-qualified trait path). To keep the parser 100% syntactic and unambiguous, Stage 1 accepts `Ident` or `Ident.Ident...` after `dyn` (all imported and local traits) and rejects `&dyn .foo` unless a leading-dot form is explicitly needed.
- In value type position (Stage 3): `dyn<heap> <TraitPath>` parses as a heap-owned trait object iff `dyn` is followed by `<heap>` **and** a trait path token (`Ident`). A hypothetical user struct named `dyn` with backing (`dyn<heap>` followed by `;`, `,`, `)`, `=`, etc.) is unambiguous because no trait path follows `<heap>`.
- **No bare unsized `dyn Trait`:** Just as Tinfold has no bare unsized `Slice[T]` or `str`, bare `dyn Trait` outside `&`, `&!`, or `dyn<heap>` is a compile error (`E05xx`).

### 2.2 Calling Operations & Generic Interoperability

Tinfold keeps its free-function trait-qualified call syntax ([LANGUAGE.md#calling-trait-operations](LANGUAGE.md#calling-trait-operations)):

```tin
order := OrderStore.find(req.state.orders, id)?;      // req.state.orders: &dyn OrderStore
OrderStore.save(store, &order)?;                      // store: &!dyn OrderStore (Stage 2)
order2 := OrderStore.find(&req.state.orders, id)?;    // req.state.orders: dyn<heap> OrderStore (Stage 3)
```

- When `Trait.op(first, args...)` receives `&dyn Trait` or `&!dyn Trait` as argument 0, it dispatches dynamically through `Trait`'s vtable slot for `op`.
- Calling a `&!Self` method with `&dyn Trait` is rejected (`E0504`).
- Calling a `&Self` method with `&!dyn Trait` coerces `&!dyn Trait` → `&dyn Trait`.
- Calling `Trait.op` on an owned `x: dyn<heap> Trait` requires explicit `&x` (which produces `&dyn Trait`) or `&!x` (which produces `&!dyn Trait`). There is no separate `&dyn<heap> Trait` type; borrowing a `dyn<heap> Trait` normalizes directly to `&dyn Trait` / `&!dyn Trait` (mirroring `&c` of `fun<heap>` → `&fun`).
- **Generic interoperability (explicitly rejected in Stages 1–3):** A trait object does **not** satisfy generic bounds `[C: Trait]` (e.g., `fun count[C: Len](c: &C)` cannot be called with `&dyn Len`), because bare `dyn Trait` is not an instantiable value type `C`. Dynamic dispatch uses `Trait.op(...)` directly.

### 2.3 Coercions and Construction

#### Borrowed trait objects (zero allocation, infallible)

Coercion occurs at any typed site (annotation, struct field, argument, return, assignment):

| Source | Target | Stage | Conditions |
| --- | --- | --- | --- |
| `&T` | `&dyn Trait` | 1 | `T` is **sized** (excludes `Slice[E]`, `str`); `T` implements `Trait`; `Trait` is dyn-compatible; `T` satisfies §4.2 coercion restrictions (`!contains_guard(T)`, no opaque effect carriers) |
| `&!T` | `&dyn Trait` | 1 | Same as above (weakening `&!T` → `&T` → `&dyn Trait`) |
| `&!T` | `&!dyn Trait` | 2 | Same as above |
| `&!dyn Trait` | `&dyn Trait` | 2 | Always valid |
| `&x` (`x: dyn<heap> Trait`) | `&dyn Trait` | 3 | Always valid (borrows heap object, tied to `x`'s region) |
| `&!x` (`x: dyn<heap> Trait`) | `&!dyn Trait` | 3 | Always valid (mutably borrows heap object, tied to `x`'s region) |

- **Why unsized concrete receivers (`Slice[E]`, `str`) are excluded:** `&Slice[E]` is a 16-byte `{ ptr, len }` descriptor (`mir.tin:488–490`, `properties.tin:80–82`). Erasing `&Slice[E]` into a 16-byte `{ data, vtable }` fat pointer has nowhere to store `len` without either pointing at a frame-local descriptor (unsound on return) or heap-allocating (violating zero-allocation `&dyn`). Concrete sized types — including `VecBuffer[E]` — work directly with **no** automatic fallback from `&buf` to `Slice[E]`. Users who need dynamic dispatch over a slice can wrap it in a sized struct.
- **`&dyn Trait` / `&!dyn Trait` do not require `T: DropSafe`:** The caller retains concrete ownership of `T` and remains responsible for its cleanup.

#### Heap-owned trait objects (Stage 3, explicit allocation, `! AllocErr`)

Mirroring `std:closure`'s `closure.heap(f)`, `std:dyn` provides compiler-intrinsic-backed boxing:

```tin
import dyn "std:dyn"

store: dyn<heap> OrderStore = dyn.heap[OrderStore](pg_orders)?;
```

- **Intrinsic form:** `dyn.heap[Trait](value)` takes a `TraitRef` type argument (`TypeKind.TraitRef`, like `meta.implements[T, Trait]()`) and a value expression of concrete sized type `T`. Stage 3 requires explicit `[Trait]` (type-directed omission is deferred to Stage 5).
- **Requirements on `T` (all four required in Stage 3):**
  1. `T` is sized, implements `Trait`, and `Trait` is dyn-compatible.
  2. `T: DropSafe` (`E0529` if `T` is a manual-drop linear type without `Drop`).
  3. **`is_sendable(T)`** (`compiler/src/check/properties.tin:616–660`): structurally excludes `Ref`, `MutRef`, `SliceU8`, `MutSlice`, `Any`, `Scope`/`Workers`, `Scoped`/`Task`, and `Guard` (recursively through aggregates and synchronization elements).
  4. **No opaque effect carriers (`FunRef`, `FunHeap`, `Any`, nested `dyn`) and no non-static storage dependencies at boxing** (interprocedurally checked; e.g. rejects arena-backed `VecBuffer[T]<scratch>` and closures).
- **Always fallible (`! AllocErr`):** Even when `sizeof(T) == 0` (zero-sized types use a non-null aligned sentinel `alignof(T)` and perform no `tf_alloc`), `dyn.heap[Trait](val)` always has return type `dyn<heap> Trait ! AllocErr` so adding fields to `T` never breaks call sites.
- **Exact ownership & failure transition matrix** (following [MEMORY.md:76–80,112–118](MEMORY.md#consuming-destruction)):

| Path | Required behavior |
| --- | --- |
| Evaluating `val` fails / unwinds | Standard expression cleanup applies; `dyn.heap` never runs |
| `tf_alloc` fails (`AllocErr`) | Pending `val: T` is consumed and cleaned up **exactly once** (running `Drop.drop` if linear, or consuming no-op if `Copy`/non-linear); returns `AllocErr` |
| Pending `T` cleanup panics during OOM | Propagate panic; never return `AllocErr` |
| `tf_alloc` succeeds | Ownership transfers into heap block; caller's pending obligation ends |
| Later field in enclosing struct literal fails | Already-initialized `dyn<heap>` fields are dropped exactly once in reverse order |
| Replacement evaluation fails (`s.store = dyn.heap[...](...)?`) | Old `dyn<heap>` remains intact |
| Old box's destructor panics during replacement | New `dyn<heap>` remains installed |

---

## 3. Dyn-Compatibility (Object Safety)

Dyn-compatibility is checked **when a trait is used in a `dyn` type** (never at trait declaration, so existing traits like `Iter`, `Push`, `Eq`, `Hash`, `Drop` are unaffected).

A trait `Trait` is dyn-compatible iff every item in its body satisfies:

1. **No associated types (Stages 1–4):** `Trait` declares zero `type Assoc;` items. (Deferred to Stage 5.)
2. **Receiver by position and type (not parameter name):** Every `fun` in `Trait` has at least one parameter, and **parameter 0** has type `&Self` (Stage 1) or `&!Self` (Stage 2+). The parameter's identifier (`self`, `c`, `it`, `v`) is irrelevant.
   - Static/associated functions (no `&Self`/`&!Self` at position 0) and by-value `Self` receivers make `Trait` not dyn-compatible.
3. **No `Self` elsewhere:** `Self` does not appear in parameters `1..` or in the return type (including nested inside structs, slices, optionals, results, or function types).
4. **No `where` clauses, `proven`, or static-element parameter tags:** Rejected with `E0427`, matching indirect-call restrictions ([LANGUAGE.md#closures](LANGUAGE.md#closures)).
5. **No opaque effect carriers in signatures (Stages 1–3):** Method parameters `1..` and return types — including transitively inside optionals, results, structs, arrays, containers, and synchronization elements — may not contain `FunRef`, `FunHeap`, `Any`, or nested `dyn` types until Stage 4 introduces full conservative effect propagation.
6. **Built-in protocol traits excluded:** `Drop`, `Nullable`, `NullableRef`, and `Copy` are not dyn-compatible.

### Return-Type & Storage Contract Rules

Because `check_impl_fun_sig` (`compiler/src/check/lower.tin:1991–2012`) currently compares only `TypeId`s (`mir.same_type`) and does **not** verify `FunSig` storage/return-origin metadata (`storage`, `out_allows_heap`, `return_source`, `owner_return` in `check/state.tin:102–120`), and because trait-method syntax (`syntax/declarations.tin:270–300`) has no named storage binder (`fun prefix<src>`):

| Method return type | Allowed in Stage 1–3? | Notes |
| --- | --- | --- |
| Self-contained values (primitives, borrow-free structs/enums, optionals/results of those, independently owned `<heap>` types like `Order<heap>`, `VecBuffer[T]<heap>`, `String<heap>`) | **Yes** | No return-lifetime contract mismatch possible |
| Owned `<out>` (e.g. `VecBuffer[T]<out>`, `String<out>`) | **Stage 4** (or Stage 1+ *only after* full `<out>` contract verification) | Requires verifying `storage`, `out_allows_heap` (`check/lower.tin:2958`), matching backing throughout the returned aggregate, compatible nested element storage constraints, and allocation-scope selection through indirect dispatch (note: `owner_return` in `check/storage.tin:249–258` covers named-source returns, not `<out>`) |
| Borrowed returns (`&<static>T`, `&<p>T`, untagged `&T`, `&<out>Slice[T]`) | **Stage 4** (rejected in Stages 1–3) | Requires full impl-to-trait `FunSig` lifetime/storage contract checking + trait named-scope parser support + `E0438` heap-scope checks |
| Mutable borrow `&!T` | **No** | Matches closure return restriction ([DECISIONS.md §10](DECISIONS.md#10-closures)) |

---

## 4. Soundness: Borrow Checking, Text Safety (`E0484`), Destructors, and Threads

Erasing `T` hides more than a method address: Tinfold's borrow checker relies on concrete structural capabilities, invalidation classes, UTF-8 text validity (`E0484`), destructor effects, and thread summaries. This section specifies every required invariant explicitly.

### 4.1 Region Tracking

- **`&dyn Trait` / `&!dyn Trait`:** Coercing `&x` (or `&!x`) copies `&x`'s full region set (`(x, 0)` plus every region held inside `x`) onto the trait-object slot. Standard return-escape (`E0418`), invalidation (`E0419`), and store-escape (`E0420`) checks apply unchanged.
- **`dyn<heap> Trait` (Stage 3) — Persistent Self-Containment Invariant:** Because Stage 3 requires `is_sendable(T)` and zero non-static storage dependencies at boxing, a `dyn<heap> Trait` slot starts self-contained (empty region set, no external borrows). **This self-containment must remain invariant throughout the object's lifetime:**
  - Every operation capable of replacing or extending storage reachable through a Stage 3 owned trait object must preserve its self-contained backing contract (`borrow/summary/replacements.tin:107–153, 340–353`).
  - Reject calls that may introduce non-static dependencies (such as inserting an arena-backed `VecBuffer[u8]` into a `VecBuffer[VecBuffer[u8]]` or a `Mutex`-backed field, cf. `diag_names_mutex_child_arena.tin`), including through mutable dispatch, synchronized interior mutation, nested containers, or intermediate helpers.
  - Borrowing an owned `dyn<heap> Trait` as `&dyn Trait` or `&!dyn Trait` must retain sufficient backing information to enforce this invariant.
  - Stage 4 relaxes self-containment for borrowed implementation state only alongside explicit unknown-owned-depth tracking (`borrow/rowset.tin:245–267`, saturating at depth 15) and interprocedural sendability enforcement across `MutexNew` / worker returns (`borrow/escapes.tin:598–619`, `check/syncops.tin:49–58,456–460`).
- **Arenas (`E0436`):** `dyn<heap> Trait` is linear (`Drop`) and rejected in arenas (`E0436`). `&dyn Trait` / `&!dyn Trait` are non-linear borrows and follow standard arena outliving-borrow checks (`E0437`).

### 4.2 Opaque Effect Carriers & Thread-Affine Exclusion (Stages 1–3)

Concrete type `T` coerced to `&dyn Trait`, `&!dyn Trait`, or `dyn<heap> Trait` must satisfy:
1. **`!contains_guard(T)`** (`check/properties.tin:578–614`): transitively rejects `Guard`, `Scope`/`Workers`, `Scoped`/`Task` (`E0421`).
2. **No opaque effect carriers transitively inside `T`:** Reject `FunRef`, `FunHeap`, `Any` (which can wrap copyable `&fun` closures per [LANGUAGE.md:610–616](LANGUAGE.md#any), which `indirect_caps.tin:193–217` currently misses!), and nested `dyn` objects — transitively through structs, enums, optionals, results, arrays, containers, and synchronization elements. (Stage 4 lifts this once portable closure effect summaries replace the origin-recovery heuristic in `borrow/summary/held_closure.tin`.)

With (1) and (2) enforced, a `&Self` method on `&dyn Trait` cannot perform unsynchronized writes to external memory or race on unsynchronized captures across `with workers` (synchronization primitives prevent unsynchronized concurrent access, while backing-replacement and interprocedural effect checks in §4.1 and §4.3 enforce storage-lifetime and sendability contracts).

### 4.3 Full Indirect-Call Effect Model & Arg-0 Receiver Rule (`CallDyn`)

`CallDyn` must participate in **every** indirect-call safety analysis — not just depth-`≥1` buffer invalidation:

1. **CRITICAL: Do NOT skip argument 0.** In `borrow/summary/stores.tin:349–385`, `CallIndirect` skips argument 0 because arg 0 is the callable object. In `CallDyn`, **argument 0 is the receiver (`self`)** and must be analyzed as a real argument! Factor a shared call-effect helper for `CallIndirect` and `CallDyn` rather than duplicating or mis-indexing argument lists.
2. **Stage 1 (`&dyn Trait`, `&Self` receiver):**
   - Receiver (arg 0) is shared/read-only (no direct invalidation of `recv` and no direct stores through the shared receiver because opaque effect carriers are excluded per §4.2; synchronized interior mutation is covered by §4.1 and §4.3 item 5).
   - Non-receiver writable arguments (`&!U`, `&!VecBuffer[U]`, `&!Slice[U]`, etc.) receive the **full** `borrow/summary/stores.tin:204–250` indirect-call effects: ordinary invalidation, element invalidation, optional-payload invalidation, held-parameter invalidation, writes, and cross-argument stores (`E0419`, `E0420`, `E0437`).
3. **Stage 2 (`&!dyn Trait`, `&!Self` receiver):**
   - Receiver (arg 0) receives the **full** writable indirect-call effect set from `summary/stores.tin:204–250`: ordinary invalidation, element invalidation, **optional-payload invalidation** (e.g. `clear(&!holder)` invalidating a live `entry_ref(&holder.cell)`), **held-reference invalidation** (e.g. growing a `&!VecBuffer` stored inside `holder`), writes, and stores of borrowed arguments into `recv`.
   - Rejects overlapping mutable aliasing of the receiver with another writable argument where required by existing indirect-call aliasing checks.
4. **UTF-8 text safety (`E0484`, ALL stages):**
   - `CallDyn` MUST participate in `borrow/summary/text.tin:124–138, 296–322` (matching `diag_names_text_indirect_alias.tin`).
   - Specifically: if any argument (including the receiver `self`, whether `&dyn` or `&!dyn`) may supply a live `&str` or byte view while another writable argument (or `&!dyn` receiver) may write overlapping bytes, reject with `E0484`.
5. **Interprocedural send, spawn, and backing-replacement effects (ALL stages, independent of `addr_taken`):**
   - Because `vtable_target` functions are intentionally excluded from `addr_taken` (§5.3), existing `addr_taken`-based discovery in `borrow/summary/spawns.tin:42–64` and `borrow/escapes.tin:50–57` does **not** see vtable methods.
   - For each `CallDyn`, the compiler conservatively combines the effects of **every reachable implementation of the selected nominal trait method**, discovered through vtable descriptors independently of `addr_taken`. This covers send masks (`borrow/summary/send.tin:306–338`), worker-argument effects, shared and concurrent spawn effects, writes, invalidations, stores, backing replacements (`borrow/summary/replacements.tin:107–153`), and thread-arena dependencies.
   - Combined effects propagate through intermediate callers to a fixed point. Any unrepresentable effect (for example, a relevant argument index exceeding the representable effect-mask width in `borrow/summary/send.tin:7–10`) fails conservatively.

### 4.4 Destructor Effects (`DynDrop`, Stage 3)

- Because Stage 3 restricts `dyn<heap> Trait` to structurally borrow-free, self-contained `T` (`is_sendable(T)`, no opaque effect carriers), dropping a `dyn<heap> Trait` cannot invalidate external borrows, write under external live text, or invoke captured closures.
- Even so, `dyn<heap> Trait` cleanup lowers through a synthesized destructor target registered via the compiler's normal cleanup machinery (`check/lower.tin:1633–1681`, `check/ownership.tin:55–80`) so moves, drop flags, partial struct initialization, replacement, and unwind cleanup stay unified.

### 4.5 Concurrency & Sendability (`E0421`, `E0422`)

| Type | `contains_guard` | `is_sendable` (structural) | Scoped `with workers` lending |
| --- | --- | --- | --- |
| `&dyn Trait` (Stage 1) | `false` (enforced at coercion) | `false` (in `is_nonsendable_kind`) | **Allowed** as shared loan across all workers if underlying regions outlive the `with workers` block |
| `&!dyn Trait` (Stage 2) | `false` (enforced at coercion) | `false` (in `is_nonsendable_kind`) | **Allowed** as exclusive loan (at most one worker) |
| `dyn<heap> Trait` (Stage 3) | `false` (enforced at `dyn.heap`) | **`true`** (structurally enforced at `dyn.heap`!) | **Allowed** as shared `&dyn Trait` across all workers, or moved into a worker / `Channel` / `Mutex` |

---

## 5. Runtime Representation, LLVM ABI, CGU Reachability, and Interpreter

Designed to satisfy [DECISIONS.md §13](DECISIONS.md#13-what-every-solution-optimizes-for) and byte-identical macOS arm64 / Linux x64 LLVM IR.

### 5.1 Fat Pointer Layout (16 Bytes)

All three types (`&dyn Trait`, `&!dyn Trait`, `dyn<heap> Trait`) have the same 16-byte, 8-byte-aligned layout:

```text
offset 0: data   : ptr   // pointer to concrete sized T (non-null; alignof(T) sentinel if sizeof(T) == 0)
offset 8: vtable : ptr   // pointer to static const vtable for (T, Trait) (always non-null)
```

In Stages 1–4, `?&dyn Trait`, `?&!dyn Trait`, and `?dyn<heap> Trait` use the standard optional layout (null-vtable niche optimization is deferred to Stage 5; interpreter vtable IDs are **1-based** from Stage 1 so `0` remains reserved for a future niche).

### 5.2 Minimal Static Vtable Layout

Because Tinfold's runtime allocator (`runtime/tinfold-rt.c:1500–1522`) is `void *tf_alloc(u64 bytes)` and `u8 tf_free(void *ptr)` (the allocator already records allocation size in its own metadata), vtables do **not** store redundant `size` or `align` words:

```text
Stage 1–2 (borrowed-only vtable):
  offset 0 + 8*i : ptr @f<impl_method_i>   // ordered by TRAIT declaration order (not impl block order!)

Stage 3+ (with dyn<heap>):
  offset 0       : ptr @dyn_destroy_free.<T>   // null if borrowed-only (T not DropSafe); else per-T glue
  offset 8 + 8*i : ptr @f<impl_method_i>       // ordered by TRAIT declaration order
```

- **Method order:** Slot index `i` is always the method's index in the **`TraitDecl`**, never its order in `ImplDecl` (`check/lower.tin:2035–2067`).
- **Per-type `@dyn_destroy_free.<T>(ptr %tls, ptr %data, ptr %scope)` (Stage 3):** Knows concrete `T`'s size and destructor statically. If `T` is non-linear: calls `tf_free(%data)` if `sizeof(T) > 0`, else no-op. If `T` is linear with `Drop`: registers unwind cleanup to call `tf_free(%data)` (if `sizeof(T) > 0`) **before** invoking `Drop.drop`, then calls `tf_free(%data)` on normal return.
  - **Exact unwind contract:** Normal destructor completion frees the box. A first panic originating inside `Drop.drop` runs the unwind cleanup edge and frees the box before propagating the panic. A double panic during existing unwinding terminates the process per `runtime/tinfold-rt.c:2911,2945` and `compiler/src/interp/unwind.tin:99–103`.

### 5.3 Zero-Thunk LLVM Calling Convention (`MirFun.vtable_target`)

Actual Tinfold LLVM calls start with `ptr %tls` (`compiler/src/llvm/calls.tin:148–171`):

```llvm
; Direct call to impl method and CallDyn through vtable share the IDENTICAL ABI:
call <ret_ty> %fn_ptr(ptr %tls, ptr %data, <args...>, ptr %scope [, ptr %ret_ptr])
```

- Because parameter 0 is `&Self`/`&!Self` (`ptr`) and all other parameters/returns are `Self`-free, **no method wrapper thunks are needed**: vtable slots point directly to the monomorphized `@f<impl_method>`.
- **Separate `MirFun.vtable_target: bool` flag (do NOT reuse `addr_taken`):**
  - `addr_taken` in `llvm/calls.tin:73,145` and `mir/specialize.tin:34–50` BOTH suppresses direct-tagged-result splitting AND injects a hidden `ptr %env` parameter + registers the function for closure specialization.
  - `vtable_target` suppresses direct-tagged-result splitting (so `CallDyn` and static calls to `@f<impl_method>` agree on the plain ABI in both debug and release builds), **without** adding `%env` and **without** entering closure specialization.

### 5.4 Reachability, Cross-CGU Linkage, and Compiler Subsystems

- **Reachability & pruning (`compiler/src/mir/reachable.tin:168`):** Add reachability edges `DynMake`/`DynHeap` → `vtable_id` → every referenced impl method + `@dyn_destroy_free.<T>`, and remap function indices inside vtable descriptors when functions are compacted.
- **Cross-CGU emission (`compiler/src/llvm/cgu.tin:295–322`):** Emit vtables with deterministic identity/order (sorted by canonical `(trait_id, concrete_type_id)` independent of discovery order) and add cross-CGU `declare` / linkage handling for vtable targets so methods referenced *only* by a vtable survive pruning and link cleanly across CGUs.
- **MIR subsystems requiring `CallDyn` handling:** `borrow/escapes.tin:598`, `borrow/summary/spawns.tin:42–64`, `borrow/summary/stores.tin:349–385` (arg-0 receiver!), `borrow/summary/text.tin:133–138`, `mir/optimize.tin:54–63`, `llvm/param_alias.tin:79`, `llvm/panic.tin:332`, `llvm/initialization.tin:180,441`.

### 5.5 Interpreter, C11 Seed, Comptime, and Tooling

- **Interpreter (`compiler/src/interp/`):** Full support in every stage (no new entries in `interpreter-gaps.txt`). Update both `interp/loop.tin:112–130,341–368` (vtable lookup, 1-based vtable IDs, arg copying without skipping arg 0, wide returns, stack accounting, heap allocation/OOM, worker execution) and `interp/unwind.tin:75–82` (panic callee recovery and unwind cleanup for `dyn<heap>`).
- **C11 Seed (`bootstrap/`):** **Unchanged** ([DECISIONS.md §1](DECISIONS.md#1-seed-expressive-and-trusting-the-tinfold-compiler-complete-and-checking)).
- **Comptime (`docs/COMPTIME.md`):** `std:meta` `publish_value` rejects all `dyn` types (`E0714`).
- **Tooling ([DECISIONS.md §11](DECISIONS.md#11-comptime-const-generics-and-reflection)):** Update `compiler/src/format/`, `compiler/src/lint/`, `compiler/src/ide/`, `tools/tree-sitter-tinfold/`, and `tools/zed/` in the same stage as syntax support.

---

## 6. Idiomatic Tinfold Usage (Sacred Parlor Example)

### Stage 1 (`&dyn Trait` — zero allocation, concrete handlers, works with `libs/web`)

```tin
import web "web:web"

pub type OrderStore trait {
    fun find(s: &Self, id: u64) -> ?Order<heap> ! StoreErr;
    fun save(s: &Self, order: &Order<heap>) -> void ! StoreErr;
}

pub type StorefrontStore trait {
    fun catalog(s: &Self) -> VecBuffer[Item]<heap> ! StoreErr;
}

// Concrete, non-generic application state (0 heap allocations for trait objects).
pub type AppState struct {
    orders: &dyn OrderStore;
    storefront: &dyn StorefrontStore;
}

// 100% concrete handler — zero generic parameters.
pub fun get_order(req: &web.Req[AppState], res: web.Res) -> void ! web.WebErr {
    id := parse_id(web.param_raw(req.raw, "id")?)?;
    order := OrderStore.find(req.state.orders, id) or (_e) {
        return web.fail(res, web.WebErr.Internal, "store error");
    };
    if o := &order {
        return web.ok_json(res, o);
    }
    return web.fail(res, web.WebErr.NotFound, "order not found");
}

// Production main owns concrete adapters and lends &dyn into AppState.
fun main() {
    orders := PgOrderStore.connect(&cfg.db)!;
    storefront := PgStorefrontStore.connect(&cfg.db)!;
    state := AppState { orders = &orders, storefront = &storefront };
    serve_app(&state, &cfg)!;
}

// Unit test swaps in a test-local fake with zero changes to production code.
fun test_get_order() {
    orders := FakeOrderStore.with_order(sample_order());
    storefront := FakeStorefrontStore.empty();
    state := AppState { orders = &orders, storefront = &storefront };
    // web.routes(&state, &cfg) -> dispatch request to get_order
}
```

### Stage 3 (`dyn<heap> Trait` — self-contained factory-returnable `AppState` & collections)

```tin
import dyn "std:dyn"

pub type AppState struct {
    orders: dyn<heap> OrderStore;
    storefront: dyn<heap> StorefrontStore;
}

pub fun build_prod_state(cfg: &Config) -> AppState ! AppErr {
    pg_orders := PgOrderStore.connect(&cfg.db)?;
    pg_front := PgStorefrontStore.connect(&cfg.db)?;
    return AppState {
        orders = dyn.heap[OrderStore](pg_orders) or (_e) { return AppErr.OutOfMemory; },
        storefront = dyn.heap[StorefrontStore](pg_front) or (_e) { return AppErr.OutOfMemory; },
    };
}
```

---

## 7. Phased Rollout & Required Adversarial Eval Matrix

### Stages

| Stage | Scope |
| --- | --- |
| **1** | `&dyn Trait` (shared borrowed dynamic dispatch): contextual `dyn`, sized receivers, `&Self` methods, self-contained results, no opaque effect carriers or guards (transitively in `T` and signatures), full indirect-call + interprocedural send/spawn/replacement + `E0484` text safety, `vtable_target` ABI, reachability/CGU, interpreter, tooling. |
| **2** | `&!dyn Trait` (mutable borrowed dynamic dispatch): `&!Self` methods, full receiver invalidation (ordinary, element, optional payload, held refs, projections, writes, stores, mutable aliasing), `&!dyn` → `&dyn` weakening. |
| **3** | `dyn<heap> Trait` (`std:dyn` `dyn.heap[Trait]`): `DropSafe` + `is_sendable` + no non-static deps, unwind-safe `@dyn_destroy_free.<T>`, exact OOM/partial-init/replacement cleanup, `&x`/`&!x` borrowing to `&dyn`/`&!dyn`. |
| **4** | Borrowed implementation state in `dyn<heap>`, tagged/borrowed dynamic returns (with full impl-to-trait `FunSig` storage/lifetime contract checks & trait named-scope parser), closure-containing adapters & method callbacks (once portable closure effect summaries land). |
| **5** | Associated-type bindings, optional null-vtable niche optimization (16-byte `?&dyn` / `?dyn<heap>`), `dyn.heap` type-argument inference, and MIR devirtualization. |

### Required Adversarial Evals (`evals/mainline/dyn/`)

Every stage must ship positive, negative, and blessed `diag_*` evals passing `scripts/diagnostics-coverage.sh`, verified across native debug, release, release-small, and interpreter:

| Stage | Adversarial case | Expected |
| --- | --- | --- |
| 1 | Return erased `&Slice[u8]` (`&dyn Len`) | Rejected (unsized receiver) |
| 1 | Coerce `&buf` (`VecBuffer`) where only `Slice` implements `Trait` | Rejected (no automatic slice fallback) |
| 1 | Concrete `T` contains `Any` wrapping a `&fun` closure | Rejected (opaque effect carrier) |
| 1 | Concrete `T` transitively contains `Guard`, `Workers`, or `Task` | Rejected (`E0421`) |
| 1 | `&dyn` receiver supplies text overlapping a writable `&!Slice[u8]` argument | Rejected (`E0484`) |
| 1 | Two impls declare trait methods in opposite source orders | Correct dispatch (trait declaration order) |
| 1 | Concrete impl method called both statically and via `&dyn` (including tagged `Option`/`Result` return) | Identical ABI in debug & release |
| 1 | Impl method referenced *only* by a vtable across CGUs | Survives pruning & links cleanly |
| 1 | `AppState` with `&dyn` stores lent across `with workers` / `libs/web` | Passes under multi-threaded load |
| 1 | Dynamic method sends an arena-backed argument into a channel (direct, through 2 intermediate helpers, or when only 1 of 2 reachable impls sends) | Rejected (`E0421`) |
| 1 | Dynamic method lends overlapping writable arguments to workers | Rejected (`E0422`) |
| 1 | Relevant argument exceeds representable effect-mask width (`summary/send.tin:7–10`) | Conservative rejection |
| 2 | Mutable `&!dyn` method clears a borrowed optional payload (`entry_ref`) | Rejected (`E0419`) |
| 2 | Mutable `&!dyn` method grows a `&!VecBuffer` held inside receiver | Rejected (`E0419`) |
| 2 | Mutable `&!dyn` receiver stores argument borrow into longer-lived state | Rejected (`E0420` / `E0437`) |
| 2 | Same receiver passed through overlapping mutable arguments | Rejected |
| 3 | `dyn.heap[Trait](val)` OOM with linear `val` | `val` dropped exactly once; returns `AllocErr` |
| 3 | Second `dyn.heap` field in `AppState` literal fails OOM | First `dyn<heap>` field dropped once |
| 3 | Replacement `s.orders = dyn.heap[...](...)?` where old destructor panics | New box remains installed |
| 3 | First panic inside erased `Drop.drop` | Outer heap block freed during unwind |
| 3 | Double panic during unwind inside erased `Drop.drop` | Process terminates per runtime contract |
| 3 | Empty (ZST) concrete struct in `dyn<heap>` and `?dyn<heap>` | Zero heap allocs; consistent layout & drop |
| 3 | Borrow-holding or arena-backed `T` passed to `dyn.heap` | Rejected (Stage 3 self-contained rule) |
| 3 | Mutable `&!dyn` insertion or shared `Mutex`-backed insertion of arena-backed buffer into `dyn<heap>`, followed by returning or sending the erased owner | Rejected (persistent self-containment invariant) |
| 4 | Trait promises `&<static>str`, impl returns receiver storage | Rejected (impl-to-trait contract check) |
| 4 | Two workers call a hidden writing closure inside `&dyn` | Rejected (`E0422`) |
| 4 | Destructor of borrowed `dyn<heap>` invalidates external live view | Rejected (`E0419`) |

---

## 8. Resolved Decisions

All three design decisions are locked:

1. **Stage 1 scope:** Ship shared borrowed `&dyn Trait` alone first (solving hexagonal `AppState` injection with zero allocations and a compact soundness surface), followed by Stage 2 (`&!dyn Trait`) and Stage 3 (`dyn<heap> Trait`).
2. **Owned `<out>` returns:** Deferred to Stage 4 until full impl-to-trait `<out>` contract verification (`storage`, `out_allows_heap`, aggregate backing, nested element storage, and indirect allocation-scope selection) has dedicated tests. Stage 1–3 store APIs use `<heap>` or value returns.
3. **Leading-dot trait paths after `dyn`:** Stage 1 requires local or imported trait paths (`&dyn OrderStore`, `&dyn ports.OrderStore`) and does not support root-qualified `&dyn .ports.OrderStore`, keeping `&dyn.X` syntactically unambiguous.
