# Tuple Destructuring and Generalized `let` RHS

Status: Draft specification (`spec/tuple-destructuring`).

## Summary

Add flat, exhaustive tuple destructuring via `let (a, b) = expr;` and generalize the RHS of `let` destructuring (both tuple and struct patterns) from a single local identifier to an arbitrary expression.

```tin
let (a, b) = pair;
let (n, _) = next_step()?;
let (_, right) = make_tuple();
let (only,) = single_tuple();
let (x, y) = (1u, 2u);
let Pair{left, right} = make_pair();
```

This reuses Tinfold's existing `let` statement (`Stmt.Unpack`), flat `FieldInit` encoding (`Expr.Var` / `Expr.NoneVal`), element-binding machinery, move/borrow/drop-order lowering, and `_` wildcard hole rules, with no new keyword, no nested patterns, and no rest (`..`) syntax.

---

## Motivation

1. **Multi-return ergonomics.** Tuples are already first-class multi-return values (`(T1, T2, ...)`), but callers currently must choose between opaque positional indexing (`res.0`, `res.1`) or throwaway nominal structs.
2. **Zero syntax bloat.** `let` exists solely for destructuring (`let Pair{left, right} = pair;`). Extending it with `let (a, b) = expr;` adds no keyword and avoids any ambiguity with parallel assignment (`a, b = x, y;`, `Stmt.MultiAssign`).
3. **Small compiler footprint.** Tuples are already represented internally as `StructDef`s with `is_tuple = true` (`compiler/src/check/tuples.tin`), with ordered `StructFieldDef` offsets and per-element `TypeId`s. Flat tuple destructuring reuses element binding, `MirOp.Copy`, `register_drop`, and `_` linearity checking already tested for struct destructuring.

---

## Prerequisite: Tuple Literal Ownership Staging (Separate Precursor PR)

Before generalized `let` RHS expressions can safely evaluate tuple literals containing owned values (e.g. `let (token, n) = (make_token(), fallible()?);` or `let (manual, n) = (item, fail()?);`), an existing soundness hole in `compiler/src/check/tuples.tin:95-143` must be fixed (recommended as a small standalone precursor PR):

