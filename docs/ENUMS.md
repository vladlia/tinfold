# Tinfold unified enums

This specification unifies Tinfold's `enum` and `union` declarations into a single `enum` construct with optional explicit tag representation, optional discriminants, single-payload variants, and inline struct variants, while integrating cleanly with `comptime` and `std:meta`.

`error` declarations (`type ParseErr error { ... }`) remain separate because of their dedicated `T ! E` error-channel semantics.

---

## 1. Motivation and design pillars

1. **One sum-type construct.** Today `enum` and `union` duplicate AST nodes, checker tables, `std:meta` reflection types (`EnumInfo`/`UnionInfo`), and variant syntax, even though `@variants[T]()` already treats them uniformly and a payloadless `union` already compiles to a 1-byte tag.
2. **Inline struct variants without boilerplate.** Multi-field variants (such as AST nodes like `TypeRef`, `Expr`, and `Stmt`) should not require declaring a separate single-use `struct` for every variant.
3. **Zero-cost fieldless enums preserved.** An `enum` whose variants carry no payloads remains a flat scalar unsigned integer with explicit `[uN]` representation, `comptime` discriminants, integer `@cast`, and ordering.
4. **Uniform `comptime` reflection.** Desugaring inline struct variants to synthesized `struct` payload types means existing `@variants[T]()`, `@fields[T]()`, `@field`, and `comptime for` struct initializers compose with zero new reflection primitives.
5. **Predictable, uniform memory layout.** A single layout rule covers fieldless and payload enums, matching Tinfold's explicit layout philosophy and deterministic `comptime` static blobs.

---

## 2. Grammar

### 2.1 Declaration

```ebnf
enum_decl       := [ "pub" ] "type" IDENT [ generic_params ] "enum" [ "[" type_ref "]" ]
                   "{" enum_variant+ "}" ;

enum_variant    := IDENT [ ":" type_ref ] [ "=" expr ] ";"
                 | IDENT "{" struct_field+ "}" ( "=" expr ";" | [ ";" ] ) ;
```

Notes:
- **Non-empty enum (`enum_variant+`).** An empty `enum {}` (zero variants) is rejected at parse/check time in v1.
- **`[type_ref]` is optional and non-generic.** When omitted, the tag representation defaults to `u8`. When present, it must resolve independently of any generic parameters on the enum (e.g., `type E[T] enum[T]` is rejected) to either:
  1. An **unsigned integer type** (`u8`, `u16`, `u32`, `u64`, `usize`, including transparent type aliases), or
  2. A **fieldless `enum` type** (`TagEnum`, on a payload `enum` only — e.g., `type JsonNode enum[JsonKind] { ... }` or `type TypeDetail enum[TypeKind] { ... }`).
  Signed integers, non-integer types, and payload enums as `repr_ty` are rejected with `E0306` (whose note is updated to state unsigned integer types or a fieldless `enum`).
- **Typed tag enum (`enum[TagEnum]`):** When `repr_ty` resolves (including through transparent type aliases) to a fieldless `enum` `TagEnum`:
  - The payload `enum` must declare the **exact same set of variant names** as `TagEnum` (1-to-1 bijection; missing or extra variants are compile errors). Declaration order need not match `TagEnum`'s order.
  - Three identities stay strictly distinct: (1) the payload variant's **declaration index** (`0..len-1`, used for match coverage and descriptor iteration order `v.index`), (2) the matched **`TagEnum` nominal variant** (used for `@enum_tag` return type and `EnumInfo.repr`), and (3) the **inherited numeric discriminant** (`v.tag`, used for physical tag bytes, LLVM switch dispatch, and drop dispatch).
  - Tag width and alignment come from `TagEnum`'s underlying unsigned integer repr. Explicit `= expr` discriminants on the payload `enum`'s variants are disallowed (`TagEnum` is the single source of truth).
  - Cyclic `repr_ty` references (e.g. through aliases) are rejected (`E0701`). Sharing a `TagEnum` does not make two payload enums interchangeable, and a bare `TagEnum.V` value cannot construct a payload enum.
  - `@enum_tag(e)` returns `TagEnum` (zero-cost tag load).
- **Generics and const generics.** `enum` accepts type parameters (`type Maybe[T] enum`), trait bounds (`type Val[T: Copy] enum`), and const generic parameters (`type SmallBuf[const N: usize] enum`).
- **Discriminants.** On unsigned-integer-backed enums, any variant may specify `= <comptime_expr>`; omitted discriminants start at `0` for the first variant and otherwise increment by `1` from the previous variant's discriminant. On an inline struct variant, `;` is required after `= expr`; without `= expr`, a trailing `;` after `}` is optional (canonical `tinfold fmt` omits it).
- **No `priv` on inline struct variant fields.** Variant fields share the visibility of the enclosing `enum` (matching single-payload variants). Marking a field `priv` inside an inline struct variant is rejected.
- **Non-empty inline struct variant (`struct_field+`).** `Foo {}` is rejected (write a unit variant `Foo;` instead) so there is no ambiguity between unit and empty-struct variants.

### 2.2 Construction

```tin
// Unit variant (no `()`):
c := Color.Red;
e := Event.Idle;

// Single-payload variant:
t := Event.Tick(42);
m := Maybe[usize].Some(1);

// Inline struct variant (supports field punning and `comptime for` field init):
r := TypeRef.Result { ok = 1, err = 2 };
r2 := TypeRef.Result { ok, err };
r3 := pkg.Maybe[usize].Pair { left = 1, right = 2 };
```

- **Constructor head resolution:** An inline struct variant constructor has the form `<enum_type_path>.<VariantIdent> { ... }`, where `<enum_type_path>` may include module qualifiers and generic arguments before `.VariantIdent` (e.g., `pkg.E[T].V { ... }`). For a qualified path `P.Name { ... }` without type arguments before `.Name`, resolution checks whether `P.Name` resolves to a nominal `struct` (via module/alias lookup) first; if not, it resolves `P` as an `enum` and `Name` as a variant of `P`.
- **Condition-expression rule:** Reuses Tinfold's existing `parse_cond_expr` rule for struct literals — in `if`/`match`/`for` conditions, wrap an inline struct variant literal in parentheses: `match (E.V { x = 1 }) { ... }`.
- **One constructor form per variant kind:**
  - Unit variants: bare `E.Unit` only (`E.Unit()` is rejected).
  - Single-payload variants: `E.Tuple(expr)` only.
  - Inline struct variants: `E.Struct { ... }` only in ordinary runtime construction (`E.Struct(p)` is rejected in ordinary construction; generic `comptime` code uses `@variant(E, v)(p)`).
- **Generic inference:** Type arguments on `E` may be omitted when inferable from expected type or payload/field expressions; otherwise explicit `E[T].V` is required (`E0524`).

### 2.3 Pattern matching (`match` and `is`)

```tin
match tref {
    Bare(span) -> { ... }                            // bare variant pattern (preserved)
    TypeRef.Opt(inner) -> { ... }
    TypeRef.Result { ok, err } -> { ... }
    TypeRef.Container { kind = k, elem = _, .. } -> { ... }
    TypeRef.Unit -> { ... }
}

// `is` expressions:
if tref is TypeRef.Bare(span) { ... }          // single-payload binding
if tref is (TypeRef.Result { ok, .. }) { ... } // inline struct destructuring (parenthesized)
if tref is TypeRef.Result { ... }              // tag-only check (no bindings); `{ ... }` is the `if` body
if tref is TypeRef.Bare | TypeRef.Opt { ... }  // tag-only OR pattern
```

