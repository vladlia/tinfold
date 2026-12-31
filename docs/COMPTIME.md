# Tinfold comptime, const generics, and reflection

**Status:** designed (Stage 0 specification; implementation proceeds incrementally across Stages 1A–3B).

This document specifies compile-time evaluation (`comptime`), explicit static data publication, `comptime if` / `comptime for`, const generics (`[const N: usize]`), and `std:meta` type introspection. For `@[...]` lexeme literals and span-accurate compile-time diagnostics (`meta.error_at`, `meta.error`), see [Lexeme literals](LEXEME-LITERALS.md).

## 1. Design pillars

1. **One keyword (`comptime`), no `const fn` color, no `#` sigils.** Ordinary functions can be called at compile time through direct calls provided every executed operation—including implicit `Drop.drop` and `defer` cleanup—belongs to the comptime-allowed MIR subset (§4).
2. **Checked, pre-optimization MIR.** Comptime runs a deterministic MIR evaluator after type, ownership, and borrow checking, with explicit budgets on instruction count, call depth, scratch memory, and expansion/instantiation count (§5). Overflow, division by zero, cast range checks, bounds checks, masked shifts, and `@panic(...)` match runtime semantics and report compile-time diagnostics with a comptime call trace (§6).
3. **Explicit static data publication—never blanket `<out>` → `<static>` retagging.** Because an `<out>` value can embed borrows with independent storage identities, Stage 1A restricts comptime results to pointer-free scalars and aggregates. Stage 1B adds explicit publication (`meta.publish_slice`, `meta.publish_value`) for immutable static data and typed static-reference relocations, rejecting escaping `&!`, `Drop`/linear owners, non-static borrows, and callable objects.
4. **Public `std:meta` wrappers over `@internal` intrinsics.** Value queries (`meta.size_of`, `meta.align_of`, `meta.type_name`, `meta.type_info`, `meta.implements`, `meta.publish_slice`, `meta.publish_value`) live in `lib/std/meta.tin` (`enable @internals`) over `@meta_*` intrinsics, respecting `E0442`. Compiler-level structural forms (`comptime if`, `comptime for`, `@fields`, `@variants`, `@field`, `@field_mut`, `@variant`) are language forms specified below.
5. **Nominal, `priv`-safe, zero-`undefined` reflection.** `@fields[T]()` binds an opaque compiler-known field descriptor rather than a homogeneous runtime slice. `@field` and `@field_mut` lower to the exact same place as `value.field` and enforce `E0469` at the **lexical expansion site**. `FieldInfo` always exposes `is_priv` and never silently omits private fields.

### Deferred items

The following are intentionally out of scope for Stages 1A–3B and deferred until a concrete need arises:
- Indirect and closure calls inside `comptime` (`E0706`).
- Top-level `comptime { ... }` execution blocks.
- Per-type invariant blocks.
- `std.meta.TARGET` (deferred until cross-compilation targets exist).
- Non-`usize` const generic parameters (`bool`, `enum`).
- Algebraic const generic inference (e.g., inferring `N` from `[T; N + 1]`).

---

## 2. Grammar

Productions are annotated with the stage that introduces them.