- Currently, `tuples.lower_literal` evaluates each element via `Lowering.expression` (`lower_expr`) into a `MirPlace` without registering intermediate cleanup. If element `i > 0` unwinds, panics, or exits early via `?`, `or { return; }`, `or { break; }`, or `or { continue; }`, earlier elements with `Drop` leak (their source local's drop flag was already cleared on move, and fresh temporaries have no drop registered), and earlier manual-linear elements are not rejected with `E0462` (`StagedNeedsDrop`).
- **Required fix:**
  1. **Expose a shared staging helper on `Lowering` (`compiler/src/check/lowering.tin`)** rather than leaking private `prepare_drop`, `drop_covers`, and `register_defer` helpers out of `check/lower.tin`.
  2. **Stage each pending owning operand in an independent temporary slot before registering cleanup** (matching parallel assignment's `saved` slot in `compiler/src/check/lower.tin:6617-6638` and struct-field copying in `lower.tin:3726-3757`). Registering cleanup directly against `val.place` is unsound when `val` moved a local `token` and a later element reinitializes `token = make_replacement(); return;`, which would otherwise double-drop the replacement and leak the original. Copy the final tuple from the staged temporaries.
  3. **Track pending manual-linear obligations across all abandoning exits, not only MIR `Return`/`BorrowReturn`.** `ownership.check_pending_exit` (`compiler/src/check/ownership.tin:518-537`) only scans for `panics.may_unwind(inst) || inst.op is BorrowReturn | Return`, which misses loop exits (`break` / `continue` emit `Jump` at `lower.tin:8251-8269`) and void `return;` when an unrelated defer is active (emits a `Jump` into the cleanup ladder at `lower.tin:8325-8375`). Track active pending manual-linear obligations during exit lowering (`break`, `continue`, `return`, `?`, and unwinding calls) so every abandoning exit emits `E0462` without false positives on internal branches or nested loops that do not escape the tuple literal.
  4. Once all elements are evaluated and copied into the tuple slot, restore the saved `(base, top)` cleanup state and clear the pending manual obligation.

---

## Grammar and Parsing

### Statement syntax

```ebnf
unpack_stmt    := "let" ( tuple_pattern | struct_pattern ) "=" expr ";"

tuple_pattern  := "(" binding "," [ binding ( "," binding )* [ "," ] ] ")"
struct_pattern := Ident "{" [ field_pat ( "," field_pat )* [ "," ] ] "}"

binding        := Ident | "_"
field_pat      := "_" | Ident [ ":" binding ]
```

### Rules and deliberate restrictions

- **Flat only.** Each element of a tuple pattern is either an identifier or `_`. Nested patterns (`let ((a, b), c) = ...`), type annotations (`let (a: usize, b) = ...`), rest patterns (`let (a, ..) = ...`), and field renames (`let (0: a, 1: b) = ...`) are syntax errors.
- **Exhaustive.** Every element of the tuple must be accounted for by either an identifier or `_`.
- **`_` holes allowed.** Any position in a tuple pattern may be `_`, including leading, middle, trailing, multiple, or all holes (`let (_, b) = ...;`, `let (a, _) = ...;`, `let (_, _) = ...;`, `let (_,) = ...;`).
- **Arity and trailing commas (matching tuple types and literals):**
  - Tinfold has no 0-tuple (`syntax/fields.tin:241`, `syntax/body.tin:275`), so `let () = expr;` is a syntax error.
  - Tinfold distinguishes parenthesized `(T)` / `(e)` from 1-tuple `(T,)` / `(e,)`, so `let (a) = expr;` (no comma) is a syntax error, while `let (a,) = expr;` and `let (_,) = expr;` destructure a 1-tuple.
  - Trailing commas are permitted for any arity >= 1 (`let (a, b,) = expr;`).
- **Arbitrary RHS expression.** Both `let (a, b) = expr;` and `let Pair{a, b} = expr;` parse the RHS using `BodyGrammar.expression[G](p, sc)` (calls, `?`, `or`, `if`/`match` expressions, tuple literals, struct literals, field projections, dereferences, indexing, locals). Note that standalone `{ ... }` blocks are statements, not primary expressions (`syntax/literal_expr.tin:8-11`), so they are not valid RHS expressions.
- **Formatting.** `let (a, b) = expr;` uses existing `KwLet`, `LParen`, `Comma`, `RParen`, `Equal`, `Semi` tokens and formats canonically under `compiler/src/format/spacing.tin` without new `FormatRole`s.

### Parser invariants and error recovery

1. **Freeze `fields_len` before parsing `=` and RHS (critical invariant).**
   `syntax/unpack.tin:20-66` currently computes `fields_len = p.field_inits.len - start` *after* parsing the owner. Because struct literals (`syntax/literal_expr.tin:417`) and match patterns (`syntax/unpack.tin:336-375`) append to the same `p.field_inits` buffer, `parse_stmt` **must** freeze `fields_len := p.field_inits.len - start` immediately after closing `)` or `}`, before parsing `=` and the RHS expression.
2. **Recoverable parsing (matching `parse_local_stmt` at `syntax/body.tin:926-938`).**
   - In tuple patterns, stop on `parsecursor.ends_open_list(p)` **or `TokenKind.Equal`**. When stopped at `=`, report the missing `)` **without** calling `expect_close` (whose `sync_list` at `syntax/cursor.tin:401-418` would otherwise consume `=` and the RHS), leaving `=` intact for RHS parsing; otherwise close with `parsecursor.expect_close(p, TokenKind.RParen)`.
   - After `=`, if `BodyGrammar.expression[G](p, sc)` fails, call `parsecursor.sync_stmt` (which consumes any terminating `;`), emit `Stmt.Unpack` with `Expr.Error` as `owner`, and **return immediately without calling `expect_semi`** (avoiding a duplicate missing-semicolon diagnostic on the next statement, matching `syntax/body.tin:926-938`).
   - On the normal path, terminate with `parsecursor.expect_semi(p)` and record `stmt_end` (end of the statement/semicolon) for IDE visibility.

---

## Semantics

### 1. RHS evaluation, typing, and ownership

In `lower_unpack` (`compiler/src/check/lower.tin`), `<rhs>` is lowered **first** via `lower_expr(c, stmt.owner, none)` to obtain `owner: TypedPlace`:

- **Evaluation order and closure captures.** `<rhs>` is lowered completely *before* snapshotting `first := c.local_count` and creating any pattern bindings. This ensures:
  - Names on the RHS resolve against the pre-existing scope (never seeing the new bindings).
  - Any closure capture slot pushed by `checklookup.find_local` (`compiler/src/check/lookup.tin:23-94`) while lowering `<rhs>` lands *before* `first` and is never mistaken for a pattern binding.
- **Name resolution.** Because `<rhs>` uses `lower_expr`, bare-identifier RHS expressions use standard expression name resolution (locals, comptime locals, constants, const generic parameters, reflection bindings, named function values), rather than local-only lookup.
- **No expected type (contextual inference).** `lower_expr(c, stmt.owner, none)` supplies no expected type. Expressions that require contextual typing retain their existing inference diagnostics — e.g. untyped integer literals (`let (a, b) = (1, 2);`), bare `none`, and contextual aggregate literals emit `E0513` (`InferLiteral`, `compiler/src/check/literals.tin:64-75`), while unannotated closures emit `E0539` (`ClosureTypesNeeded`, `compiler/src/check/closure.tin:138-145`). Write `let (a, b) = (1u, 2u);` or destructure a typed expression.
- **Poison recovery (matching `lower_local_stmt` at `lower.tin:6440-6461`).** If `owner.ty.kind == TypeKind.Poison`:
  - Emit no unpack diagnostics.
  - Still push each non-`_` pattern identifier as a `Poison`-typed live local slot (skipping any that collide with an existing local, emitting no `MirOp.Copy` and registering no `Drop`) and record IDE locals so subsequent statements do not cascade `UnknownName` errors.
- **Move vs Copy on local RHS (intentional compatibility change for `Copy` struct `let`).**
  - If `<rhs>` is a **move-only / linear** local (`ctype.is_move_only(c, ty)`), `lower_expr` validates whole-value availability (`avail.check_whole_value`), clears its drop flag, emits `MirOp.BorrowMove`, and marks the local `MOVED`. Its outer destructor does **not** run.
  - If `<rhs>` is a **`Copy`** local (e.g., `(usize, bool)` or a `Copy` struct `Pair`), `lower_expr` reads it without emitting `BorrowMove` or marking it `MOVED`, leaving the local readable and borrowable afterward — matching `x := p;`.
  - *Compatibility note:* Previously, `docs/MEMORY.md:100`, `docs/LANGUAGE.md:673`, and `ownership.tin:227` unconditionally moved `Copy` struct locals on `let Pair{...} = p;`. Unifying `let` with `lower_expr` intentionally changes `Copy` struct locals to copy rather than move (while keeping all linear/move-only owners moved).
- **Other RHS expressions.**
  - Calls / temporaries (`let (a, b) = make_pair();`, `let (a, b) = make_pair()?;`, `let Pair{a, b} = make_pair();`): `lower_expr` produces an unregistered temporary `TypedPlace`; destructuring transfers each element into its new local binding. The outer struct's `Drop` (for struct `let` in its defining module) is never called.
  - Field projections (`let (a, b) = s.pair;`): governed by existing field-projection rules (`lower.tin:4360-4450`, `properties.tin:665-681`), including local-root requirement, rejection through references, `E0456` (`DropPartialMove`) on handwritten `Drop` or multi-linear synthesized `Drop`, and the 64-field bitmask ceiling (which falls back to whole-root move).
  - Dereferences (`let (a, b) = *r;`): allowed when the pointee is `Copy`, rejected by `lower_expr` when move-only/linear.
  - Error propagation (`let (a, b) = f()?;`): `?` runs active cleanups on the error path before any binding is created.

### 2. Tuple vs Struct validation

`lower_unpack` passes the lowered `owner: TypedPlace` and `owner_span := coerce.expr_span(c, stmt.owner)` into ownership validation:

- **Tuple pattern (`stmt.is_tuple == true`):**
  - `owner.ty` must be a tuple (`owner.ty.kind == TypeKind.Struct && c.struct_defs[owner.ty.id].is_tuple`). Otherwise emit `TupleUnpackOwner` (`E0940`: ``tuple unpack requires a tuple, found `{t}` ``) at primary span `owner_span`. References like `&(usize, usize)` fail here.
  - **No module restriction.** Tuples are structural, so `let (a, b) = expr;` is valid in any module regardless of element visibility (it moves element values whole without accessing their private fields).
  - **Arity check.** `stmt.fields_len` must equal `def.fields_len`. Otherwise emit `TupleUnpackArity` (`E0941`: ``tuple pattern has {n} positions, but `{t}` has {m} elements``) at primary span `stmt.span`.
  - **Direct index binding.** Bind elements `0..def.fields_len` directly in index order (no `seen` vector allocation, no duplicate-field map, no field-name lookup).
- **Struct pattern (`stmt.is_tuple == false`):**
  - `owner.ty` must be a non-tuple nominal struct (`owner.ty.kind == TypeKind.Struct && !c.struct_defs[owner.ty.id].is_tuple`). Adding `!def.is_tuple` cleanly rejects `let Pair{a, b} = (1u, 2u);` with `E0452` (`UnpackOwner`).
  - Existing `bit_word` (`BitOperation`), nominal type name (`UnpackType` `E0458`), defining-module (`UnpackModule` `E0453`), duplicate field (`DuplicateFieldInit`), positional order (`UnpackOrder` `E0459`), and missing field (`UnpackMissing` `E0454`) checks and their exact primary spans remain unchanged.

### 3. Shared element binding, `_` holes, scopes, borrows, and drop order

Both struct and tuple unpack share `unpack_binding(c, owner_place, field, fdef)` in declaration order (`0..def.fields_len`):

- **Identifier binding:**
  - Duplicate check via `checklookup.find_local(c, name)` (preserving Tinfold's existing local lookup and closure-capture rules, matching `lower_local_stmt`: catches duplicate names within the same pattern like `let (a, a) = ...;`, collisions with existing locals in scope, and collisions with capturable `Copy` outer locals in closures, while non-capturable move-only outer locals return `none` per `lookup.tin:49-55`).
    - *Inherited arena-name behavior:* `find_local` skips `is_arena` slots (`lookup.tin:23-30`), matching `x := ...;`. This PR preserves that existing behavior rather than changing local-shadowing rules for arenas.
  - Allocates a fresh local slot `dst := checkslots.alloc_slot(c, fdef.ty)`.
  - Emits `MirOp.Copy` from `owner.place.offset + fdef.offset` to `dst.offset` when `src.width > 0`. ZSTs (`src.width == 0`) still get a reserved slot address (`check/slots.tin:114-124`) and skip the byte copy while still participating in `Drop`.
  - Pushes `avail.live_slot(name, fdef.ty, dst)`, preserving the element's `TypeId` (including any per-element storage scope already carried by the tuple's `StructFieldDef`).
- **`_` hole:**
  - If `ctype.is_linear(c, fdef.ty)` is true, reject with `E0460` (`UnpackLinearHole`: ``a hole cannot discard a linear field of type `{t}` ``), even if `fdef.ty` implements `Drop`.
  - Non-linear elements — including non-linear move-only values such as arena-backed `VecBuffer[u8]` (`check/properties.tin:278-305, 348-378`) — are permitted in `_` holes; no slot or copy is emitted.
- **Drop registration and unwind safety:**
  - After all bindings are created, `lower_unpack` registers drops for `first..c.local_count` via `register_drop(c, i)` in declaration order (`0, 1, ...`), so cleanup runs in reverse declaration order (`..., 1, 0`) at scope exit or unwind.
  - Because `MirOp.Copy` cannot unwind and tuple-literal staging handles unwind during RHS evaluation, there is no unwind gap between RHS completion and drop registration.
  - If a bound local is later mutated or mutably borrowed, `scopes.index_writes` has already recorded it in `SymKind.Writable`, so `scopes.slot_type` widens its cleanup type to `Backing.Mixed` for exit cleanup (note: this controls cleanup dispatch, not arena lifetime/equality proofs).
- **Storage scopes on tuples:**
  - Tuple types do not take `<scope>` suffixes (`syntax/storage.tin:394-438`, `check/scoped_fields.tin:137-151`); storage backing lives on individual element types (e.g. `VecBuffer[u8]` allocated in a lexical arena vs heap). `tuples.intern` preserves whatever scoped `TypeId` each element had when constructed, and destructuring transfers that `TypeId` to the bound local.
- **Borrow provenance:**
  - `MirOp.Copy` propagates borrow origins at slot granularity (`borrow/origins.tin:231-247`), so `let (r1, r2) = (&a, &b);` conservatively merges `{a, b}` onto both `r1` and `r2` — identical to `t := (&a, &b); r1 := t.0; r2 := t.1;`. Escape, invalidation, mixed-lifetime, and `&!` cases must be verified directly in evals.

### 4. `Drop.drop(self: Self)` receiver rule

`ownership.check_receiver_opening` (`compiler/src/check/ownership.tin:472`) requires the first statement of `fun drop(self: Self)` to consume `self`:
- Must reject `stmt.is_tuple == true`.
- Must verify `drop_receiver_expr(c, stmt.owner, receiver)` (i.e. `stmt.owner` is specifically `Expr.Var(receiver)`, not an arbitrary expression).
- Lowering `Var(self)` via `lower_expr` marks `self` moved (since any `Drop` type is move-only) without calling `Drop.drop`.

---

## Compiler Footprint

| Area | File(s) | Change |
| --- | --- | --- |
| Prerequisite (PR 1) | `compiler/src/check/tuples.tin`, `compiler/src/check/lowering.tin`, `compiler/src/check/lower.tin` | Expose shared staging helper on `Lowering`; stage pending owning operands in independent temporaries before registering cleanup; track pending manual-linear obligations across all abandoning exits (`break`, `continue`, deferred void `return`, `?`, unwind). |
| AST | `compiler/src/syntax/ast.tin` | In `UnpackStmt`: change `owner: Span` to `owner: usize` (expr ID); add `is_tuple: bool`, `span: Span` (pattern span), and `stmt_end: usize` (end byte offset for IDE scope start). |
| Parser | `compiler/src/syntax/unpack.tin`, `compiler/src/syntax/body.tin` | Parameterize `parse_stmt[G: BodyGrammar]` with `sc: &!ParseScratch`; parse `(...)` tuple pattern when `LParen` follows `let`; **freeze `fields_len` before `=`**; parse RHS with `BodyGrammar.expression[G]` + `Expr.Error` recovery + `expect_semi`. |
| Checker / Lowering | `compiler/src/check/lower.tin`, `compiler/src/check/ownership.tin` | Lower `stmt.owner` in `lower_unpack` first; handle `Poison` by declaring poison locals; snapshot `first := c.local_count` after RHS lowering; pass `TypedPlace` to `ownership.unpack_stmt`; add dedicated tuple validation & direct index binding + `!def.is_tuple` guard on struct unpack; update `check_receiver_opening`; record IDE locals with `scope_start = stmt.stmt_end`. |
| Diagnostics | `compiler/src/diagnostics/codes.tin`, `messages.tin`, `docs/DIAGNOSTICS.md` | Add `TupleUnpackOwner` (`E0940`) and `TupleUnpackArity` (`E0941`) using `{t}`, `{n}`, `{m}` placeholders (`diagnostics/template.tin:3-7`). Reuse `E0460` and `DuplicateLocal`. |
| Linter | `compiler/src/lint/uses.tin`, `locals.tin`, `metrics.tin` | Walk `s.owner` as an expression (`collect_expr`, `check_expr_locals`, `walk_expr`); also add `TupleLit | ArrayLit` traversal to `check_expr_locals` (`lint/locals.tin:157-222`). |
| IDE / LSP | `compiler/src/ide/bodies.tin` | Walk `expr(n, s.owner)` before declaring bindings; pass `none` as owner decl to `owners.pattern_fields` when `s.is_tuple`. |
| Flow helpers | `compiler/src/syntax/flow_check_expr.tin` *(no change)* | Flow helpers intentionally keep rejecting `Stmt.Unpack` (and `TupleLit`) as `FlowImpure`; out of scope for this PR. |
| MIR / Borrow / Interp / LLVM / Format | *(no changes)* | Emits standard `MirOp.Copy`, local slots, and `register_drop`; `format/spacing.tin` already formats `let (a, b) = expr;`. |
| C11 seed | `bootstrap/src/` *(no changes)* | Per `docs/DECISIONS.md`, seed only needs features used inside `compiler/src/`. |

---

## Proposed Language Spec & Doc Changes

### 1. `docs/LANGUAGE.md`

**Under `## Types` (around line 419, Tuples bullet):**
> - **Tuples:** `(T1, T2, ...)` values constructed with `(e1, e2, ...)`, indexed by `.0`, `.1`, ..., and destructured with `let (a, b) = expr;`, supporting mutation, borrows, structural `==`/`!=`, generic inference, and automatic element `Drop`.

**Under `## Statements and control flow` (around line 673, replacing the `let Pair{...}` bullet):**
> - **Destructuring (`let`):** `let (a, b) = expr;` unpacks a tuple into flat bindings (with `_` holes allowed for non-linear elements; a 1-tuple uses a trailing comma `let (a,) = expr;`, and `let () = expr;` / `let (a) = expr;` are syntax errors), and `let Pair{left, right} = expr;` unpacks a struct in its defining module. Both forms evaluate any RHS expression, copy `Copy` values, and move move-only or linear owners without calling a struct's outer destructor. Patterns, `_` holes, and drop order are specified under [Destructuring](MEMORY.md#destructuring).

### 2. `docs/MEMORY.md`

**Replace `### Struct destructuring` (around lines 92–103) with `### Destructuring`:**

````markdown
### Destructuring

```tin
let (a, b) = pair;
let (first, _) = next_step()?;
let (only,) = single();
let Pair{left, right} = make_pair();
let Pair{left, _} = pair;
let Pair{right: _, left: first} = pair;
```

Use a flat, exhaustive `let` pattern to unpack a tuple (in any module) or a nominal struct (in its defining module) from any owned expression. Nested patterns and `..` rest patterns are not supported.

- **Evaluation and ownership.** The RHS expression is evaluated before any pattern bindings enter scope. A `Copy` local on the RHS is copied and remains usable; a move-only or linear local is moved (requiring an intact whole value and invalidating conflicting loans). Destructuring a struct consumes the value without calling its outer destructor.
- **Tuple patterns.** `let (a, b) = expr;` requires a tuple of matching arity (1-tuples require a trailing comma: `let (a,) = expr;`). Each position is an identifier or `_`.
- **Struct patterns.** `let Pair{...} = expr;` requires a matching nominal struct (with generic arguments inferred from the RHS) in its defining module. Account for every field exactly once. A bare `_` takes the field at that position and requires declaration order throughout the pattern. Named fields, including `field: _`, can be reordered in patterns without a bare hole.
- **Holes and cleanup.** A `_` hole may discard any non-linear element or field (including non-linear move-only values such as arena-backed buffers). A linear element or field must be bound even if it implements `Drop` (E0460). Bound locals preserve element/field types, storage scopes, and embedded borrows, and register cleanup in declaration order (running in reverse order at scope exit or unwind).
````

*(Also update any internal anchor `#struct-destructuring` if referenced elsewhere, or keep a brief heading note.)*

### 3. `docs/DIAGNOSTICS.md`

**Update existing row for `E0452` (line 374) and add `E0940`, `E0941`:**

| Code | Message | Primary span | Reference | Eval(s) |
| --- | --- | --- | --- | --- |
| `E0452` | ``unpack requires an owned struct, found `{type}` `` | RHS expression | [Destructuring](MEMORY.md#destructuring) | `ownership/diag_names_unpack_owner`, `ownership/diag_names_unpack_borrowed`, `ownership/diag_names_unpack_tuple_as_struct` |
| `E0940` | ``tuple unpack requires a tuple, found `{type}` `` | RHS expression | [Destructuring](MEMORY.md#destructuring) | `ownership/diag_names_tuple_unpack_owner`, `ownership/diag_names_tuple_unpack_borrowed` |
| `E0941` | ``tuple pattern has {n} positions, but `{type}` has {m} elements`` | tuple pattern | [Destructuring](MEMORY.md#destructuring) | `ownership/diag_names_tuple_unpack_arity` |

*(Existing `E0460` row also gains a tuple linear-hole eval `ownership/diag_names_tuple_unpack_linear_hole`.)*

---

## Verification Plan (Release Gates)

Split delivery into two PRs:
- **PR 1 (Prerequisite):** Tuple literal ownership staging (independent temporaries + complete abandoning-exit tracking).
- **PR 2 (Feature):** Tuple destructuring and generalized `let` RHS.

1. **PR 1 — Tuple literal staging regressions:**
   - Earlier `Drop` owner (both moved local and fresh temporary) followed by failing `?`, `or { return; }`, or panic in a later tuple element (including nested tuple literals).
   - Reinitializing a moved local inside an exiting fallback (`token = make_replacement(); return;`), verifying both original and replacement destructors run exactly once.
   - Earlier manual-linear owner followed by `?`, panic, `break`, `continue`, or void `return;` with an active defer produces `E0462`; internal branches and nested loops that do not escape the tuple literal do not false-positive.
2. **PR 2 — Positive evals (`evals/mainline/`):**
   - `Copy` tuple destructuring: `let (a, b) = pair;`, 1-tuple `let (x,) = (42u,);`, 3-tuple, trailing comma, `_` holes at start/middle/end/all (`let (_, _) = ...;`, `let (_,) = ...;`).
   - `Copy` local reuse and borrow survival for **both** tuples and structs (`r := &pair; let Pair{left, right} = pair; use(r);` + repeated destructuring).
   - Arbitrary RHS: function call, `?` propagation, `or` fallback, `if`/`match` expression, typed tuple literal `(1u, 2u)`, struct literal `let Pair{left, right} = Pair { left = 1, right = 2 };`, `Copy` field projections (`local.pair`, `local.inner.pair`, `make_outer().pair`), direct move-only local field projection (`local.pair` on a non-`Drop` struct), deref of `Copy` tuple (`*r`), closure whose first capture of an outer variable occurs inside the unpack RHS.
   - Linear/Drop elements: move from local, reverse declaration-order cleanup (normal exit + unwind), cross-module destructuring of tuple containing struct with `priv` fields, two linear ZST elements with observable destructors (normal + unwind), non-linear move-only hole (`let (_, n) = (arena_buf, 1u);`).
   - Arenas & storage (valid cases): arena-backed vs heap-backed `VecBuffer[u8]`, `let (_, n)` on arena-backed vector, branch joining arena and heap owners, replacing an unpacked arena-backed vector with a heap-backed vector, two elements backed by different lexical arenas.
   - Borrows (valid cases): non-escaping shared borrows `(&T, &U)` and mutable references `(&!T, &!U)`.
   - Comptime: comptime tuple-producing expression, generated body, const-name collision.
3. **PR 2 — Negative & exact diagnostic (`diag_*`) evals:**
   - Contextual inference: `let (a, b) = (1, 2);` and bare `none` -> `E0513`; unannotated closure -> `E0539`.
   - Non-tuple RHS (`42u`, `&pair`, `Pair{...}`) -> `E0940` (`TupleUnpackOwner`).
   - Tuple RHS in struct pattern (`let Pair{a, b} = (1u, 2u);`) -> `E0452` (`UnpackOwner`).
   - Arity mismatch (too few / too many, with and without `_` holes) -> `E0941` (`TupleUnpackArity`).
   - Linear element in `_` hole (manual linear, `Drop`-implementing, and heap-backed `VecBuffer[u8]`) -> `E0460` (`UnpackLinearHole`).
   - Duplicate binding (`let (a, a) = ...;`, collision with existing local, collision with capturable `Copy` outer closure local, plus regression for non-capturable move-only outer closure local and arena-name shadowing).
   - Move-only projection rejections: `make_outer().pair` (no local root), projection through `&T`, and verifying whole-root move availability on nested `local.inner.pair` (where `lower.tin:4431-4450` falls back to moving the entire root).
   - Ownership, arena & borrow rejections: use-after-move and active-borrow conflict on linear tuple local, returning an unpacked arena-backed element beyond its allocation arena, escaping local borrow, invalidation after unpack, mixed-lifetime borrow conflict.
   - `Drop.drop(self)` opening with `let Self{...} = make_self();` or `let (a, b) = self;` -> `E0457` (`DropReceiver`).
   - Syntax errors & **parser recovery**: `let () = pair;`, `let (a) = pair;`, `let ((a, b), c) = pair;`, `let (a, ..) = pair;`, plus recovery cases (`let (a, b = pair;`, `let (a,, b) = pair;`, `let (a, b) = ;`, missing `;` before `next := true;`) verifying diagnostic count, preserved following declarations, and no internal errors.
4. **Tooling & gates:**
   - `scripts/diagnostics-coverage.sh`
   - `python3 scripts/lint-sources.py <compiler> -- <changed-files>` + lint tests (unused RHS ref, unused binding, `_prefixed` binding, nested closure/block inside `TupleLit`, complexity inside RHS control flow).
   - Formatter round-trip & idempotence tests (singleton `(a,)`, multiline, comments).
   - IDE/LSP tests (completion for unpacked bindings, no visibility inside own RHS, preserved declarations after malformed RHS).

---

## Open Decisions (for Human Sign-off)

1. **`Copy` struct `let` compatibility change:** Unifying `let` RHS with `lower_expr` makes `Copy` struct locals copy rather than move on `let Pair{a, b} = pair;` (leaving `pair` readable and borrowable, consistent with `x := pair;` and `let (a, b) = t;`). Linear/move-only owners still move.
2. **`_` hole on `Drop`-capable linear elements:** Keeping `E0460` for all linear elements (both manual and `Drop`), matching struct destructuring and avoiding drop-timing / unwind-gap complexity. Non-linear move-only values (e.g. arena-backed byte vectors) are allowed in `_` holes.
3. **Flow helpers (`flow_check_expr.tin`):** Keeping `Stmt.Unpack` (and `TupleLit`) out of pure flow helpers for now, rather than expanding flow-purity checking in the same PR.