- **Explicit delimiter in `is`:** To eliminate ambiguity between `{ ... }` as an inline struct pattern vs an `if`/`for` block body (e.g., `if e is E.Struct { x } else { y }`), **bare `E.Struct` in `is` is always a tag-only check**. Inline struct destructuring in `is` (including inside `&&`, `||`, expression `if`, and `match` guards) requires grouping parentheses around the **entire** pattern whenever any alternative contains `{ ... }`: `e is (E.Struct { ok, .. })`, `e is (JsonNode.Array { start, len } | JsonNode.Object { start, len })`, or `e is (E.A { x, .. } | E.B(x))`. Inside `match` arms, `E.Struct { ok, .. } -> { ... }` and `JsonNode.Array { start, len } | JsonNode.Object { start, len } -> { ... }` require no parentheses because `->` delimits the arm body.
- **Pattern head:** Existing scrutinee-inferred bare patterns `V` and `V(p)` in `match` are preserved. Inline struct patterns always qualify the enum (`E.V { ... }` or `E[T].V { ... }` matching the scrutinee's instantiated type); bare `V { ... }` is not accepted.
- **Pattern forms:**
  - **Unit variant:** `E.Unit` (or bare `Unit` in `match`); rejects `(x)` and `{ ... }`.
  - **Single-payload variant:** `E.Tuple(binding)`, `E.Tuple(_)` (explicit discard), or tag-only `E.Tuple` (in `is` or wildcard-payload `match` arms).
  - **Inline struct variant:**
    - Destructuring: `E.Struct { field_pat, ... }`, where each `field_pat` is `name` (shorthand binding), `name = ident` (renamed binding), or `name = _` (explicit discard), plus optional trailing `..` (at most once). Without `..`, every field must be named (`E0506` on missing field, `E0507` on duplicate field).
    - Whole-payload binding: `E.Struct(p)` binds `p` to the synthesized payload struct value (enabling uniform `match` and `@variant(v)(p)` in `comptime for`).
    - Whole-payload discard: `E.Struct(_)` or `E.Struct { .. }` discards the payload in `match` (rejected with `E0516` if the payload is linear/owned).
    - Tag-only: `E.Struct` in `is`. Discard-only forms (`e is E.Tuple(_)`, `e is (E.Struct(_))`, `e is (E.Struct { .. })`) are rejected in `is` (write tag-only `e is E.Tuple` or `e is E.Struct` instead) so discard syntax never introduces an ambiguous third ownership mode.
- **OR patterns (`P1 | P2 | ...`):**
  - **Tag-only OR patterns** (`E.A | E.B`): bind nothing; require no parentheses in `is`. In a consuming `match` on an owned linear enum, any alternative that would discard an owned linear payload is rejected with `E0516`.
  - **Binding OR patterns** (`Expr.Try(u) | Expr.Must(u) | Expr.Not(u)`, `JsonNode.Array { start, len } | JsonNode.Object { start, len }`): allowed in `match` and `is` (parenthesizing the entire `is` pattern if any alternative has `{ ... }`) when:
    1. Every alternative binds the **exact same set of binding names** (order need not match; duplicate binding names within a single alternative such as `E.S { a = x, b = x }` are rejected with `E0402`, and repeated variants within the same OR such as `E.A(x) | E.A(x)` are rejected with `E0509`).
    2. Each binding name has the **exact same resolved type** across all alternatives (including `&T` / `&!T` under borrow-matching).
    3. On an owned linear enum, every alternative satisfies §3.4's linear consumption rule (no alternative may omit a linear field via `..` or `_`, `E0516`).
    - **Lowering & provenance:** Each selected alternative projects from its own field offset(s) into the shared binding local slot(s). For borrowed bindings, the shared local's borrow provenance is the **union of origins** across all alternatives (so escape and invalidation checks track every possible source). For owned linear matches with a guard, shared owning slots are **not** initialized until the guard succeeds, so a failed guard never commits a move or double-drops.

---

## 3. Semantics

### 3.1 Fieldless vs payload enums

An `enum` is **fieldless** iff none of its variants has a payload (neither `: T` nor `{ ... }`). Otherwise it is a **payload enum**.

| Property / Operation | Fieldless `enum` | Payload `enum` |
| --- | --- | --- |
| Explicit `[repr_ty]` | Allowed (default `u8`, unsigned int) | Allowed (default `u8`, unsigned int or fieldless `TagEnum`) |
| Explicit `= expr` discriminants | Allowed (`comptime` expr) | Allowed (`comptime` expr) |
| Duplicate discriminant (`E0320`) | Rejected | Rejected |
| Discriminant out of `repr_ty` range | Rejected | Rejected |
| `Copy` | Always `Copy` | `Copy` iff all payload types are `Copy` and no handwritten `impl Drop` |
| Handwritten `impl Drop` | Prohibited (preserves scalar `Copy` invariant) | Allowed (overrides synthesized `Drop`) |
| Automatic `Drop` / linear | Never linear | Linear if any payload is linear or handwritten `Drop`; drops active variant |
| `==` and `!=` | Always (tag compare) | Structural iff all payload types are `==`-eligible (tag-first, active payload only) |
| `<`, `<=`, `>`, `>=` | Allowed (unsigned discriminant order) | Rejected |
| `@cast(Int, e)` | Allowed (checked conversion) | Rejected (`E0504`; note suggests `@enum_tag(e)`) |
| `@enum_tag(e)` | Allowed (returns `repr_ty`) | Allowed (returns `repr_ty`) |
| `comptime` boundary | Scalar value | Aggregate value (`E0712` if linear/`Drop`; `E0713`–`E0715` on publication) |

### 3.2 Discriminant evaluation, lazy successor, and generic discriminants

- **Default first discriminant (unsigned-integer-backed enums only):** If the first variant omits a discriminant, it gets `0`. Subsequent variants that omit a discriminant get `prev + 1` (e.g., `A = 7; B;` gives `B == 8`). (`enum[TagEnum]` inherits every discriminant from `TagEnum`.)
- **Explicit discriminants:** Untyped integer literals adopt `repr_ty` and are range-checked against `0..=max(repr_ty)` (`E0512`). Typed `comptime` expressions must have exact type `repr_ty` (no implicit narrowing — e.g., `const N: usize` on `enum[u8]` requires `@cast(u8, N)`), and evaluation traps report `E0711`.
- **Lazy implicit successor:** The implicit successor `prev + 1` is computed **only when a variant omits `= expr`**.
  - `A = 255; B = 0;` on `enum[u8]` is **valid** (`B` provides an explicit discriminant).
  - A final `A = 255;` on `enum[u8]` is **valid** (no subsequent variant needs a successor).
  - `A = 255; B;` on `enum[u8]` is **rejected** at `B` with a secondary span pointing to `A` (`DiscriminantOverflow`).
- **Duplicate discriminants:** Rejected with `E0320` (secondary span on earlier variant).
- **Index vs discriminant:** Declaration `index` (`0..variants_len - 1`) and numeric `discriminant` (`v.tag`) are kept strictly distinct across match coverage, drop dispatch, LLVM switches, and `std:meta` reflection.
- **Generic discriminants:** A discriminant expression on a generic `enum` may depend on const generic parameters (`const N: usize`) and is validated per instantiation. Self-referential layout queries (e.g., `type Bad enum[usize] { A = comptime meta.size_of[Bad](); }`) are rejected by the existing comptime cycle detector (`E0701`).

### 3.3 Tag extraction (`@enum_tag`) and structural equality

- **`@enum_tag(e)`:**
  - Accepts an `enum` value `E`, `&E`, or `&!E` (not `error`).
  - Evaluates `e` once and returns its discriminant with exact type `repr_ty` (the unsigned integer repr, or `TagEnum` when declared `enum[TagEnum]`).
  - Is a **read**, not a move: `tag := @enum_tag(e); Drop.drop(e);` is valid for move-only enums. If `e` is an owned temporary (`@enum_tag(make_enum())`), normal temporary cleanup drops it at statement end.
  - Allowed in `comptime`.
  - For payload enums, `@cast(Int, @enum_tag(e))` is the explicit two-step conversion (using existing checked `@cast`, working for both unsigned-int and `TagEnum` reprs).
- **Structural `==` / `!=` on payload enums:**
  - **Eligibility:** A payload enum supports `==`/`!=` iff every payload variant is eligible:
    - Unit variant: always eligible.
    - Single-payload variant `: T`: eligible iff `T` satisfies existing `can_eq(T)` (note: ordinary nominal `struct`s are not `==`-eligible today, so `V: NamedStruct` follows existing `can_eq` rules unless nominal struct `==` is added separately).
    - Inline struct variant `{ f1: T1; ... }`: eligible iff every field `Ti` satisfies `can_eq(Ti)` (fieldwise comparison inside the enum's `==`). Standalone `v.Payload` values do not gain general nominal-struct `==`.
  - Reads both operands without moving them (works on move-only enums whose fields are `==`-eligible, matching tuple/array `==` in `compare.tin`).
  - Compares tags first; only if tags are equal does it compare the active variant's payload fields.
  - **Slice equality (`&Slice[E]`):** `compare.tin`'s scalar fast path applies only to **fieldless** enums; `&Slice[PayloadEnum]` uses element-wise structural `==` when eligible (and rejects otherwise).

### 3.4 Ownership, `Drop`, and matching (by-value and by-borrow)

- **Synthesized `Drop`:** Matches [MEMORY.md](MEMORY.md): a payload enum gets synthesized active-variant `Drop` iff every linear payload supports `Drop`. Fields of an inline struct variant drop in reverse declaration order (matching `struct`).
- **Handwritten `impl Drop`:** Prohibited on fieldless enums (keeping them guaranteed `Copy` scalars). Permitted on payload enums (overrides synthesized `Drop`, making the enum linear even if all payloads are `Copy`). Outside the defining module, `E0453` rejects every consuming pattern and every payload-binding / destructuring borrow pattern (`&e` or `&!e`) on a manual-`Drop` enum so external code cannot bypass the destructor or access/break encapsulated internals; external tag-only reads (`&e is E.Unit`, `@enum_tag(&e)`) remain legal because they inspect only the discriminant. Inside the defining module (including `Drop.drop(self)`), by-value `match self` consumes the enum without re-invoking the outer destructor and transfers drop responsibility for the active variant's linear fields to the arm's bindings.
- **By-value matching (`match e`, `if e is ...`):**
  - **By-value `match`:** Consumes a linear scrutinee on **every** selected arm (including unit and `Copy`-payload arms).
  - **Whole-payload binding (`E.Tuple(p)`, `E.Struct(p)`):** Binds by value (copies if `Copy`, moves if linear).
  - **Inline struct field destructuring (`E.Struct { ... }`):** Permitted on `Copy` payloads (omitting any fields via `..` or `f = _` is allowed), and on linear payloads **iff every linear field is bound** (omitting `Copy` fields via `..` or `f = _` is allowed; omitting any linear field is rejected with `E0516`). All linear fields of the matched variant are moved out atomically when the arm enters — no partial moves leave an enum half-moved.
  - **Tag-only `is`** (`if e is E.A`, `if e is E.A | E.B`) is a **read** and leaves `e` live and unmoved (even for linear enums).
  - **Binding `is`** (`if e is E.Owned(x)` or `if e is (E.Struct { buf, .. })`) on a linear enum consumes `e` on success and preserves `e` live on failure (`else` may still use `e`). Ownership after the `if` follows existing control-flow join rules over **all reachable paths** (for example, if a binding `is` succeeds, a later `&&` conjunct fails, and `else` falls through, `e` is consumed at the join even if `then` diverges). When a binding `is` succeeds and a later `&&` conjunct fails, any bound values with automatic `Drop` are dropped before entering `else` and `e` is already consumed (not usable in `else`); if a bound value is a **manual-drop linear type** (no automatic `Drop`) and a later `&&` conjunct can fail, the expression is rejected (`E0462`).
  - **Match guards (by-value):** On a linear enum, a guard may reference outer locals and `Copy` field bindings, while **linear bindings are not in scope inside the guard** (they become live only in the arm body after the guard succeeds). In addition, the scrutinee and its pending bindings must remain valid (neither moved, reassigned, nor invalidated through an alias) from the tag test through guard evaluation. Consequently, a failed guard never commits a move and leaves the scrutinee intact for subsequent arms.
- **Borrow-matching (`match &e`, `if &e is ...`, `match &!e`, `if &!e is ...`):**
  - Motivated by linear enums stored in collections (e.g., `&Slice[Segment]` in `lib/std/http/pattern.tin` where `segments[i]` cannot be moved out).
  - **Accepted borrow sources & address-based lowering:** Accepts any expression of type `&E` or `&!E`, including an existing reference `r: &E` / `r: &!E`, `&e` / `&!e`, an indexed place `&segments[i]` / `&!segments[i]`, or a borrowed temporary. The scrutinee address is evaluated once, the tag is loaded at `[addr + 0]`, and payload/field projections are computed as `addr + payload_offset (+ field_offset)` while preserving the original borrow root and storage tag/proof.
  - **No reference flattening:** If a variant payload or field has type `&U`, matching `&E` binds `&&U` (never silently stripping a reference layer).
  - **Invalidation vs in-place writes (aligned with [MEMORY.md](MEMORY.md#borrow-checking)):**
    - Tinfold permits `&` and `&!` aliasing on one thread and distinguishes **invalidating writes** from **in-place writes**:
      - **Invalidating (rejected with `E0419` while a projected binding is live):** replacing the whole enum (`e = ...` or `*r = ...`, even with the same tag — tracked via an enum-replacement effect analogous to `ReplaceOptional` through direct writes, indirect stores, and call summaries), growing/reallocating/clearing `e`'s backing container (e.g., `vec.push(&!segments, ...)`), or moving/dropping `e`.
      - **Non-invalidating (allowed):** writing a `Copy` sibling field in place leaves other field addresses valid; replacing `e` *after* the last use of all projected bindings is valid; growing a `VecBuffer` *inside* a variant invalidates element borrows of that buffer without invalidating a borrow of the field slot holding the buffer itself.
  - **Escape (`E0418` / `E0420`):** Returning a projection whose root is frame-local is `E0418`; returning a projection from a caller-owned parameter (`e: &<src>E`) when the function signature supplies the matching storage proof (`-> &<src>Field`) is valid. Storing a projection into a longer-lived owner is `E0420`.
  - **Shared borrow (`&E`):**
    - Never moves `e`; `e` stays live across `match`/`is`.
    - `E.Tuple(p)` binds `p: &T`; `E.Struct(p)` / `@variant(v)(p)` binds `p: &v.Payload`; `E.Struct { a, b = x }` binds `a: &T1`, `x: &T2`.
    - In `match`, omitting any field (including linear fields) via `..`, `f = _`, or `_` is always allowed (nothing is moved); in `is`, §2.3's ban on discard-only forms still applies (use tag-only `&e is E.Struct`).
    - Guards on `&E` may freely read all borrowed bindings.
  - **Mutable borrow (`&!E`):**
    - Never moves `e`; `e` stays live across `match`/`is`.
    - `E.Tuple(p)` binds `p: &!T`; `E.Struct(p)` / `@variant(v)(p)` binds `p: &!v.Payload`; `E.Struct { a, b = x }` binds `a: &!T1`, `x: &!T2` (disjoint fields of the same variant).
    - **Guards on `&!E`:** Guards receive **shared `&` projections** (never `&!`), and the `&!` bindings are created only when the guard succeeds. Any projection stored by a guard into an outer holder remains tracked as a live borrow of `e` (so replacing `*e` in the body triggers `E0419`).
    - **Borrowed binding `is` + `&&` failure:** A failing later `&&` conjunct requires no payload destruction and leaves `e` live (while any projection stored into an outer holder stays borrow-tracked).

---

## 4. Memory layout

Let `tag_size = sizeof(repr_ty)` and `tag_align = alignof(repr_ty)`.

### 4.1 Fieldless enum

```
size  = tag_size
align = tag_align
```
Bytes `[0..tag_size)` hold the unsigned discriminant in native (little-endian arm64) byte order.

### 4.2 Payload enum

```
max_align      = max(tag_align, max_i alignof(payload_i))
max_size       = max_i sizeof(payload_i)
payload_offset = align_up(tag_size, max_align)
size           = align_up(payload_offset + max_size, max_align)
align          = max_align
```

Byte layout:
```
0          tag_size         payload_offset                  size
+----------+----------------+-------------------------------+
|   tag    |    padding     |  active variant payload       |
| (1/2/4/8)|  (if needed)   |  (sized to max_size, aligned) |
+----------+----------------+-------------------------------+
```

- **Uniform `payload_offset`:** Every payload variant begins at `payload_offset`.
- **Inline struct payload layout:** Synthesized as a regular `struct` (fields in declaration order with natural alignment, trailing padding to struct align) and placed at `payload_offset`.
- **Zero-sized payloads:** Follow the exact formula above. Only when *all* payloads have `sizeof == 0` and `align <= tag_align` does `size == tag_size` hold; an enum with both `Empty` (`size 0, align 1`) and `usize` (`size 8, align 8`) still has `payload_offset = 8, size = 16`. A zero-sized payload type still marks `has_payloads = true` and still runs its `Drop` destructor if it implements `Drop`.
- **Padding and inactive tail bytes:**
  - Structural `==`/`!=` checks the tag first and only compares active variant payload fields (never raw `memcmp`).
  - `comptime` static blobs zero-initialize the full `size` bytes before writing the tag and active payload (recursively for nested payload enums).
- **Non-goal (v1):** Niche optimization and packing leading small variant fields into post-tag padding are explicitly deferred; uniform `payload_offset` is the v1 layout contract.

---

## 5. Comptime and `std:meta` integration

### 5.1 Synthesized struct type for inline struct variants

Each inline struct variant `V { f1: T1; f2: T2; }` of `E` synthesizes an internal `struct` `TypeId`:
- **Identity:** Unique per `(enum_decl, variant_index, generic_args)`. Two instantiations `Box[u8].V` and `Box[u16].V` have distinct `TypeId`s and distinct field/variant descriptors (`E0720` if a descriptor from one is used on the other).
- **Diagnostic & reflection name:** Stable name `EnumName.VariantName` (or `EnumName[T].VariantName` for generic instantiations).
- **Visibility & round-tripping:** Constructible via `v.Payload { ... }` wherever `E` is visible (normal visibility rules apply to types appearing in exposed fields). Whole-payload binding `E.Struct(p)` exposes `p: v.Payload`; `@variant(E, v)(p)` is the supported way to wrap a `v.Payload` value back into `E` (including across module boundaries).
- **Struct-literal head support:** `v.Payload { ... }` is explicitly supported in struct-literal head parsing and resolution (alongside `v.Payload` in type positions).
- **Uniform reflection:**
  - `v.has_payload` is `true`, `v.is_struct` is `true`, and `v.Payload` projects to this `TypeKind.Struct` type.
  - A single-payload variant carrying a named struct (`Wrap: Point`) has `v.is_struct == false`, `v.has_payload == true`, and still supports `@fields[v.Payload]()`.
  - Inside `comptime for v in @variants[E]()`:
    - `comptime if v.has_payload { @variant(v)(p) -> { ... } }` binds `p: v.Payload` (or `p: &v.Payload` / `p: &!v.Payload` when matching `&E` / `&!E`).
    - `comptime for f in @fields[v.Payload]() { ... @field(p, f) ... }` (and `@field_mut(p, f)` when matching `&!E`) reflects over every field with zero new reflection intrinsics.
    - `@variant(E, v)(v.Payload { comptime for f in @fields[v.Payload]() { @field(f) = ...; } })` constructs the variant generically.

### 5.2 `std:meta` schema and tag stability

In [lib/std/meta.tin](file:///Users/vlad/src/tinfold/lib/std/meta.tin):
- **Tag stability:** Preserve surviving `TypeKind` numeric values (`Enum = 5`, leave `6` unused/reserved, `Error = 7`, ...), and preserve surviving `TypeDetail` discriminants explicitly (`Enum: EnumInfo = 5; Error: ErrorInfo = 7; ...`). (`EnumInfo` and `EnumVariantInfo` themselves change layout, so the stability guarantee is specifically numeric tag stability.)
- **Layout-driven `TypeDetail` writer:** Update `meta_info.tin` so the `TypeDetail` blob writer reads `tag_size`, discriminant value, `payload_offset`, and `align` from `TypeDetail`'s actual `EnumDef` layout rather than hardcoding offsets.
- **Unified `EnumInfo` and `EnumVariantInfo`:**

```tin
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
```

- `error` types keep `TypeDetail.Error` (`ErrorInfo`) and unit-variant `@variants` descriptor behavior (`v.has_payload == false`, `v.is_struct == false`).
- **Typed tag enum in `std:meta` and `TypeDetail` transition:**
  - When declared `type JsonNode enum[JsonKind] { ... }`, `EnumInfo.repr` is `meta.type_id[JsonKind]()` (a `TypeKind.Enum` with `has_payloads == false`), and each variant's `discriminant` is inherited from `JsonKind`.
  - In **Stage 1** (before the `std:meta` schema switch), `meta.type_info[E]()` on a typed-tag payload enum reports `TypeDetail.Enum` using the old `EnumInfo` schema with `EnumInfo.repr == meta.type_id[TagEnum]()`.
  - In **Stage 2** (atomic schema switch), both `TypeKind.Union` (leaving numeric `6` unassigned/reserved in `TypeKind`) and `TypeDetail.Union` are removed together, and `TypeDetail` is declared `pub type TypeDetail enum[TypeKind] { ... }` (1-to-1 bijection with the surviving `TypeKind` variants). Any transitional `union` declarations still accepted during Stage 2 reflect as `TypeKind.Enum` / `TypeDetail.Enum` (`has_payloads = true` if any variant has a payload) until Stage 3 removes `union`. The `meta_info.tin` writer always derives the physical tag from the matched variant's actual `EnumDef` discriminant (including when variant declarations are intentionally reordered).
- `@variants[T]()` accepts `enum` and `error` (`E0722` otherwise; `E0722` wording updated once `union` is removed).
- Variant descriptor properties: `v.name`, `v.index`, `v.tag`, `v.has_payload`, `v.is_struct`, `v.Payload` (valid only when `v.has_payload` is `true`).

### 5.3 Comptime evaluation rules

- Fieldless `enum` crosses the `comptime` boundary as a scalar integer of width `sizeof(repr_ty)`.
- Payload `enum` crosses the `comptime` boundary as an aggregate byte blob (`EnumLayout` query):
  - Ordinary `comptime` return rejects linear/`Drop` payload enums with `E0712`.
  - Static publication (`meta.publish_value` / `meta.publish_slice`) additionally enforces `E0713` (mutable reference), `E0714` (non-static borrow), and `E0715` (callable object).
- `comptime` discriminants and `@enum_tag(e)` work in `comptime`.

---

## 6. Diagnostics

### 6.1 Reused diagnostic codes

| Code | Trigger on unified `enum` |
| --- | --- |
| `E0306` | Invalid `enum` repr (note updated: must be an unsigned integer type or, on a payload `enum`, a fieldless `enum`) |
| `E0309` | Duplicate trait `impl` for an `enum` |
| `E0320` | Duplicate discriminant value on two variants |
| `E0410` | Unknown variant on `enum` |
| `E0418` / `E0420` | Borrowed payload binding from `match &e` / `&!e` escaping frame or stored in longer-lived owner |
| `E0419` | Mutating/reassigning `e` or growing its backing container while a borrowed payload binding from `match &e` / `&!e` is live |
| `E0453` | Consuming or borrow-matching destructure of a manual-`Drop` enum outside its defining module |
| `E0462` | Pending manual-drop linear value on early exit during staged inline struct variant init, or manual-drop binding in `is` followed by a fallible `&&` conjunct |
| `E0504` | `@cast(Int, e)` on payload `enum` (with note suggesting `@enum_tag(e)`) |
| `E0505` | Wrong variant payload arity (e.g., `E.Unit()`, `E.Tuple(a, b)`) |
| `E0506` | Missing field in inline struct variant literal or pattern without `..` (pattern-specific text/span) |
| `E0507` | Duplicate field in inline struct variant literal or pattern (pattern-specific text/span) |
| `E0508` | Non-exhaustive `match` on `enum` |
| `E0509` | Duplicate `match` arm on `enum` |
| `E0512` | Out-of-range integer literal in explicit discriminant |
| `E0516` | Unbound owned linear payload or wildcard/`..`/`f = _`/OR-pattern discarding an owned linear payload |
| `E0701` | Cyclic `comptime` discriminant dependency (e.g. querying `meta.size_of[Bad]()`) |
| `E0711` | `comptime` trap while evaluating discriminant expression |
| `E0712` | Linear/`Drop` payload `enum` crossing `comptime` boundary |
| `E0713`–`E0715` | Static publication of payload `enum` containing `&!`, non-static borrow, or callable |
| `E0720` | Field or variant descriptor used on wrong type or different generic instantiation |
| `E0722` | `@variants[T]()` on non-sum type (updated once `union` is removed) |

### 6.2 New diagnostics (exact codes assigned during implementation and synced to `DIAGNOSTICS.md`)

- **Implicit discriminant overflow:** auto-increment past `max(repr_ty)` (primary span on implicit variant, secondary span on previous variant).
- **Generic `repr_ty`:** enum repr referencing a generic type parameter.
- **Empty `enum {}` / empty inline struct variant `Foo {}`:** reject with note suggesting at least one variant / unit variant `Foo;`.
- **`priv` on inline struct variant field:** reject with clear message.
- **`impl Drop` on fieldless `enum`:** reject (preserving scalar `Copy` guarantee).
- **Ordering (`<`, `<=`, `>`, `>=`) on payload `enum`:** reject as non-ordered type.
- **Wrong constructor/pattern form:** e.g. `E.Struct(p)` in ordinary construction, `E.Tuple { a = 1 }`, `E.Unit { .. }`.
- **Struct pattern errors:** unknown field name in pattern, misplaced or repeated `..`.
- **Unavailable `v.Payload`:** accessing `v.Payload` on a unit variant outside `comptime if v.has_payload`.
- **Typed tag enum (`enum[TagEnum]`) errors:** missing variant from `TagEnum`, extra variant not in `TagEnum`, explicit `= expr` discriminant on a `TagEnum`-backed enum, or `enum[TagEnum]` on a fieldless enum.
- **Binding OR-pattern errors:** mismatched binding name set across alternatives, or mismatched resolved binding type for the same name across alternatives.
- **Linear binding in match guard:** referencing a linear payload binding inside a by-value match guard.

---

## 7. LSP and editor integration (`tinfold-lsp`)

Unified enums and inline struct variants must work end-to-end in `compiler/src/ide/` and `tools/lsp/` (see [LSP.md](LSP.md)):

### 7.1 `IdeIndex` and parser recovery (`compiler/src/ide/`, `compiler/src/syntax/`)
- **Definitions (`index.tin`, `record.tin`):**
  - Record each inline struct variant's fields as `DefKind.Field` entries whose `parent_def` is the `DefKind.EnumVariant` entry (mirroring `Struct` → `Field`).
  - Keep `DefKind.Union` / `DefKind.UnionVariant` only while the transitional `union` keyword exists (Stages 1–2); remove them in Stage 3.
- **References & types (`record.tin`):**
  - Record `RefEntry` spans for enum heads and variant selectors in `E.V`, `E.V(x)`, `E.V { ... }`, `pkg.E[T].V { ... }`, `match` arms (including bare `V`/`V(p)`), and `is` patterns (including `is (E.V { ... })`).
  - Record `RefEntry` spans for inline struct variant field names in both literals (`E.V { ok = 1 }`) and patterns (`E.V { ok = a }`) pointing to their `DefKind.Field` definitions.
  - **Punned token dual identity (`{ ok }`):** In a literal `{ ok }`, the shared token records both its `DefKind.Field` reference and its `Local` read reference; in a pattern `{ ok }`, it records both its `DefKind.Field` reference and its binding `Local` declaration.
  - **OR-pattern logical local identity:** Equivalent bindings across alternatives of a binding OR-pattern (`E.A(x) | E.B(x)` or `E.A { start, len } | E.B { start, len }`) are indexed as one logical local so renaming `x` from the arm body updates every alternative while preserving each variant's field names (e.g., `{ a = x }` → `{ a = new_x }`, and punned `{ x }` → `{ x = new_x }`, following §7.3's pun-safe rename rule).
  - Record `ExprType` entries for destructured field bindings (`ok`, `e` → resolved field type, distinguishing `T`, `&T`, and `&!T` under borrow-matching), whole-payload bindings (`p` in `E.V(p)` → synthesized `EnumName.VariantName` struct type or `&`/`&!` thereof, anchored to the original variant `DefKind.Field` defs for navigation), and `@enum_tag(e)` (concrete nominal `TagEnum` or unsigned `repr_ty`).
- **Delimiter-aware recovery (`syntax/parser.tin`):**
  - Recover cleanly inside incomplete inline struct variant declarations (`V { x: `), incomplete inline struct variant literals (`E.V { |` and `E.V { ok = `), and incomplete parenthesized `is` patterns (`if e is (E.V { `) so live diagnostics and field completions keep working while typing.

### 7.2 Precise auto-completion (`tools/lsp/completion_ctx.tin`, `dot_completion.tin`, `meta_completion.tin`)
Auto-completion must classify the **enclosing syntactic context before handling `.`** so every suggested completion is valid syntax for the cursor's exact position:

- **Trigger characters & edit contract:**
  - Keep existing server `triggerCharacters` (`.`, `@`, `"`, `/`); completions after `[`, `{`, and spaces are served on explicit invocation or editor-side triggering.
  - Negotiate `completionItem.snippetSupport`: emit `insertTextFormat = 2` snippets when supported, and plain-text fallbacks without `$1`/`$0` when unsupported.
  - Deduplication key includes distinct forms (or uses distinct labels such as `E.Struct` vs `(E.Struct { ... })`, and `E.Unit` vs `Unit`) so `dot_completion.tin` never drops an alternate form.
  - Accepting a completion with an existing trailing delimiter (`(`, `{`, `)`, or `->`) preserves delimiters without duplicating them.
- **Enum repr position (`type E enum[|]`):** Suggest only valid unsigned repr types (`u8`, `u16`, `u32`, `u64`, `usize`), visible transparent aliases to unsigned integer types, and (while the enum body is incomplete or has payloads) visible fieldless `enum`s (including through module aliases); once the body is known to be fieldless, exclude fieldless `enum`s. Never suggest `bool`, signed integers, floats, structs, or payload enums.
- **Context-sensitive dot completion on enum type (`E.|`, `pkg.E[T].|`):**
  - Lists `DefKind.EnumVariant` children (`CompletionItemKind.EnumMember = 20`) and associated `TraitFun`/`ImplFun` members, showing variant payload and explicit discriminant in `detail` (`Unit`, `: T`, `{ f1: T1; f2: T2; }`, `= N`).
  - Insertion form depends on the enclosing context:
    - **Expression context:** `Unit` (never `Unit()`), `Tuple($1)`, `Struct { f1 = $1, f2 = $2 }`.
    - **`match` arm pattern context:** `Unit -> { $0 }`, `Tuple(${1:val}) -> { $0 }`, `Struct { f1, f2 } -> { $0 }` (and `Struct(${1:val}) -> { $0 }`).
    - **Bare `is` context (`if e is E.|`):** tag-only `Struct` (never unparenthesized `Struct { ... }`), plus a separate item with a `textEdit` replacing the entire pattern head `E.|` with `(E.Struct { f1, f2 })`.
    - **Parenthesized `is` context (`if e is (E.|)`):** `Struct { f1, f2 }` without double-parenthesizing.
    - **OR-pattern context (`if e is E.A | E.|` or `match e { E.A(x) | E.| }`):**
      - After a **tag-only** alternative: tag-only selector only (excluding variants whose owned linear payload would be discarded in consuming `match`).
      - After a **binding** alternative: only variants that can produce the established binding names and resolved types (including borrow mode `&T`/`&!T`), inserting required field renames (`f = x`) and adding/preserving outer parentheses around the entire `is` pattern when an inline struct alternative is present.
  - On an enum **value** (`e.|`), never suggests variants (only `ImplFun` methods, preserving `is_type_receiver`).
- **`match` arm completion (`match e { | }`):**
  - Resolves scrutinee `e`'s enum type (`find_scrutinee_type_def`) and filters by coverage scoped to the current `match`:
    - Only earlier **unguarded** arms cover a variant (a guarded arm leaves the variant available; an earlier valid unguarded wildcard `_` suppresses all remaining named variants).
    - Compares resolved variant identities so `V` and `pkg.E.V` count as the same variant.
    - When generated `comptime` arms cannot be expanded during recovery, stays conservative and keeps uncertain candidates.
  - Emits variant-kind-aware arm snippets: unit (`E.Unit -> { $0 }` and bare `Unit -> { $0 }`), single-payload (`E.Tuple(${1:val}) -> { $0 }` and bare `Tuple(${1:val}) -> { $0 }`), and inline struct (**qualified only**, never bare `V { ... }`: `E.Struct { f1, f2 } -> { $0 }` and `E.Struct(${1:val}) -> { $0 }`).
  - In `match` OR patterns (`P1 | |`): after a tag-only alternative, excludes variants whose owned linear payload would be discarded (`E0516`); after a binding alternative, offers only variants compatible with the established binding names and resolved types (including `&T`/`&!T` borrow mode), inserting field renames when needed.
- **`is` pattern completion (`if e is |`, `if e is (|)`, `if e is P1 | |`):**
  - Resolves scrutinee `e`'s enum type (and borrow mode `&E`/`&!E`):
    - After bare `e is |`: suggests `E.Unit`, `E.Tuple(${1:val})`, tag-only `E.Struct`, and parenthesized `(E.Struct { f1, f2 })`.
    - Inside `e is (|)`: suggests `E.Struct { f1, f2 }` without double-parenthesizing.
    - After `e is P1 | |`: for tag-only `P1`, suggests remaining tag-only variants; for binding `P1`, suggests only variants compatible with `P1`'s binding names and resolved types (preserving or adding outer parens when any alternative has `{ ... }`).
- **Inline struct variant literal field completion (`E.V { | }`, `pkg.E[T].V { | }`, `v.Payload { | }`):**
  - Scoped to the **current brace level** (nested initializers and commas inside call arguments do not confuse field-name vs field-value position).
  - In **field-name** position: resolves the `EnumVariant` (or descriptor's resolved `v.Payload` struct) before `{`, scans already-set fields at the current brace level, and suggests **only unset** `DefKind.Field` children (never unrelated locals, keywords, or other variants' fields).
  - In **field-value** position (`E.V { f = | }`): switches to expression completion (locals, functions, and expected-type enum variants spelled so they resolve from the current module, including imported module aliases).
- **Inline struct variant pattern field completion (`E.V { | } ->`, `if e is (E.V { | })`):**
  - Scoped to the current brace level; after a trailing `..`, emits **no** more field suggestions.
  - Suggests **only unmentioned** `DefKind.Field` children plus trailing `..` iff `..` is not yet present and all remaining unmentioned fields (using substituted field types) may be omitted under §3.4's ownership rule.
- **Whole-payload dot completion (`p.|` for `E.V(p)` / `@variant(v)(p)`):**
  - `p` carries the synthesized `EnumName.VariantName` struct type with substituted generic field types, suggesting its `DefKind.Field` children while keeping go-to-def/references anchored to the original variant field declarations.
- **Comptime / `std:meta` completion (`meta_completion.tin`):**
  - On `@variants[E]()` descriptor `v.`: suggests `name`, `index`, `tag`, `has_payload`, and `is_struct` in value position; suggests `Payload` in type position / `v.Payload {` head when the descriptor is known to carry a payload (conservatively omitting `Payload` for unit-only enums and outside `comptime if v.has_payload` on mixed enums).
  - In `@`-intrinsic position: includes `@enum_tag` (`(e: E | &E | &!E) -> repr_ty`).
  - Switches `std:meta` completions (`EnumInfo.has_payloads`, `EnumVariantInfo.payload`/`is_struct`; removes `UnionInfo`/`UnionVariantInfo`/`TypeKind.Union`/`TypeDetail.Union`) atomically in Stage 2.

### 7.3 Hover, navigation, signature help, and symbols (`tools/lsp/navigation.tin`, `signature.tin`)
- **Hover:**
  - Enum name: `type Name[T] enum[u8]` (repr and variant summary).
  - Variant name (decl or usage): full variant signature (`E.V`, `E.V: T`, `E.V { f1: T1; ... }`, plus explicit/non-sequential discriminant `= N`).
  - Inline struct field (decl, literal, or pattern): `field: Type` (parent `E.V`); on a punned `{ ok }` token, shows both field and local/binding type.
  - Destructured bindings (`ok`, `e`) and whole-payload binding (`p`): resolved type (explicitly distinguishing `T`, `&T`, and `&!T` under borrow-matching; for `p`, showing the synthesized struct's fields).
  - `@enum_tag(e)`: concrete return type (nominal `TagEnum` or unsigned `repr_ty`).
- **Go-to-definition (`textDocument/definition`):**
  - Jumps from variant selectors and explicit field names (`ok = ...`) to their `EnumVariant` / `Field` declarations.
  - On a punned token `{ ok }`: in a literal, jumps to the read `Local` declaration; in a pattern, jumps to the variant's `DefKind.Field` declaration.
- **Find references & rename (`textDocument/references`, `textDocument/rename`):**
  - Variant rename updates declaration, all constructors, `match` arms (including bare `V`/`V(p)`), and `is` patterns.
  - **Pun-safe field & local rename:**
    - Renaming the **field** declaration `ok` → `ready` rewrites both literal `{ ok }` and pattern `{ ok }` to `{ ready = ok }`, preserving the local/binding name and all local uses.
    - Renaming the **local or pattern binding** `ok` → `value` rewrites both literal `{ ok }` and pattern `{ ok }` to `{ ok = value }` and updates all local uses (without renaming the field declaration or other variants' fields).
- **Document symbols (`textDocument/documentSymbol`):** Nested hierarchy `Enum` (`SymbolKind.Enum = 10`) → `EnumVariant` (`SymbolKind.EnumMember = 22`) → inline `Field` (`SymbolKind.Field = 8`).
- **Signature help (`tools/lsp/signature.tin`):** Shows payload type `T` inside `E.Tuple(|)` and `(e: E | &E | &!E) -> repr_ty` inside `@enum_tag(|)`.

---

## 8. Staged migration and self-hosting plan

Each stage must build cleanly and pass `scripts/selfhost.sh` + `scripts/diagnostics-coverage.sh`:

1. **Stage 0 — Compatibility audit:**
   - Inventory all unit-only `union`s (verifying none rely on lacking `<`/`@cast`), existing unit constructor spellings, generic unions, and `std:meta` consumers (`TypeKind.Union`, `TypeDetail.Union`, `UnionInfo`) before changing behavior.
2. **Stage 1 — Unified `enum` syntax & checker + transitional `union`:**
   - Implement unified `enum` (optional `[repr_ty]`, single/inline-struct payloads, `@enum_tag`, parenthesized `is` destructuring, `v.Payload { ... }`, unified `EnumDecl`/`EnumDef`) in `compiler/src/` while keeping `union` as a transitional keyword preserving unit-only `union` behavior until Stage 2.
   - Update formatter (`compiler/src/format/`), lint (`compiler/src/lint/`), IDE/LSP (`compiler/src/ide/`), intrinsic tables (`compiler/src/tables/`), tree-sitter grammar, and Zed syntax highlighting.
   - Keep `std:meta`'s existing public `EnumInfo` schema untouched in Stage 1 so existing reflection consumers and fixtures remain green: for new payload enums in Stage 1, `meta.type_info[E]()` reports `TypeDetail.Enum` with the existing `repr`, variant names, discriminants, and indices, while compiler-level `@variants[E]()` descriptors expose `v.Payload` and `v.is_struct` immediately. The new `EnumInfo`/`EnumVariantInfo` schema and raw `TypeDetail` tag assertions land atomically in Stage 2.
   - Update `docs/LANGUAGE.md`, `docs/MEMORY.md`, and `docs/DIAGNOSTICS.md` for the new `enum` contract.
3. **Stage 2 — Atomic `std:meta` switch & `union` → `enum` migration:**
   - Switch `lib/std/meta.tin` (`EnumInfo`/`EnumVariantInfo`, preserved `TypeKind`/`TypeDetail` tags) and `compiler/src/check/meta_info.tin` atomically with all reflection consumers and fixtures.
   - Migrate `compiler/src/`, `lib/`, and `evals/` from `union` to `enum` (adding only the corresponding accepting paths to the Rust seed `bootstrap/src/` as `compiler/src` and `lib/std` adopt them, with positive `evals/bootstrap/enums/` cases).
   - Update `docs/COMPTIME.md`.
4. **Stage 3 — Remove `union` keyword:**
   - Remove `union` (`KwUnion`) and transitional handling from both the Tinfold compiler and the Rust seed, update `E0722`, and remove `union` from reference docs.
5. **Stage 4 (separate follow-up) — Refactor `TypeRef`:**
   - Convert [TypeRef](file:///Users/vlad/src/tinfold/compiler/src/syntax/asttype.tin#L5-L39) from its 168-byte 20-bool flat struct to a ~64-byte unified `enum` with inline struct variants (and add any remaining inline-struct seed paths required by `compiler/src`), measuring memory and self-hosting performance independently.

---

## 9. Eval plan

Cases live in `evals/mainline/enums/` (positive, negative, and exact `diag_*`) and `evals/bootstrap/enums/` (positive seed cases). All diagnostic fixtures are synced with [DIAGNOSTICS.md](DIAGNOSTICS.md) and checked by `scripts/diagnostics-coverage.sh`.

### A. Declaration, discriminants, and representation (`evals/mainline/enums/`)

Positive:
- `enum_fieldless_default_u8`: omitted `[repr]` defaults to `u8`, auto-numbered `0, 1, 2`, `@cast(u8, v)`, `<` ordering, `meta.size_of` == 1.
- `enum_explicit_reprs`: `enum[u8]`, `enum[u16]`, `enum[u32]`, `enum[u64]`, `enum[usize]` (and transparent type alias repr); verifies `meta.size_of` and `meta.align_of`.
- `enum_discrim_max_and_reset`: `A = 255; B = 0;` and final `A = 255;` on `enum[u8]` succeed; `A = 7; B;` yields `B == 8`.
- `enum_sparse_wide_tags_copy`: `enum[u16]` copyable payload enum with sparse, non-monotonic discriminants (`A = 1000; B: usize = 3; C { x: u8; y: u16; } = 500;`) exercised through construction, `is`, `match`, `comptime for` match arms, `@enum_tag`, `meta.type_info`, and `meta.publish_value`.
- `enum_sparse_wide_tags_drop`: `enum[u16]` payload enum with sparse, non-monotonic discriminants whose variants hold distinct `Drop` payloads printing distinct output, verifying active-variant drop dispatch uses discriminants (not declaration indices) without truncation.
- `enum_comptime_discriminants`: `comptime` expressions for discriminants on both fieldless and payload enums, including const-generic-dependent discriminants (`@cast(u8, N)`).
- `enum_typed_tag_repr`: reordered sparse `u16` `TagEnum` (`type Node enum[SparseTag] { ... }`, including through a transparent type alias) — exercises native and `comptime` construction, typed `@enum_tag(n)` matching, checked `@cast(usize, @enum_tag(n))`, active `Drop` dispatch, `v.index` vs `v.tag`, `meta.size_of`/`align_of`, `EnumInfo.repr == meta.type_id[SparseTag]()` (in both Stage 1 and Stage 2), and verifies two payload enums sharing `SparseTag` remain distinct nominal types.
- `enum_generic_and_const_generic`: `Maybe[T]` and `SmallBuf[const N: usize]` with unit, single-payload, and inline struct variants.

Negative (`diag_*` exact stderr):
- `diag_enum_empty`: `type E enum {}` rejected.
- `diag_enum_bad_repr_bool`, `diag_enum_bad_repr_signed`, `diag_enum_bad_repr_generic`, `diag_enum_bad_repr_payload_enum`: `enum[bool]`, `enum[i8]`, `type E[T] enum[T]`, and `enum[PayloadEnum]` rejected (`E0306` / generic repr error).
- `diag_enum_tag_enum_missing_variant`, `diag_enum_tag_enum_extra_variant`, `diag_enum_tag_enum_explicit_discrim`, `diag_enum_tag_enum_on_fieldless`: bijection and explicit-discriminant checks on `enum[TagEnum]`.
- `diag_enum_dup_discrim`: duplicate explicit or explicit+auto discriminant (`E0320`).
- `diag_enum_discrim_overflow_literal`: `A = 256;` on `enum[u8]` (`E0512`).
- `diag_enum_discrim_overflow_comptime`: `A = comptime (@cast(u8, 200) + @cast(u8, 100));` on `enum[u8]` (`E0711`).
- `diag_enum_discrim_overflow_auto`: `A = 255; B;` on `enum[u8]` (primary span on `B`, secondary span on `A`).
- `diag_enum_discrim_cycle`: `type Bad enum[usize] { A = comptime meta.size_of[Bad](); }` (`E0701`).
- `diag_enum_empty_struct_variant`: `Foo {}` rejected.
- `diag_enum_priv_variant_field`: `Foo { priv x: u8; }` rejected.
- `diag_enum_fieldless_drop`: `impl Drop for Color` rejected.
- `diag_enum_payload_order`: `<` on payload enum rejected.
- `diag_enum_payload_cast`: `@cast(u8, payload_enum)` rejected (`E0504` suggesting `@enum_tag`).

### B. Construction, pattern matching, `is`, and formatter

Positive:
- `enum_unit_bare`: `E.Unit` construction, `match` (both `E.Unit` and bare `Unit`), and `is`.
- `enum_struct_variant_init_and_match`: named fields, punning, generic head `pkg.E[T].V { ... }`, qualified struct-vs-variant precedence, full destructuring, renamed fields (`{ ok = a, err = b }`), explicit discard (`{ ok = _, err }`), partial destructuring (`{ ok, .. }`), and whole-payload binding (`E.Result(r)`).
- `enum_is_disambiguation`: verifies competing parses — `if e is E.Struct { ... }` (tag-only test + `if` body), `if e is (E.Struct { x, .. }) { ... }` (destructuring), `&&` chaining, expression `if`, and `match (E.Struct { x = 1 }) { ... }` — plus `tinfold fmt` round-trip check.
- `enum_is_or_patterns`: tag-only `e is E.A | E.B` and binding OR patterns (`Expr.Try(u) | Expr.Must(u) -> ...`, `JsonNode.Array { start, len } | JsonNode.Object { start, len } -> ...`, reordered fields with different offsets `A { a = x, b = y } | B { b = y, a = x }`, parenthesized `if n is (E.A { x, .. } | E.B(x)) { ... }`, borrowed `&E` OR-pattern exercising joined borrow origins, and move-only guarded OR-pattern falling through to a later arm with exactly one destruction).
- `enum_structural_eq`: `==` and `!=` on payload enums (including move-only enums whose fields support `==`) and `&Slice[PayloadEnum]` (same-tag/different-payload elements, verifying scalar fast path is not misapplied).
- `enum_tag_read_and_temp`: `tag := @enum_tag(e); Drop.drop(e);` on a move-only enum, `&e`/`&!e` tag reads, and `@enum_tag(make_linear())` temporary cleanup verified with `--mem-hooks`.
- `enum_same_as_explicit_struct`: `same_as=` comparing behavioral parity of an inline struct variant against a single-payload named `struct` variant.

Negative (`diag_*` exact stderr):
- `diag_enum_unit_parens`: `E.Unit()` (`E0505`).
- `diag_enum_struct_missing_field_lit`, `diag_enum_struct_missing_field_pat` (`E0506`).
- `diag_enum_struct_dup_field_lit`, `diag_enum_struct_dup_field_pat` (`E0507`).
- `diag_enum_struct_unknown_field_pat`: unknown field in pattern.
- `diag_enum_struct_bad_rest`: misplaced or repeated `..` in pattern.
- `diag_enum_wrong_ctor_form`: `E.Struct(p)` in runtime construction, `E.Tuple { a = 1 }`, `E.Unit { .. }`.
- `diag_enum_or_binding_mismatch_names`, `diag_enum_or_binding_mismatch_types`, `diag_enum_or_dup_binding_in_alt` (`E0402`), `diag_enum_or_dup_variant` (`E0509`): binding OR-pattern well-formedness errors.
- `diag_enum_match_non_exhaustive` (`E0508`), `diag_enum_match_dup_arm` (`E0509`).

### C. Ownership and `Drop`

Positive:
- `enum_linear_payload_drop`: inline struct variant holding `VecBuffer[u8]` (logged with `--mem-hooks`); verifies active variant drops in reverse field order on scope exit, reassignment, and early `?`; inactive variants do not drop.
- `enum_linear_match_full_destruct`: atomically moving all linear fields out of an inline struct variant (while omitting a `Copy` field via `..` / `f = _`) without double-drop; also verifies unit arm consumes the linear enum.
- `enum_linear_staged_init_early_exit`: early `?` while constructing an inline struct variant drops already-initialized linear fields cleanly (verified with `--mem-hooks`).
- `enum_linear_tag_only_is`: `if e is E.Owned { ... }` and `if e is E.A | E.B { ... }` leave `e` live and unmoved.
- `enum_linear_binding_is_join`: `if e is (E.Struct { buf, .. }) { ... } else { /* e still live */ }` and `&&` conjunct failure cleanup (verifies bound `buf` drops before `else`).
- `enum_linear_guard_failure`: failing match guard (using outer local / `Copy` field) leaves the linear scrutinee unmoved so a subsequent arm consumes it cleanly.
- `enum_manual_drop_internal`: handwritten `impl Drop for HandleEnum` destructuring `self` inside the defining module without re-invoking the outer destructor.
- `enum_zst_payload_drop`: zero-sized struct payload implementing `Drop` runs its destructor when the active variant drops.
- `enum_borrow_match_shared`: `match &seg`, `match r` (existing `r: &E`), `if &seg is ...` on linear `Segment` inside `&Slice[Segment]`, returning a projected `&<src>Field` from a caller-owned `e: &<src>E` parameter, non-flattening of a reference-typed field (`&U` → `&&U`), external tag-only `&e is E.Unit` / `@enum_tag(&e)` on a manual-`Drop` enum, sibling `Copy` field in-place write, and replacing `e` after last use of all projections.
- `enum_borrow_match_mut`: `match &!e` / `match &!segments[i]` binding `&!T` and disjoint `&!Field`s on an inline struct variant, mutating payload fields in place, guard on `&!e` receiving shared `&` projections while body gets `&!`, borrowed binding `is` with failing `&&` conjunct, and `comptime for v in @variants[E]()` with `@field_mut(p, f)` directly on `&!v.Payload`.

Negative (`diag_*` exact stderr):
- `diag_enum_borrow_match_invalidated`: replacing `e` directly, replacing `*r` through a helper call (call summary), growing `VecBuffer[E]` while a projection from `&v[i]` is live, storing a `@field_mut(p, f)` projection in a holder and replacing `e`, or storing a guard projection into an outer holder and replacing `*e` in the body (`E0419`).
- `diag_enum_borrow_match_escape`: returning a borrowed payload binding from a frame-local `&e` (`E0418`) or storing it in a longer-lived owner (`E0420`), plus wrong-instantiation `@field_mut(p, f)` (`E0720`).
- `diag_enum_linear_discard`: `E.Tuple(_)`, `E.Struct(_)`, `E.Struct { .. }`, or OR pattern discarding an owned linear payload (`E0516`).
- `diag_enum_linear_partial_destruct`: omitting a linear field via `..` or `f = _` in an inline struct pattern (`E0516`).
- `diag_enum_linear_guard_use`: referencing a linear payload binding inside a match guard.
- `diag_enum_linear_guard_consume_scrutinee`: a match guard attempting to move, reassign, or invalidate the original scrutinee (e.g. returning `false` after consuming it).
- `diag_enum_linear_is_and_else_use`: using `e` in `else` after a binding `is` succeeded and a later `&&` conjunct failed (plus join-after-diverging-`then` case).
- `diag_enum_linear_is_and_manual_drop`: binding a manual-drop linear payload in `is` followed by a fallible `&&` conjunct (`E0462`).
- `diag_enum_is_discard_rejected`: discard-only `e is E.Tuple(_)` / `e is (E.Struct { .. })` rejected in `is`.
- `diag_enum_manual_drop_external_match`: external consuming match (unit, wildcard, tuple, inline destruct, `@variant`) on a manual-`Drop` enum (`E0453`).
- `diag_enum_linear_manual_drop_early_exit`: early `?` during inline struct variant init with a pending manual-drop linear value (`E0462`).

### D. Memory layout and deterministic bytes

Positive:
- `enum_layout_fieldless`: `meta.size_of` / `meta.align_of` for `u8` (1/1), `u16` (2/2), `u32` (4/4), `u64` (8/8), `usize` (8/8).
- `enum_layout_payload_alignment`:
  - `enum[u8] { A; B: u8; }` → 2 / 1.
  - `enum[u8] { A; B: usize; }` → 16 / 8 (`payload_offset = 8`).
  - `enum[u16] { A; B: u8; }` → 4 / 2 (`payload_offset = 2`).
  - `enum[u8] { A; B { x: u8; y: usize; }; }` → 24 / 8.
  - `enum[u8] { A; B: Empty; }` → 1 / 1, `has_payloads == true`.
  - `enum[u8] { A; B: Empty; C: usize; }` → 16 / 8.
- `enum_comptime_deterministic_bytes`: publishes values of a nested payload enum (active small variant leaving padding + inactive tail bytes) via `meta.publish_value` and asserts every padding/tail byte is zero directly.

### E. Comptime and `std:meta` reflection

Positive:
- `enum_comptime_eval_and_publish`: fieldless and payload enums (including inline struct variants and sparse tags) constructed, matched, and `@enum_tag`'d in `comptime`, then published via `meta.publish_value` / `meta.publish_slice`.
- `enum_meta_info_unified`: `meta.type_info[E]()` checks `TypeKind.Enum == 5`, preserved `TypeKind.Error == 7`, raw `TypeDetail` tags for `Enum` (5) and `Error` (7), `EnumInfo { repr, has_payloads, variants }`, `EnumVariantInfo { name, discriminant, payload, is_struct, index }` (covering both `payload == none` and `payload == some`), and `v.is_struct == false` on a single-payload named struct variant (which still supports `@fields[v.Payload]()`).
- `enum_meta_variants_and_fields`: generic formatter using `comptime for v in @variants[E]()` + `comptime if v.has_payload` + `comptime if v.is_struct` + `comptime for f in @fields[v.Payload]()` + `@field(p, f)`.
- `enum_meta_construct_struct_variant_cross_module`: generic round-trip across a module boundary (`E.Struct(p)` → `@variant(E, v)(p)` and `@variant(E, v)(v.Payload { comptime for f in @fields[v.Payload]() { @field(f) = ...; } })`).

Negative (`diag_*` exact stderr):
- `diag_enum_comptime_linear_boundary`: linear payload `enum` crossing `comptime` boundary (`E0712`).
- `diag_enum_comptime_publish_non_static`: publishing a payload `enum` holding `&!`, non-static borrow, or callable (`E0713`–`E0715`).
- `diag_enum_meta_payload_on_unit`: accessing `v.Payload` on a unit variant outside `comptime if v.has_payload`.
- `diag_enum_meta_foreign_field_descriptor`, `diag_enum_meta_foreign_variant_descriptor`: using a field or variant descriptor from `Box[u8]` on `Box[u16]` (`E0720`).
- `diag_enum_meta_match_non_exhaustive` (`E0508`), `diag_enum_meta_match_dup_arm` (`E0509`).

### F. Rust seed (`evals/bootstrap/enums/`)

Positive cases added as `compiler/src` and `lib/std` adopt each feature:
- `enum_fieldless_repr`: `enum[u8]` / `enum[u16]` with discriminants, `@cast`, `<`.
- `enum_payload_basic`: unit + single-payload + inline struct variants, construction, destructuring `match`, `..`, and `is` (tag-only and parenthesized destructuring).
- `enum_generic`: generic `enum` instantiation and matching.
- `enum_comptime_variants`: `@variants` + `@fields` over inline struct variants.
### G. LSP integration tests (`tools/lsp/test_lsp.py`, `tools/lsp/test_completion_audit.py`)

- `test_enum_document_symbols`: verifies `Enum` → `EnumVariant` → inline `Field` symbol hierarchy.
- `test_enum_hover`: hover on enum repr, unit/tuple/inline-struct variants (with explicit discriminants), inline fields, punned `{ ok }` tokens, destructured bindings, whole-payload `E.V(p)`, and `@enum_tag`.
- `test_enum_definition_and_references`: go-to-definition and find-references from `E.V { ok = 1 }`, punned literal `{ ok }` (→ local) vs punned pattern `{ ok }` (→ field), `E.V { ok, .. }`, `if e is (E.V { ok, .. })`, and whole-payload `p.ok` (anchored to variant field decl).
- `test_enum_rename_and_puns`: renaming a variant (including bare `match` arms), renaming a field `ok` → `ready` (rewriting literal and pattern puns to `{ ready = ok }` without touching local uses), renaming a local/binding `ok` → `value` (rewriting both puns to `{ ok = value }` without touching the field decl), and renaming a shared binding `x` from a binding OR-pattern arm body (updating all alternatives while preserving field names).
- `test_enum_signature_help`: verifies signature help inside `E.Tuple(|)` and `@enum_tag(|)`.
- `test_enum_completions_precise`:
  - `type E enum[|]` suggests unsigned integer repr types and fieldless enums (including through a module alias) while the body is incomplete or has payloads, and excludes fieldless enums once the body is known to be fieldless.
  - Context-sensitive `E.|` and `pkg.E[T].|`: expression constructors vs `match` patterns vs bare `if e is E.|` (tag-only + full-head `textEdit` to `(E.Struct { ... })`) vs `if e is (E.|)` vs `if e is E.A | E.|`, preserving existing trailing `(`, `{`, `)`, `->`, and never suggesting variants on value `e.`.
  - `match e { | }` and binding OR-patterns: filters only earlier **unguarded** arms (guarded arm keeps variant available; unguarded `_` suppresses all remaining variants; `V` and `pkg.E.V` unify; uncertain `comptime` arms stay conservative; consuming `match` OR excludes owned linear variants; after a binding alternative, suggests only compatible variants with required renames and borrow mode `&T`/`&!T`, adding/preserving `is` parens when needed).
  - Hover distinguishes `T`, `&T`, and `&!T` on borrowed bindings and shows concrete nominal `TagEnum` on `@enum_tag(e)`.
  - Brace-level field completion: nested initializers, commas inside call args, partially typed field names, no suggestions after trailing `..`, `..` offered iff all remaining substituted fields may be omitted, expected-type enum spelling with module alias in `E.V { f = | }`, and `v.Payload { | }` / `v.` descriptor completion (value vs type position & mixed-enum conservative policy).
  - Snippet vs plain-text fallback (`snippetSupport = false`), exact `textEdit` replacement ranges with existing suffixes and non-ASCII prefixes (UTF-8 & UTF-16 encodings), and applying representative edits + re-parsing the resulting document.
- `test_enum_recovery_and_revisions`: separate broken-document tests for incomplete declaration (`V { x: `), field-name position (`E.V { |` → field completions), field-value position (`E.V { ok = |` → expression completions), incomplete `if e is (E.V { ` and borrowed `match &e { ` / `if &!e is (E.V { `, and a `didChange` switching receiver `E.V` to another variant/type while incomplete (no stale cached fields).
- Update `tools/lsp/test_lsp.py` (`UnionVariantInfo` expectations) atomically in Stage 2.