```ebnf
(* Stage 1A: top-level constants, const expressions, array lengths, discriminants *)
const_decl       := ['pub'] 'const' IDENT ':' type '=' expr ';' ;
array_type       := '[' type ';' expr ']' ;
array_repeat     := '[' expr ';' expr ']' ;
enum_variant     := IDENT [':' type_ref] ['=' expr] ';'
                  | IDENT '{' struct_field+ '}' ('=' expr ';' | [';']) ;
comptime_expr    := 'comptime' unary_expr ;

(* Stage 2A: compile-time branching and statement-level unrolling *)
if_clause        := [IDENT ':='] expr ;
comptime_if      := 'comptime' 'if' if_clause (',' if_clause)* block
                    ['else' (comptime_if | block)] ;
comptime_for     := [LABEL ':'] 'comptime' 'for' [IDENT ','] IDENT 'in' expr block ;

(* Stage 2B: const generic parameters and arguments *)
generic_param    := IDENT [':' trait_bounds]
                  | 'const' IDENT ':' 'usize' ;
generic_arg      := type | expr ;

(* Stage 3A: read-only reflection forms *)
fields_seq       := '@fields' '[' type ']' '(' ')' ;
field_read       := '@field' '(' expr ',' IDENT ')' ;
type_proj        := IDENT '.' 'Type' ;

(* Stage 3B: mutable projection, struct-literal and match-arm generation *)
field_ref        := '@field_ref' '(' expr ',' IDENT ')' ;
field_mut        := '@field_mut' '(' expr ',' IDENT ')' ;
variants_seq     := '@variants' '[' type ']' '(' ')' ;
variant_ctor     := '@variant' '(' type ',' IDENT ')' ['(' expr ')'] ;
variant_pat      := '@variant' '(' IDENT ')' ['(' IDENT ')'] ;

struct_lit_item  := field_init
                  | 'comptime' 'for' [IDENT ','] IDENT 'in' expr '{' struct_lit_stmt* '}'
                  | 'comptime' 'if' expr '{' struct_lit_stmt* '}'
                    ['else' (struct_lit_if | '{' struct_lit_stmt* '}')] ;
struct_lit_stmt  := '@field' '(' IDENT ')' '=' expr ';'
                  | field_init ';'
                  | struct_lit_item ;

match_arm_item   := match_arm
                  | 'comptime' 'for' [IDENT ','] IDENT 'in' expr '{' match_arm_item* '}'
                  | 'comptime' 'if' expr '{' match_arm_item* '}'
                    ['else' (match_arm_if | '{' match_arm_item* '}')] ;
```

### Precedence and disambiguation

- `comptime` is a reserved keyword.
- `comptime if` and `comptime for` are recognized by two-token lookahead (`comptime` followed by `if` or `for`).
- `comptime_expr` parses at prefix/unary precedence: `comptime f(1) + x` parses as `(comptime f(1)) + x`. Wrap compound expressions in parentheses: `comptime (a + b)`.
- Inside generic argument lists `[...]`, each position is parsed according to the corresponding parameter's kind (`type` vs `const usize`).
- Syntax tooling (`compiler/src/format/`, `compiler/src/lint/`, `compiler/src/ide/`, `tools/tree-sitter-tinfold/`, `tools/zed/`) ships in the same stage that introduces each syntax form.

---

## 3. Staged semantics

### Stage 1A — Pure scalar & pointer-free aggregate comptime

- **Demand-driven cached queries:** Top-level `const` declarations, fixed array lengths (`[T; N]` and `[v; N]`), enum discriminants, `comptime expr`, and `meta.size_of[T]()` / `meta.align_of[T]()` share a cached declaration query table in `compiler/src/check/`.
- **Out-of-order dependencies & cycle detection:** Queries resolve dependencies across modules in any declaration order. Each query transitions `Uncomputed → InProgress → Ready`. Re-entering an `InProgress` query reports a cycle with its dependency trace:
  - Constant-to-constant cycle (`const A = B + 1; const B = A + 1;`) → `E0701`.
  - Layout-to-constant cycle (`const N = meta.size_of[A](); type A struct { buf: [u8; N]; }`) → `E0702`.
- **Unused constants are checked:** Every top-level `const` in every loaded module is type-checked and evaluated even if never referenced by `main`.
- **Array repeat `[v; 0]`:** Evaluating `[v; expr]` evaluates `expr` at compile time to `usize`. When `expr == 0`, the existing runtime evaluation semantics of `v` are preserved.
- **Enum discriminants:** Computed `const` discriminants must fit the enum's integer representation (`E0512` / `E0711`) and be unique (`E0320`).
- **Comptime boundary (Stage 1A):**
  - **Inputs** may include literals (including string/byte literals `&<static>Slice[u8]`), other `const` values, and comptime-known locals (such as `comptime for` bindings). Referencing a runtime local or parameter inside `comptime` reports `E0710`.
  - **Scratch execution** may allocate inside local arenas (`with arena`) or temporary `VecBuffer`s, provided all linear/owning values are dropped before the comptime expression returns.
  - **Results** in Stage 1A must be pointer-free scalars or pointer-free aggregates (primitives, enums, error codes, tuples, fixed arrays, structs, optionals, and results containing no borrows, no linear/`Drop` owners, and no callables). Returning a linear/`Drop` value reports `E0712`.
- **Direct calls only:** Indirect calls through function pointers or closures report `E0706`.

### Stage 1B — Explicit static data publication & relocations

- [Comptime map literals](LANGUAGE.md#map-literals) publish the two backing buffers and a shared static map descriptor. The compiler's generated lookup tables use the same builder, `std.map.from_static_entries[K, V]`, on a compile-time slice of `MapEntry[K, V]`. Ordinary owners still cannot cross the boundary.
- `meta.publish_slice[T](s: &Slice[T]) -> &<static>Slice[T]` and `meta.publish_value[T](v: &T) -> &<static>T` may be called only during comptime evaluation (`E0710` if called at runtime).
- Publication copies the live bytes from evaluator storage into immutable program static data (`compiler/src/llvm/data.tin`) with deterministic target alignment and zeroed struct/enum padding bytes.
- **Typed relocations:** Published elements or structs may contain `&<static>Slice[U]` or `&<static>U` references (either string literals or previously published static data). The backend emits deterministic typed pointer relocations; the Rust seed provides matching static-data support for `selfhost.sh`.
- **Rejected publications:**
  - Any mutable reference (`&!T`, `&!Slice[T]`) at top level or nested inside an aggregate → `E0713`.
  - Any non-static borrow (pointing into an evaluator frame slot, local arena, or temporary buffer not itself published) → `E0714`.
  - Any linear or `Drop`-owning value → `E0712`.
  - Any callable object (`fun`, `&fun`, `fun<heap>`) → `E0715`.
- Published slices and references carry `<static>` provenance, so they satisfy `proven(src outlives out)` and report `Storage.Static` in `std:inspect`.

### Stage 2A — `comptime if` and `comptime for`

- **`comptime if cond { ... } else { ... }`:**
  - `cond` is evaluated at compile time; it must be comptime-known (`E0710`) and have type `bool` (`E0501`).
  - The untaken branch is parsed (syntax errors are still diagnosed) but is **not** name-resolved, type-checked, borrow-checked, or lowered.
  - The taken branch is checked and lowered in the enclosing lexical scope and may freely read and mutate runtime locals.
  - Usable in both statement and expression positions (an expression-position `comptime if` without `else` has type `void` when the branch is untaken, matching `if`).
- **`comptime for [i,] x in seq { ... }`:**
  - `seq` must be a comptime-known range (`a..b`, `a..=b`) or a comptime-known/static slice (`E0710`).
  - The compiler unrolls the body once per element, binding `x` (and optional `usize` index `i`) as comptime-known constants for that iteration.
  - Unrolling is capped by the expansion budget (§5, `E0705`).
  - **Control flow inside unrolled `comptime for`:**
    - Each unrolled iteration runs in its own lexical block (so iteration-local `defer`s and `Drop`s run at the end of that iteration).
    - `continue` (unlabeled, or targeting a label on the `comptime for`) runs the current iteration's cleanup and jumps to the start of the next unrolled iteration (or exits the `comptime for` on the last iteration).
    - `break` (unlabeled, or targeting a label on the `comptime for`) runs the current iteration's cleanup and jumps to the end of the unrolled `comptime for`.
    - Labeled `break 'outer` / `continue 'outer` targets the named enclosing loop (runtime `for` or outer `comptime for`), cleaning up all intermediate scopes.
    - `?` and `return` exit the enclosing function normally, running all pending defers and destructors.

### Stage 2B — Const generics (`[const N: usize]`)

- `fun`, `type` (`struct` and `enum`), and `impl` declarations may mix type parameters and `const N: usize` parameters in `[...]`.
- **Canonicalization:** Every const generic argument is evaluated to a canonical `usize` value before monomorphization keying. `f[2 + 2]` and `f[4]` produce a single monomorphic instance.
- **Exact inference:** Call sites may infer `N` from exact `[T; N]` argument types (e.g., `fun sum[const N: usize](a: &[usize; N]) -> usize`). Algebraic expressions such as `[T; N + 1]` are not inverted for inference.
- **Bounds & errors:**
  - Non-comptime const generic argument → `E0710`.
  - Mismatched array/const-generic types (e.g. `[usize; 3]` vs `[usize; 4]`) → `E0501`.
  - Recursive instantiation expansion cap (e.g., `f[N + 1]`) → `E0716`.
  - Layout size overflow (e.g., `[u64; 1 << 62]`) → `E0717`.
- **Coherence:** Remains one `impl` per `(Trait, TargetHead)` (`E0309`). Distinct impls for `RingBuf[T, 4]` and `RingBuf[T, 8]` are rejected as duplicate impls.

### Stage 3A — Read-only type introspection (`std:meta`)

- `meta.type_id[T]()`, `meta.type_name[T]()`, `meta.type_info[T]()`, `meta.type_info_by_id(id)`, and `meta.implements[T, Trait]()` are evaluated at compile time (see §7 for exact signatures and schema).
- **`@fields[T]()`:** Valid only as the sequence expression of a `comptime for`. Requires `T` to be a `struct` (`E0718`). Yields one **opaque field descriptor** `f` per field in declaration order.
- **Descriptor properties (all comptime-known):**
  - `f.name: &<static>Slice[u8]`
  - `f.offset: usize`
  - `f.index: usize`
  - `f.is_priv: bool`
  - `f.Type` — compile-time type projection usable in type position (e.g. `meta.size_of[f.Type]()`, `fmt_val[f.Type](...)`). Using `f.Type` as a runtime value reports `E0721`.
- **Non-escaping descriptors:** An opaque field or variant descriptor cannot be assigned to a local, stored in an aggregate, passed to a function, or returned (`E0719`).
- **Read-only projection `@field(val, f)`:**
  - `val` may have type `T`, `&T`, or `&!T`, where `T` is the struct `f` came from (`E0720` if `f` belongs to a different struct).
  - Lowers to the exact same place as `val.<field_name>`, preserving borrow regions and ownership checks.
  - **Privacy (`E0469`):** Checked at the **lexical expansion site** where `@field(val, f)` is written, not at the caller that passed `T` to a generic function. A generic helper in `std:fmt` inspecting a `priv` field must guard with `comptime if f.is_priv` (formatting `<private>` without calling `@field`) or dispatch to a trait impl via `meta.implements[T, Trait]()`.

### Stage 3B — Mutable projection, generated initializers & match arms

- **Shared projection `@field_ref(val, f)`:**
  - First argument must be a reference `&T` or `&!T` to the struct `f` belongs to (`E0720` on mismatch).
  - Lowers to `&val.<field_name>` without copying or moving the field, allowing reflection over non-`Copy` fields such as `VecBuffer` and `Map`, while enforcing `E0469` at the lexical expansion site.
- **Mutable projection `@field_mut(&!val, f)`:**
  - First argument must be a mutable reference `&!T` to the struct `f` belongs to (`E0720` on mismatch, `E0504` on shared `&T`).
  - Lowers to `&!val.<field_name>`, enforcing `E0469` at the lexical expansion site and full borrow/invalidation checks (`E0419`).
- **Struct literal `comptime for`:**
  ```tin
  T {
      comptime for i, f in @fields[T]() {
          @field(f) = make_field[f.Type](i)?;
      }
  }
  ```
  - Expanded into an ordered list of concrete field initializers **before** `lower_struct_init`.
  - Consequently, `E0469` (private field construction), `E0506` (missing field), `E0507` (duplicate field), automatic drop registration on early `?`, and `E0462` (pending manual-drop linear value on early exit) behave identically to handwritten struct literals.
- **Match arm `comptime for` and `@variants[T]()`:**
  - `@variants[T]()` is valid only as the sequence expression of `comptime for` and requires `T` to be an `enum` or `error` (`E0722`).
  - Descriptor properties: `v.name: &<static>Slice[u8]`, `v.index: usize`, `v.tag: usize`, `v.has_payload: bool`, `v.is_struct: bool`, and `v.Payload` (type projection valid only when `v.has_payload` is true, e.g., inside `comptime if v.has_payload`).
  - Inside `match scrutinee { ... }`, `comptime for v in @variants[T]() { ... }` and `comptime if` expand into concrete match arms **before** `E0508` (exhaustiveness), `E0509` (duplicate arm), and `E0516` (linear payload binding) checks.
  - `@variant(v)` / `@variant(v)(payload)` matches the variant in a `match` arm.
  - `@variant(T, v)` / `@variant(T, v)(payload)` constructs the variant as an expression.

---

### Feature-selected declarations

The compiler reading a module selects function declarations by capability before registering symbols. Both arms can define the same names. A missing capability selects the optional fallback.

```tin
comptime if @has_feature("nested_field_assignment") {
    fun update(state: &!State) {
        state.inner.value = 7;
    }
} else {
    fun update(state: &!State) {
        inner := state.inner;
        inner.value = 7;
        state.inner = inner;
    }
}
```

The C11 seed skips balanced tokens in inactive arms. Keep directives tokenizable there. Register capabilities in `bootstrap/src/tables.c` and `compiler/src/tables.tin` independently when each implementation supports them. See [feature selection](LANGUAGE.md) for the current set.

### Inspecting and splicing expressions

An `@ast` function specializes at each direct call. Inside its comptime branches, `ast.of` accepts a parameter declared with `@ast`. For a literal closure it exposes syntax and parameter bindings. For a dynamic callable it returns `none`, allowing an ordinary runtime fallback. The caller evaluates ordinary and materialized arguments in source order. Using the same argument as a runtime value and splicing from it in the selected path normally raises E0731.

A literal closure passed as the final borrowed `@ast` parameter can also supply copied operands for generated tests. The expansion may splice integer and boolean literals, negative integer literals, `Copy` variables, and their `Copy` field projections. The full caller expression and any calls or binary operations must stay in the materialized closure. The final position ensures no later argument can change the captured values before the compiler copies them. For example, `flow.where` can seek a captured bound and keep the caller’s closure to filter the resulting range.

```tin
import ast "std:meta/ast"

fun body(id: ast.ExprId) -> ?ast.ExprId {
    if ast.view(id) is Closure(cl) {
        return cl.expr_body;
    }
    return none;
}

@ast
fun test(@ast pred: &fun(usize) -> bool, x: usize) -> bool {
    comptime if id := ast.of(pred), e := body(id), b := ast.param_binding(id, 0) {
        return @splice(e, b -> x);
    } else {
        return pred(x);
    }
}
```

The binding on the left of `->` identifies a closure parameter. The target must be an in-scope local of the matching type. Handles live only in their expansion. The [library](../lib/std/meta/ast.tin) provides views, source spans, type queries, and constructors. [The indexed filter eval](../evals/mainline/ast/flow_where.tin) demonstrates inspecting the leading conjunct, normalizing an integer comparison, and preserving a full scan for an effectful prefix.

## 4. Comptime MIR operation allowlist

Comptime evaluates **checked, pre-optimization MIR** (`compiler/src/mir.tin`). Purity is checked dynamically on every **executed** instruction—including instructions reached through direct calls, implicit `Drop.drop` destructors, and `defer` blocks. Untaken branches containing disallowed operations are permitted.

| Category | `MirOp` variants | Comptime status |
| --- | --- | --- |
| Constants & copies | `StoreConst`, `StoreFloat`, `StoreSlice`, `StoreRodata`, `Copy` | **Allowed** |
| Arithmetic, bitwise, compare, cast | `Binary`, `CheckedBinary`, `Cmp`, `Not`, `Cast` | **Allowed** (overflow/div-zero/cast range always checked → `E0711`; shifts masked) |
| Control flow & direct calls | `Jump`, `BranchFalse`, `Call`, `Return` | **Allowed** (subject to fuel `E0704` and depth `E0708`) |
| Slices & pointers | `SliceLen`, `SubSlice`, `SliceIndex`, `SliceStore`, `SliceElemAddr`, `AddrOf`, `LoadPtr`, `StorePtr`, `PtrOffset` | **Allowed** (bounds always checked → `E0711`; pointers stay in evaluator address space) |
| Optionals & results | `StoreNone`, `WrapSome`, `IsSome`, `UnwrapSome` | **Allowed** |
| Scratch arenas & temporary buffers | `ArenaOpen`, `ArenaClose`, `ArenaCopy`, `ArenaBox`, `MainArena`, `BufEmpty`, `BufReserve`, `BufClear`, `HeapReserve`, `HeapPush`, `HeapGrow`, `HeapPop`, `HeapExtend`, `HeapFree`, `BufferAsSlice`, `CheckEmpty` | **Allowed** (backed by evaluator scratch allocator; subject to memory budget `E0709`; `MainArena` binds to an isolated per-evaluation scratch arena) |
| Storage proofs | `ProvenEq`, `ProvenOutlives` | **Allowed** (evaluated against evaluator provenance) |
| Traps & unwind/borrow markers | `Panic`, `UnwindCheck`, `UnwindEnter`, `UnwindLeave`, `BorrowReturn`, `BorrowMove`, `BorrowEnd` | **Allowed** (`Panic` aborts evaluation with `E0707`; borrow markers are no-ops) |
| Indirect calls & closures | `CallIndirect`, `FunAddr`, `ClosureHeap`, `ClosureFree` | **Disallowed** (`E0706`, deferred) |
| Host I/O & syscalls | `PrintBytes`, `Sys` | **Disallowed** (`E0703`) |
| Runtime hooks & panic recovery | `MemSetHook`, `MemClearHook`, `PanicSetReporter`, `PanicClearReporter`, `PanicEnter`, `PanicLeave` | **Disallowed** (`E0703`) |
| Concurrency & atomics | `AtomicLoad`, `AtomicStore`, `AtomicSwap`, `AtomicCas`, `AtomicAdd`, `ThreadSpawn`, `ThreadJoin`, `ThreadScope`, `ThreadSpawnIn`, `ThreadJoinScoped`, `ThreadJoinAll`, `ChanOpen`, `ChanClone`, `ChanSend`, `ChanRecv`, `ChanClose`, `ChanRelease`, `MutexNew`, `MutexLock`, `MutexValue`, `MutexUnlock`, `MutexIntoInner` | **Disallowed** (`E0703`) |

---

## 5. Budgets and limits

All budgets are deterministic and independent of host machine speed.

| Budget | Default limit | Scope | Diagnostic |
| --- | --- | --- | --- |
| Instruction fuel | `1_000_000` MIR instructions | Per top-level comptime evaluation | `E0704` |
| Call depth | `128` active frames | Per top-level comptime evaluation | `E0708` |
| Scratch memory | `16 MiB` (`16_777_216` bytes) peak live allocations | Per top-level comptime evaluation | `E0709` |
| Unroll expansion | `10_000` iterations per `comptime for` (max nesting `64`) | Per `comptime for` | `E0705` |
| Const-generic instantiation | `128` nested generic instantiations | Per monomorphization chain | `E0716` |
| Static publication size | `4 MiB` per published item / `32 MiB` per module | Per module (Stage 1B) | `E0709` |

IDE analysis (`compiler/src/ide/`) may apply tighter interactive budgets on incomplete source to keep completion and hover latency bounded.

---

## 6. `Err`, `?`, and trap rules

- **Fallible results (`T ! E`):** `Err(e)` is an ordinary value inside comptime. Functions called at comptime may return `T ! E`, propagate errors with `?`, and handle them with `or` or `match`. If a top-level `const` or `comptime expr` has type `T ! E` and evaluates to `Err(e)`, it folds to that `Err(e)` value.
- **Unwrapping with `!`:** Postfix `!` on `Err(e)` or `none` invokes `@panic`, which terminates comptime evaluation with `E0707` and a comptime stack trace.
- **Arithmetic and bounds traps:** Even when `--no-overflow-checks` is passed to the driver, comptime evaluation **always** enforces checked arithmetic (`+`, `-`, `*`, unary `-`), division/remainder by zero (`/`, `%`), `@cast` range checks, and slice/array bounds checks. Any trap aborts evaluation and reports `E0711` with the failing operation and comptime stack trace. Shifts (`<<`, `>>`) remain masked and never trap, matching [Language](LANGUAGE.md#operators-struct-literals-and-unwrapping).
- **Explicit `@panic(msg)`:** Aborts comptime evaluation and reports `E0707` displaying `msg` together with the comptime call stack.
- **Scratch allocation exhaustion:** Exceeding the 16 MiB scratch memory budget immediately aborts comptime evaluation with `E0709` rather than surfacing a host-dependent `AllocErr`, ensuring deterministic compilation across machines.

---

## 7. `std:meta` API and `TypeInfo` schema

`lib/std/meta.tin` declares `enable @internals` and exposes safe public wrappers over `@meta_*` compiler intrinsics. Calling `@meta_*` directly outside `std:meta` is rejected with `E0442`.

### Public functions and `@internal` intrinsics

| Public `std:meta` wrapper | Backing `@internal` intrinsic | Stage |
| --- | --- | --- |
| `pub fun size_of[T]() -> usize` | `@meta_size_of[T]()` | 1A |
| `pub fun align_of[T]() -> usize` | `@meta_align_of[T]()` | 1A |
| `pub fun publish_slice[T](s: &Slice[T]) -> &<static>Slice[T]` | `@meta_publish_slice[T](s)` | 1B |
| `pub fun publish_value[T](v: &T) -> &<static>T` | `@meta_publish_value[T](v)` | 1B |
| `pub fun type_id[T]() -> TypeId` | `@meta_type_id[T]()` | 3A |
| `pub fun type_name[T]() -> &<static>str` | `@meta_type_name[T]()` | 3A |
| `pub fun type_info[T]() -> TypeInfo` | `@meta_type_info[T]()` | 3A |
| `pub fun type_info_by_id(id: TypeId) -> TypeInfo` | `@meta_type_info_by_id(id)` | 3A |
| `pub fun implements[T, Trait]() -> bool` | `@meta_implements[T, Trait]()` | 3A |

```tin
// Stage 1A
pub fun size_of[T]() -> usize
pub fun align_of[T]() -> usize

// Stage 1B (comptime-only; E0710 if called at runtime)
pub fun publish_slice[T](s: &Slice[T]) -> &<static>Slice[T]
pub fun publish_value[T](v: &T) -> &<static>T

// Stage 3A
pub fun type_id[T]() -> TypeId
pub fun type_name[T]() -> &<static>str
pub fun type_info[T]() -> TypeInfo
pub fun type_info_by_id(id: TypeId) -> TypeInfo
pub fun implements[T, Trait]() -> bool
```

- `size_of[T]()` and `align_of[T]()` return the target layout size and alignment in bytes (the same values used for frame slots and allocations, and matching `std:inspect`).
- `implements[T, Trait]()` takes a concrete type `T` and a nominal trait `Trait` (including `Copy` and `Drop`) and folds to a compile-time `bool`.
- `type_name[T]()` returns the canonical human-readable type name in `<static>` storage.

### `TypeInfo` schema (Stage 3A)

```tin
pub type TypeId struct {
    id: usize;
}

pub type TypeKind enum[u8] {
    Void = 0;
    Bool = 1;
    Int = 2;
    Float = 3;
    Struct = 4;
    Enum = 5;
    Error = 7;
    Tuple = 8;
    Array = 9;
    Slice = 10;
    MutSlice = 11;
    Ref = 12;
    MutRef = 13;
    Optional = 14;
    Result = 15;
    Buffer = 16;
    Fun = 17;
    FunRef = 18;
    FunHeap = 19;
    Any = 20;
    Opaque = 21;
}

pub type IntInfo struct {
    bits: u16;
    signed: bool;
}

pub type FloatInfo struct {
    bits: u16;
}

pub type FieldInfo struct {
    name: &<static>Slice[u8];
    type_id: TypeId;
    offset: usize;
    index: usize;
    is_priv: bool;
}

pub type StructInfo struct {
    fields: &<static>Slice[FieldInfo];
}

pub type EnumVariantInfo struct {
    name: &<static>Slice[u8];
    discriminant: usize;
    payload: ?TypeId;
    is_struct: bool;
    index: usize;
}

pub type EnumInfo struct {
    repr: TypeId;
    has_payloads: bool;
    variants: &<static>Slice[EnumVariantInfo];
}

pub type ErrorInfo struct {
    variants: &<static>Slice[&<static>Slice[u8]];
}

pub type TupleInfo struct {
    elements: &<static>Slice[TypeId];
}

pub type ArrayInfo struct {
    elem: TypeId;
    len: usize;
}

pub type ResultInfo struct {
    ok: TypeId;
    err: TypeId;
}

pub type TypeDetail enum[TypeKind] {
    Void;
    Bool;
    Int: IntInfo;
    Float: FloatInfo;
    Struct: StructInfo;
    Enum: EnumInfo;
    Error: ErrorInfo;
    Tuple: TupleInfo;
    Array: ArrayInfo;
    Slice: TypeId;
    MutSlice: TypeId;
    Ref: TypeId;
    MutRef: TypeId;
    Optional: TypeId;
    Result: ResultInfo;
    Buffer: TypeId;
    Fun;
    FunRef;
    FunHeap;
    Any;
    Opaque;
}

pub type TypeInfo struct {
    id: TypeId;
    name: &<static>Slice[u8];
    size: usize;
    align: usize;
    kind: TypeKind;
    is_copy: bool;
    has_drop: bool;
    detail: TypeDetail;
}
```

### Aliases and recursive types

- **Type aliases are transparent.** Given `type Bytes = &Slice[u8];`, `meta.type_id[Bytes]() == meta.type_id[&Slice[u8]]()`, and `meta.type_name[Bytes]()` / `meta.type_info[Bytes]()` describe the canonical underlying type `&Slice[u8]`.
- **Enum reflection.** Both fieldless and payload enums use `TypeKind.Enum` (5). The numeric tag 6 is reserved. `EnumInfo.repr` identifies the declared tag type, including a fieldless enum if specified. `v.index` follows declaration order and `v.tag` gives the numeric discriminant. Only inline struct variants set `v.is_struct`. Their synthesized payload type can be initialized with `v.Payload { ... }`, inspected with `@fields[v.Payload]()`, and wrapped with `@variant(T, v)(payload)`.
- **Recursive types stay finite and acyclic.** Nested type references inside `TypeInfo` (`FieldInfo.type_id`, `EnumVariantInfo.payload`, `ArrayInfo.elem`, `TupleInfo.elements`, `ResultInfo`, `Slice`/`Ref`/`Optional`/`Buffer`) are represented by opaque `TypeId` handles rather than inline `TypeInfo` values. A recursive type such as `type Node struct { next: VecBuffer[Node]; }` therefore produces a finite, statically publishable `TypeInfo` table entry. Callers inspect child types via `meta.type_info_by_id(f.type_id)` or (inside `comptime for f in @fields[T]()`) `meta.type_info[f.Type]()`.
- **Private fields are always visible in metadata.** `StructInfo.fields` lists every field in declaration order with `is_priv: true` for `priv` fields. Reading, mutating, or constructing a `priv` field via `@field`, `@field_mut`, or struct-literal `comptime for` from outside the defining module is rejected with `E0469`.

---

## 8. Reserved diagnostic codes

Comptime, const generics, and reflection reserve `E0701`–`E0722` (compile-time rejection, exit 1) in [Diagnostics](DIAGNOSTICS.md#851-comptime-const-generics-and-reflection-e07xx), and reuse existing codes `E0309`, `E0320`, `E0419`, `E0442`, `E0462`, `E0469`, `E0501`, `E0506`, `E0507`, `E0508`, and `E0509` where semantics overlap directly.
