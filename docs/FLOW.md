# Relational Dataflow (`flow`)

A `flow` is a nominal collection type whose derived relations are declaratively defined by stratified Datalog rules and evaluated when the caller commits staged changes with `flow.step`.

## Implementation status

The native compiler supports Flow declarations, inline and named rows, recursive joins, stratified negation, aggregates, indexed queries, input retractions and net deltas. [Reachability](../evals/extras/flow/flow_reachability.tin), [fraud monitoring](../evals/extras/flow/flow_fraud_monitor.tin) and [loan analysis](../evals/extras/flow/flow_loans.tin) are executable examples. The Rust seed does not parse flows. Test `@has_feature("flow")` to discover native support.

To run an example from the repository root after self-hosting, use `build/stage2/tinfold run evals/extras/flow/flow_reachability.tin`. It prints `reachable`. For multi-step behavior, [cyclic support](../evals/extras/flow/flow_cyclic_support.tin) checks deletion of the last root and [aggregate retractions](../evals/extras/flow/flow_retract_extrema.tin) checks duplicate minima and empty groups.

Three [runnable examples](../examples/flow/) exercise [order-book range queries](../examples/flow/order_book.tin), [reachability under bridge removal](../examples/flow/reachability.tin) and [incremental sales aggregation](../examples/flow/sales.tin). Run one with `build/release2/tinfold run --release examples/flow/order_book.tin`. Run all three with checksum verification, timings and memory profiles using `python3 benchmarks/flow.py`. To compare two builds, pass `--baseline /path/to/other/build/release2/tinfold`. Each compiler locates its own library from its executable path, so keep each build in its own checkout. See the [measurements](../benchmarks/flow.md).

The sections below describe the language and its target lowering. The native implementation makes the following choices.

- The compiler expands each declaration in its defining module and maps diagnostics back to the original source. Syntax checks handle local restrictions. The [MIR purity pass](../compiler/src/mir/flow_purity.tin) follows resolved calls from rule expressions and query predicates, visits each helper once, and excludes generated staging operations.
- [Primary storage](../lib/extras/flow/tree.tin) uses linked B+ tree leaves and counted branch nodes in separate recyclable pools with 16 entries per node. A relation has committed and working trees. A third tree tracks their symmetric difference, so opposite edits cancel before publication. When the committed primary is empty, the working tree already represents every addition. Publication copies the reserved pools directly for the initial load and for dense changes. The density test compares changed rows with initialized nodes, including recycled slots. Sparse updates replay the individual changes. The [secondary tree](../lib/extras/flow/secondary.tin) orders entries by index number and the full row permutation. Nonrecursive relations share the initial secondary tree across snapshots until the next effective edit.
- [Index planning](../compiler/src/syntax/flow_indexes.tin) combines explicit declarations with equality prefixes inferred from joins. The defining module of a named row receives one generated index implementation, combining requests across importing flows and generic instantiations. The [query planner](../lib/extras/flow/plan.tin) ranks equality prefixes and range bounds. Integer bounds and boolean equality can use literals, captured variables or field projections of captured `Copy` values. With additional predicates, the iterator evaluates the original closure only on the selected range.
- [Signed joins](../compiler/src/syntax/flow_rules.tin) use old and new snapshots and test changes in existential negation once per affected binding. [DBSP state](../lib/extras/flow/dbsp.tin) accumulates signed 64-bit witness changes and publishes only transitions across zero. [Aggregates](../lib/extras/flow/aggregate.tin) journal changed groups, use two words for wide arithmetic and maintain ordered multiplicities for extrema. Recursive components use [DRed](../compiler/src/syntax/flow_dred.tin) to overdelete, rederive from surviving witnesses and propagate additions in rounds. The mark tree seeds the undo log directly. After rederivation, additions reuse the deletion queue and cancel matching removals. A batch whose net cardinality change equals the number of changed rows has a single sign, so delta emission skips per-row membership checks.
- For canonical transitive closure, the runtime can apply a [single bridge edit](#sparse-reachability) or use [word-packed reachability](#dense-reachability) with direct or compressed vertex IDs. Other changes use DRed.
- Each step prepares all relations and reserves publication capacity before changing committed snapshots. Failure rolls back derived changes and leaves input edits staged for retry. Tree pools and scratch buffers retain capacity across steps and can allocate when growing.
- [Mode specialization](../compiler/src/mir/flow_mode.tin) skips projection counts and overdeletion for positive, aggregate-free flows when no compiled removal or clear operation matches an input handle type. A shared input type can conservatively keep several flows in incremental mode.

See [Language](LANGUAGE.md) for general type and trait syntax, [Unified enums](ENUMS.md) for inline struct synthesis conventions, [Comptime](COMPTIME.md) for compile-time evaluation, [Memory and ownership](MEMORY.md) for storage scopes and invalidation rules, and [Diagnostics](DIAGNOSTICS.md) for error rendering and coverage contracts.

---

### Dense reachability

The [matcher](../compiler/src/syntax/flow_transitive.tin) recognizes the following two rules by variable identity and column position. Relation names are arbitrary. It requires a nongeneric flow, inline two-column `usize` rows, one input relation and exactly these two definitions of the recursive relation. Guards, repeated variables, extra rules and other recursive shapes keep their general lowering.

```tin
path(x, y) :- edge(x, y);
path(x, z) :- path(x, y), edge(y, z);
```

When the single-edge check does not apply and the staged graph has at least 512 edges, direct addressing is eligible if the largest endpoint plus one is at most 4,096 and at most one sixth of the edge count. These are performance heuristics. Arbitrary vertex identifiers remain valid. The size check happens before adding one to an endpoint, including for the largest `usize` value.

For an eligible batch, the runtime seeds word-packed rows with the staged edges. When every edge points to a higher ID, the IDs already give a topological order. The runtime visits sources in descending order and unions each direct successor’s completed row into the source row. Reading words from high to low keeps newly added paths out of the traversal. A self-loop or backward edge selects Warshall’s algorithm instead. Both direct and compressed matrices use this test on every batch. The [forward closure eval](../evals/extras/flow/flow_forward_closure.tin) adds and removes a cycle across three words.

A node reaches itself only via a nonempty cycle. With endpoint span `n`, the matrix uses `n × ceil(n / 64)` words, at most 2 MiB. Its capacity is retained for reuse. The primary tree is built from set bits in source order. A reverse index, when requested, is built by reading columns in destination order. For each group of 64 destinations a one-word mask identifies which 64-source blocks contain any path. Empty blocks are skipped while visiting sources in ascending order. The [sorted loader](../lib/extras/flow/batch.tin) reserves all node pools before writing linked leaves and building parent levels.

A merge of the committed and newly built trees emits the exact signed delta for downstream strata. The committed tree doubles as the rollback image until publication. Each batch chooses its strategy independently, so a later batch can return to DRed. [The mixed graph eval](../evals/extras/flow/flow_dense_mixed.tin) cross-checks snapshots, deltas and downstream cycles against breadth-first search. [The retry eval](../evals/extras/flow/flow_dense_retry.tin) covers changes of strategy and allocation failure.

### Sparse reachability

The same two-rule shape supports two additional strategies.

- For a single edge `u → v`, adding an already reachable pair leaves the closure unchanged. Otherwise, the [bridge check](../lib/extras/flow/bridge.tin) reads the old predecessors of `u` from the reverse index and the old successors of `v` from the primary index, including the endpoints themselves. Call these sets P and S. The check requires that `v` lie outside P and that no edge leave P in the graph without the edited edge. Then the only way to cross from P to S is through that edge. Neither the paths to `u` nor the paths from `v` depend on it. The exact delta is therefore P × S with one sign. The runtime builds the sorted undo log while updating the working tree. If the proof fails or either neighborhood exceeds the fixed 64-entry scratch space, the runtime falls back.
- If direct addressing is unsuitable, [coordinate compression](../lib/extras/flow/closure_sparse.tin) is eligible for 64–4,096 staged edges, at least eight net edits and at least one edit per 64 edges. Batches changing fewer than half as many edges as the staged graph contains also need at least four previously reachable pairs per staged edge. Before allocating endpoint storage, the runtime probes the source index for a destination with an outgoing edge. If there is no such join, the edges are already the closure. With an empty committed result the runtime [bulk-loads them](../evals/extras/flow/flow_isolated_scratch.tin) in primary order without allocating scratch space. Otherwise it maintains them incrementally. The number of distinct endpoints must be at most 1,536 and at most 1.5 times the edge count. These heuristics avoid repeated matrix work on mostly disconnected graphs. The runtime sorts the IDs, removes duplicates and uses their ranks as bit positions. The same buffer holds the ID prefix and the matrix. Both tree loaders restore the original IDs in sorted order. At the cap the prefix and matrix use 300 KiB before capacity rounding. Other sparse graphs retain DRed.

The [sparse oracle](../evals/extras/flow/flow_sparse_mixed.tin) checks the primary snapshot, reverse index and signed deltas against breadth-first search. The [allocation retry cases](../evals/extras/flow/flow_sparse_retry.tin) verify that failed preparation exposes the previous snapshot and that the staged update succeeds on retry.

## 1. Design Pillars and Non-Goals

### 1.1 Pillars

1. **Nominal flow type, not an opaque runtime engine:** Every `flow` declaration compiles as a first-class nominal type whose input tables (`in`), derived tables (`rel`), `index` hints, and rules (`:-`) live together so join scheduling, index selection, stratification, and storage layout are resolved statically.
2. **Copyable, ordered, pointer-free rows:** Relation columns satisfy `FlowKey` (integers, `bool`, fieldless `enum`s, and nested non-`Drop` structs thereof). Neither `InRel[R]` nor `Rel[R]` stores interior pointers back to its parent `Flow`, allowing values of type `F` to move cleanly across `<out>` returns without relocation fixups.
3. **Deterministic primary-key order and stratified termination:** Iteration over any `Rel[R]` or `InRel[R]` follows lexicographic column declaration order (`primary` B+tree index), independent of insertion order or rule scheduling. Recursion through negation (`!`) or aggregation is statically rejected via SCC stratification.
4. **Zero-allocation fixed-point execution and stack-only queries:** All B+tree node pools and delta scratch buffers use `VecBuffer` storage bound to `F`'s allocation scope (`<out>` / heap / stack arena). `flow.where` lowers at compile time to a stack-local B+tree range seek and inlined residual predicate without heap allocation or virtual dispatch.
5. **Mode specialization without dynamic dispatch:** Monomorphized flows without retractions (`flow.remove` / `flow.clear`) and with purely positive rules compile to append-only semi-naive evaluation. Flows using retractions, negation with multi-step mutation, or dynamic incremental aggregations compile to exact DBSP / DRed incremental maintenance.
6. **Mainline verification per [DECISIONS.md](DECISIONS.md):** All rejection rules, purity checks, stratification checks, borrow invalidation tracking, and exact diagnostics live in the Tinfold compiler (`compiler/src/`). Any Phase 4 bootstrap seed support trusts valid compiler-checked input and covers only the minimal subset required by `compiler/src/`.

### 1.2 Explicit Non-Goals (Phases 1–3)

- Dynamic runtime rule strings, runtime index creation, or runtime schema reflection over `InRel`/`Rel` handles.
- Non-linear, heap-backed, float (`f32`/`f64`), borrow (`&T`/`&!T`/`&Slice[T]`), `any`, `error`, optional/result, array (`[T; N]`), or function-typed columns inside flow rows.
- Higher-order rules, partial/lattice fixpoints outside the four built-in aggregates (`count`, `sum`, `min`, `max`), or unstratified well-founded negation.
- Implicit cross-module index synthesis: downstream callers in other modules never alter `F`'s physical struct layout.

---

## 2. Lexical, Parser, and Tooling Specification

### 2.1 Tokenization (`:-`)

Add one punctuation token to `compiler/src/syntax/token.tin`:

```tin
TokenKind enum[u8] {
    // ...
    LexemeLiteral = 90;
    AtAst = 91;
    AtHasFeature = 92;
    RuleDef = 93; // `:-`
}
```

In `compiler/src/syntax/punctuation.tin`:
- Extend `two_char_punct` to emit `TokenKind.RuleDef` on `:` followed by `-` (`2` bytes).
- Include `TokenKind.RuleDef` in `joins_punctuation` (automatic if driven from `two_char_punct`).
- Token rendering (`diagnostics/format.tin`) prints `TokenKind.RuleDef` in `{found}` / `{expected}` messages as `` `:-` ``.

### 2.2 Contextual Keywords and Data Tables

`in` is already reserved as `TokenKind.KwIn`. To avoid breaking existing struct fields, locals, and standard-library functions (such as `index` in `std/map`/`std/set`/`format/layout`, `flow` as an import alias, or `sum`/`count`/`min`/`max`), **`flow`, `rel`, `index`, and aggregate names remain contextual keywords**.

Per [DECISIONS.md](DECISIONS.md), keywords, built-in names, and aggregate kinds live in data tables rather than ad-hoc string checks in parser/checker code:

1. **`compiler/src/tables/wellknown.tin` (`Names`):**
   - Contextual syntax words: `flow_word` (`"flow"`), `rel_word` (`"rel"`), `index_word` (`"index"`).
   - Standard module & API identifiers: `flow_module` (`"extras/flow"`), `flow_new` (`"new"`), `flow_step` (`"step"`), `flow_insert` (`"insert"`), `flow_remove` (`"remove"`), `flow_clear` (`"clear"`), `flow_where` (`"where"`), `flow_contains` (`"contains"`), `flow_len` (`"len"`), `flow_delta` (`"delta"`), `in_rel_type` (`"InRel"`), `rel_type` (`"Rel"`), `delta_type` (`"Delta"`), `meta_flow_plan_where` (`"plan_where"`).
2. **`compiler/src/tables/rows.tin` and `compiler/src/tables.tin`:**
   - `FlowAggKind enum[u8] { Count = 1; Sum = 2; Min = 3; Max = 4; }`
   - `FlowAggRow struct { name: &Slice[u8]; kind: FlowAggKind; }`
   - `tables/flow_data.rows()`: static table mapping `"count" -> Count`, `"sum" -> Sum`, `"min" -> Min`, `"max" -> Max`.

### 2.3 Formal Grammar (EBNF)

Integrates into `type_body` in `compiler/src/syntax/declarations.tin`:

```ebnf
flow_body       := "flow" "{" flow_item* "}" ;

flow_item       := flow_rel_decl
                 | flow_index_decl
                 | flow_rule_decl ;

flow_rel_decl   := [ "pub" ] ( "in" | "rel" ) ident flow_rel_shape ";" ;
flow_rel_shape  := ":" type_ref
                 | "{" field_decl* "}" ;

flow_index_decl := "index" ident "(" ident { "," ident } [ "," ] ")" ";" ;

flow_rule_decl  := flow_atom ":-" flow_body_item { "," flow_body_item } [ "," ] ";" ;

flow_body_item  := [ "!" ] flow_atom
                 | expr ;

flow_atom       := ident "(" [ flow_pos_args ] ")"
                 | ident "{" [ flow_named_args ] "}" ;

flow_pos_args   := flow_arg { "," flow_arg } [ "," ] ;
flow_named_args := flow_named_arg { "," flow_named_arg } [ "," ]
                 | ".." ;
flow_named_arg  := ident "=" flow_arg
                 | ident
                 | ".." ;

flow_arg        := "_"
                 | ident "(" [ flow_expr_list ] ")"   (* checked against flow_agg_rows in heads *)
                 | expr ;
```

Notes:
- **Unconditional fact rules** use a trivially true guard (`origin(0, 0) :- true;`); empty rule bodies (`r(x) :- ;`) are rejected by `E0201` (`expected an expression, found \`;\``) so missing conjuncts are caught immediately.
- **`pub` visibility** is permitted only on `in` and `rel` declarations; `pub index ...` or `pub rule :- ...` fails with `E0201`.
- **Comma-terminated lists vs. semicolon-terminated fields:** Inline relation fields (`{ from: u32; to: u32; };`) reuse `parse_fields` (semicolons, matching `struct` and [ENUMS.md](ENUMS.md) inline struct variants). Atoms and `index` columns use commas.

### 2.4 Lookahead and Disambiguation

1. **`parse_type_body` (`compiler/src/syntax/declarations.tin`):**
   - Check `TokenKind.Ident` matching `names.flow_word` **before** falling through to `Expectation.TypeBody`.
   - This accepts `type Name[T] flow { ... }` and emits `expected \`{\`, found ...` on malformed `type Bad flow;` while leaving `Expectation.TypeBody` (`expected \`enum\`, \`struct\`, or \`error\`, found {found}`) untouched so `syntax/diag_parse_expected_type_body.expect` stays intact.
2. **Inside `flow { ... }` (`parse_flow_decl`):**
   - If `peek(0)` is `KwPub` or `KwIn` -> parse `flow_rel_decl` (`pub` must be followed by `KwIn` or `Ident == names.rel_word`).
   - If `peek(0)` is `Ident == names.rel_word` and `peek(1)` is `TokenKind.Ident` -> parse `flow_rel_decl`. Requiring the following `Ident` allows a relation itself to be named `rel` in rules (`rel(x) :- edge(x, _);`).
   - If `peek(0)` is `Ident == names.index_word` and `peek(1)` is `TokenKind.Ident` -> parse `flow_index_decl` (`index rel_name(c0, ...);`). A rule targeting a relation named `index` (`index(k, v) :- ...;`) has `peek(1) == LParen` or `LBrace` and therefore parses cleanly as `flow_rule_decl`.
   - Otherwise -> parse `flow_rule_decl`.
3. **Rule body conjuncts (`PosAtom` vs. `NegAtom` vs. `Guard`):**
   - Syntactically: `!ident(...)` or `!ident { ... }` parses as candidate `NegAtom` (using `parse_flow_atom`), while `ident(...)` or `ident { ... }` parses as candidate `PosAtom`. Any other expression (`!(a && b)`, `x < y`, `pkg.helper(x)`) parses via `parse_expr` as `Guard`.
   - During name resolution (§3.3): if a candidate `PosAtom` / `NegAtom`'s leading bare identifier is declared in the enclosing `flow` (`in` or `rel`), it resolves as a relation atom (rejecting invalid `FlowArg` forms if malformed). Otherwise:
     - If form was `ident { ... }` or unknown `!ident(...)` where `ident` does not name an in-scope `bool` helper function -> emit `E0554` (`unknown relation`).
     - If `ident(...)` resolves to an in-scope module/helper function returning `bool`, promote it to a `Guard` expression (checking purity per §3.7). A helper with the same name as a flow relation must be module-qualified inside guards (`mod.helper(x)`).

### 2.5 AST Node Layouts (`compiler/src/syntax/astdecl.tin` & `ast.tin`)

```tin
pub type FlowAggKind enum[u8] {
    None = 0;
    Count = 1;
    Sum = 2;
    Min = 3;
    Max = 4;
}

pub type FlowTermKind enum[u8] {
    Expr = 0;
    Wildcard = 1;
    Agg = 2;
}

pub type FlowBodyKind enum[u8] {
    PosAtom = 0;
    NegAtom = 1;
    Guard = 2;
}

pub type FlowDecl struct {
    module_id: usize;
    is_pub: bool;
    name: Span;
    tparams_start: usize;
    tparams_len: usize;
    bounds_start: usize;
    bounds_len: usize;
    rels_start: usize;
    rels_len: usize;
    indexes_start: usize;
    indexes_len: usize;
    rules_start: usize;
    rules_len: usize;
    span: Span;
}

pub type FlowRelDecl struct {
    flow_idx: usize;
    is_pub: bool;
    is_in: bool;
    name: Span;
    is_inline: bool;
    // Synthesized `StructDecl` index when `is_inline == true`; `TypeRef` index when `false`.
    row_ref: usize;
    span: Span;
}

pub type FlowIndexDecl struct {
    rel_name: Span;
    cols_start: usize;   // slice into `VecBuffer[Span]`
    cols_len: usize;
    span: Span;
}

pub type FlowRuleDecl struct {
    head: FlowAtom;
    body_start: usize;   // slice into `VecBuffer[FlowBodyItem]`
    body_len: usize;
    span: Span;
}

pub type FlowAtom struct {
    rel_name: Span;
    is_named: bool;
    args_start: usize;   // slice into `VecBuffer[FlowArg]`
    args_len: usize;
    has_rest: bool;
    span: Span;
}

pub type FlowArg struct {
    field_name: Span;    // `Span.empty` for positional arguments
    term_kind: FlowTermKind;
    expr_id: usize;      // `Expr` index (aggregate argument for `Agg`, expression for `Expr`)
    agg_kind: FlowAggKind;
    span: Span;
}

pub type FlowBodyItem struct {
    kind: FlowBodyKind;
    atom: FlowAtom;      // valid for `PosAtom` / `NegAtom`
    guard_expr: usize;   // `Expr` index when `Guard`
    span: Span;
}
```

Reusing `StructDecl`, `FieldDecl`, `TypeRef`, and `Expr` arenas avoids duplicating type references or expression grammars.

### 2.6 Error Recovery, Formatting, and LSP / Tooling

1. **Parse Error Recovery (`cursor.tin`, `parser.tin`):**
   - Add `sync_flow_item`: on syntax failure inside a `flow` item, advance until `TokenKind.Semi` (consume it and continue at the next item), `TokenKind.RBrace` (close `flow`), `TokenKind.Eof`, `TokenKind.KwPub`, `TokenKind.KwIn`, or contextual starter (`names.rel_word` + `Ident`, `names.index_word` + `Ident`, or rule head `Ident` + `LParen`/`LBrace`).
   - Inside inline relation braces `{ ... }`, reuse `parse_fields` recovery (`sync_list` / `expect_semi` / `expect_close`).
   - Empty `type F flow {}` triggers `E0205`; empty `rel r {};` triggers `E0206`; `priv` inside `{ ... }` triggers `E0207`.
2. **Formatter (`format/spacing.tin`, `format/layout.tin`):**
   - Add `RuleDefRole` to `FormatRole enum[u8]` inserting one space before and after `:-`, permitting a line break immediately after `:-` with 4-space continuation indentation when a rule exceeds line width limits (`E0812`).
   - Canonical spacing: `type Foo flow {`, 1 space after `in`/`rel`/`index` and around `:` in named relations, no space before `(` in `r(x, y)` or `sum(v)`, 1 space inside `{ ... }` on inline row declarations and named-field atoms, `, ` between arguments, and `;` ending every flow item.
3. **IDE & Tree-Sitter (`ide/syntax.tin`, `tools/lsp/`, `editors/`):**
   - Emit `SymbolKind.Struct` for `FlowDecl` with child symbols for each `in`/`rel` (and grandchildren for inline row struct fields), matching [ENUMS.md](ENUMS.md) inline struct variants so go-to-definition, hover, rename, and completions work transparently across `FlowName.rel_name` and rule column names.
   - Update tree-sitter grammar and editor syntax tables atomically with the parser change per [COMPTIME.md](COMPTIME.md) tooling policy.

---

## 3. Type-Checking, Row Synthesis, and Validation Rules

### 3.1 Inline Row Struct Synthesis

For each `FlowRelDecl` where `is_inline == true`:

1. At declaration parse time (`parse_flow_decl`), append a synthesized `StructDecl` (`compiler/src/syntax/astdecl.tin`):
   ```tin
   StructDecl {
       is_inline = true,
       inline_parent = flow.name,
       module_id = flow.module_id,
       is_pub = flow.is_pub && rel.is_pub,
       name = rel.name,
       tparams_start = flow.tparams_start,
       tparams_len = flow.tparams_len,
       bounds_start = flow.bounds_start,
       bounds_len = flow.bounds_len,
       fields_start = ...,
       fields_len = ...,
   }
   ```
2. **Namespace & Naming Integration:** Because `is_inline == true`:
   - `check/registration.tin` skips bare top-level symbol registration so `rel_name` does not pollute module scope.
   - `check/names.tin` automatically formats the synthesized type as `FlowName.rel_name` (or `FlowName[T].rel_name`).
   - `construct.variant_head` and `literal_expr.tin` allow constructing rows as `FlowName.rel_name { col = val, ... }` and naming them in signatures as `FlowName.rel_name` (`TypeRef.Path`), reusing the existing inline struct machinery ([ENUMS.md](ENUMS.md)).
3. **Visibility Enforcement:**
   - Duplicate relation names within one `flow` (`in` or `rel`) emit `E0325`.
   - Duplicate fields inside an inline row struct emit `E0305`.
   - `priv` fields inside an inline row struct fail at parse time with `E0207`.
   - For a `pub` relation (`flow.is_pub && rel.is_pub`) referencing a **named** row struct `R`: if `R` itself is not `pub`, emit `E0470` (`public relation \`F.rel\` exposes private type \`R\``); if `R` is declared in another module and contains any `priv` field, emit `E0469` so rules in `F` cannot construct or inspect inaccessible fields.

### 3.2 Row Struct Eligibility (`FlowRow` / `is_flow_key_type`)

Every relation `r` in `type F flow` must resolve to a **nominal `struct` type** `R` (`TypeKind.Struct`) with `fields_len >= 1` (`E0550` otherwise; zero-field inline `{}` is caught earlier by `E0206`).

Each field type in `R` must recursively satisfy `is_flow_key_type(ty)`:

| Allowed | Condition | Ordering Key Semantics |
| --- | --- | --- |
| Signed/unsigned integers | `u8..u64`, `usize`, `i8..i64`, `isize` | Numeric value order (`<`, `==`) |
| `bool` | Built-in | `false < true` |
| Fieldless `enum` | `TypeKind.Enum` with `!info.has_payloads` | Underlying discriminant integer order |
| Nested `struct` | `TypeKind.Struct`, `fields_len >= 1`, no manual `impl Drop`, no cycle (`E0517`), all fields `is_flow_key_type` | Lexicographic by fields in declaration order |

**Explicitly rejected (`E0550`):** floats (`f32`, `f64`), borrows (`&T`, `&!T`, `&Slice[T]`), `VecBuffer[T]`, `any`, `error`, payload `enum`s, `?T`, `T ! E`, fixed arrays (`[T; N]`), functions/closures, `Atomic`/`Mutex`/`Channel`, and types with manual `impl Drop`.

For generic flows `type F[T: ...] flow`, `T` may require `Copy`; column eligibility `is_flow_key_type` is re-validated on every monomorphized concrete instantiation `F[Concrete]` (emitting `E0550` anchored to the offending column/instantiation).

For every validated row struct `R` and column order permutation, the compiler synthesizes an internal total comparator `__flow_cmp_<R>_<perm>(a: R, b: R) -> i8` (`-1`, `0`, `+1`) comparing columns strictly in permutation order. Equality is `__flow_cmp == 0`.

### 3.3 Atom Resolution, Desugaring, and Type Unification

Each rule `FlowRuleDecl` is checked in an isolated per-rule variable environment `Env: Map[Ident -> TypeId]`:

1. **Relation Lookup & Head Eligibility:**
   - Every atom `rel_name` (head, positive body, negative body) resolves against `F`'s declared relation table (`E0554` if missing).
   - If the head atom names an `in` relation -> emit **`E0553`** (`cannot derive rules into input relation`).
   - Wildcards `_` and rest `..` are forbidden in head atoms (`E0556`).
2. **Named-to-Positional Atom Desugaring:**
   - **Positional `r(a_0, ..., a_{k-1})`:** verify `k == fields_len(r)` (`E0551`).
   - **Named `r { f_0 = t_0, ..., [..] }`:**
     - Reject unknown fields (`E0409`) and duplicate fields (`E0507`).
     - If `has_rest` (`..`): valid only in body atoms (`E0556` in heads); fill omitted columns with `FlowTermKind.Wildcard`.
     - If `!has_rest`: missing fields emit `E0506`.
     - Reorder arguments into declaration order `[t_0, ..., t_{m-1}]`.
3. **Body Expression Lifting:**
   - Inside positive/negative body atoms, if an argument is a compound expression `expr` (not a bare variable `Ident`, integer/bool literal, fieldless enum variant `E.V`, or `_`): rewrite the slot to a fresh internal variable `__arg_k` and append a pure equality conjunct `__arg_k == expr` to the rule's guard list. This supports `edge(x + 1, y)` seamlessly while keeping unification and range restriction uniform.
4. **Column Type Unification & Equi-Joins:**
   - Each column `j` has resolved column type `ColTy(r, j)`.
   - First bare `Ident(v)` at `(r, j)` binds `Env[v] = ColTy(r, j)`.
   - Subsequent occurrences of `v` at `(r', j')` (in head, body atoms, or equality conjuncts) unify `Env[v] == ColTy(r', j')`, reporting `E0501` on mismatch, while intra-atom duplicates (`edge(x, x)`) record explicit column equality checks for lowering.
   - Literals and enum unit constants (`42`, `true`, `Color.Red`) are typechecked directly against `ColTy(r, j)` (`E0501`, `E0512`).
5. **Head Expressions & Aggregates:**
   - Aggregates may appear **only** as top-level arguments of a rule head atom (never in body atoms, guards, or nested inside arithmetic expressions such as `sum(x) + 1`, rejected with `E0557`). To compute post-aggregate arithmetic or distinct projections before aggregating, chain a downstream rule over an intermediate relation.
   - **Aggregate typing rules (`E0558` / `E0505`):**
     - `count()`: arity strictly `0` (counts matching rule-body witnesses; use an intermediate deduplicating relation for count-distinct). Head column `ColTy` must be a Tinfold integer type (`u8..u64`, `usize`, `i8..i64`, `isize`).
     - `sum(expr)`: arity `1`; `expr` is typechecked with expected integer type matching integer `ColTy` (`E0558` if non-integer column).
     - `min(expr)` / `max(expr)`: arity `1`; `expr` must typecheck to `ColTy` (any `is_flow_key_type` type, including `bool` and fieldless `enum`s).
   - Non-aggregate head terms are pure scalar expressions checked with `expected = ColTy(head_rel, j)`.

### 3.4 Range-Restriction (Safety) Algorithm

A rule is finite and safe iff every variable in heads, negated atoms, and guards is grounded:

```
1. Let bound := empty set of variable names.
2. For each PosAtom P and each positional argument slot t in P:
     - If t is bare Ident(v) -> insert v into bound.
3. Fixed-point equality propagation:
   Repeat until convergence:
     For each Guard G (splitting top-level `a && b` conjuncts):
       If G has form `v == rhs` or `lhs == v` where `v` is a bare Ident
       and `free_vars(other_side) ⊆ bound`:
         insert v into bound.
4. Validation checks:
     - For every Guard G and every free variable v in G:
         require v ∈ bound  (else emit E0559).
     - For every NegAtom !N and every non-wildcard argument in !N:
         require all free variables v ∈ bound  (else emit E0559).
         (Note: `_` in `!N(x, _)` is allowed and compiles to existential NOT-EXISTS.)
     - For every head argument (scalar expr or aggregate arg):
         require all free variables v ∈ bound  (else emit E0559).
```

### 3.5 Aggregate Multi-Rule Restriction

A relation `r` whose rule head uses any aggregate (`count`, `sum`, `min`, `max`) **must be defined by exactly one rule** inside the flow (`E0560` if `r` appears as head of two or more rules). Combining multiple sources into one aggregate uses an explicit union helper relation:

```tin
merged(acct, amt) :- card_tx(_, acct, amt);
merged(acct, amt) :- wire_tx(_, acct, amt);
total(acct, sum(amt)) :- merged(acct, amt);
```

### 3.6 Exact SCC Stratification Algorithm

Let `V` be all relations (`in` and `rel`) declared in `flow`. Build directed dependency graph `G = (V, E)`:

- For every rule with head `u`:
  - Let `has_agg = true` iff any argument of `u` is an aggregate (`FlowTermKind.Agg`).
  - For every `PosAtom` `v` in rule body: add edge `v -> u` labeled `Strict` if `has_agg`, else `Plain`.
  - For every `NegAtom` `!v` in rule body: add edge `v -> u` labeled `Strict`.

Execute Tarjan's SCC decomposition on `G`:

1. **Stratification check:** For every edge `(v -> u) ∈ E` labeled `Strict`:
   - If `scc_id(v) == scc_id(u)`, emit **`E0561`** (`unstratifiable dependency cycle through \`u\``), labeling the head/edge and printing the cycle path (`u -> ... -> v -> u`) and strict edge reason (`negation` or `aggregate`).
2. **Stratum numbering:** Because every `Strict` edge connects distinct SCCs and intra-SCC edges are purely `Plain` (positive monotone), compute topological strata over the condensed SCC DAG (via Kahn's algorithm):
   - Source SCCs start at `stratum = 0`.
   - For each condensed edge `SCC_p -> SCC_c`:
     `delta = 1` if any `v -> u` across `(SCC_p, SCC_c)` is `Strict`, else `0`;
     `stratum[SCC_c] = max(stratum[SCC_c], stratum[SCC_p] + delta)`.
3. **SCC order:** Topologically sort SCCs by ascending `(stratum, scc_id)`. An SCC `C` has `is_recursive = (|C| > 1) || (∃ e ∈ E : src(e) ∈ C ∧ dst(e) ∈ C)`.

### 3.7 Guard, Head, and Query Predicate Purity

Flow rules (guards, scalar head args, aggregate inputs) and `flow.where` closures must be pure so fixpoint retries, delta re-evaluation, and atomic `AllocErr` guarantees hold.

The syntax checker rejects invalid expressions before expansion. After lowering, [MIR purity checking](../compiler/src/mir/flow_purity.tin) walks the resolved call graph, including generic instantiations and recursive helpers.

- **Allowed:** arithmetic, bitwise, shift, comparison, and boolean operators; field reads and struct literals on `Copy` values; `if`/`match` on pure values; calls to module/std helper functions whose transitive MIR bodies contain only pure operations (e.g., `std/num` helpers).
- **Disallowed (`E0562`):** I/O, OS/fs/net/time calls, atomics/mutex/channels/threads, heap/arena allocations or `! AllocErr` error-returning helpers, global/static mutation, taking or mutating `&!` references, closure/indirect function pointer calls, `@panic` / unwrap `!` calls.
- Integer overflow / div-by-zero remain runtime traps (`E0604` / `E0605`), unwinding cleanly via caller `defer`s without leaking `Flow` buffers.

---

## 4. Exact Diagnostic Catalog and Message Templates

### 4.1 Code Allocation Summary

Checks against [DIAGNOSTICS.md](DIAGNOSTICS.md) and `compiler/src/diagnostics/messages.tin` show the following slots are free and allocated cleanly to `flow` (all compile-time checks exit `1`, runtime panics exit `3`):

#### Newly Allocated Codes

| Code | Section | `Template` Text (`compiler/src/diagnostics/messages.tin`) | Primary Label / Secondary Label | Note | Eval Case (`evals/extras/flow/`) |
| --- | --- | --- | --- | --- | --- |
| `E0205` | Parser | ``empty flow `{a}` `` | `a`: flow name | `declare at least one relation` | `diag_flow_empty` |
| `E0206` | Parser | ``empty inline relation `{a}` `` | `a`: relation name | `declare at least one field` | `diag_flow_empty_inline_rel` |
| `E0207` | Parser | `inline relation fields cannot be private` | `priv` keyword | none | `diag_flow_priv_inline_field` |
| `E0325` | Decls | ``duplicate relation `{a}` in flow `{b}` `` | `a`: repeat (`declared again here`); sec: first (`first declared here`) | none | `diag_flow_duplicate_rel` |
| `E0550` | Types | ``invalid flow row type `{t}` `` | row type ref or column field | `row types must be nonempty structs whose fields are integers, \`bool\`, fieldless \`enum\`s, or nested structs thereof` | `diag_flow_row_non_struct`, `diag_flow_row_linear_col`, `diag_flow_row_float_col`, `diag_flow_row_borrow_col`, `diag_flow_row_payload_enum` |
| `E0551` | Types | ``relation `{a}` has {n} column(s), found {m}`` | `a`: atom; sec: relation decl (`declared here`) | none | `diag_flow_arity` |
| `E0552` | Types | ``duplicate column `{a}` in index`` | `a`: second col; sec: first (`first indexed here`) | none | `diag_flow_index_dup_col` |
| `E0553` | Types | ``cannot derive rules into input relation `{a}` `` | `a`: rule head; sec: `in` decl (`declared as input here`) | ``only `rel` relations can appear in a rule head`` | `diag_flow_rule_writes_in` |
| `E0554` | Types | ``unknown relation `{a}` in flow `{b}` `` | `a`: relation name in rule or `index` | none | `diag_flow_unknown_rel`, `diag_flow_index_unknown_rel` |
| `E0555` | Types | ``relation `{a}` is not declared as an input `in` relation`` | `flow.insert`/`remove`/`clear` call; sec: `rel` decl (`declared here`) | ``only `in` relations support external writes`` | `diag_flow_insert_into_rel`, `diag_flow_remove_from_rel` |
| `E0556` | Types | `` `{a}` is not allowed in a rule head`` | `_` or `..` token in head | `rule heads must construct complete rows` | `diag_flow_head_wildcard`, `diag_flow_head_rest` |
| `E0557` | Types | ``aggregate `{a}` is only allowed as a direct rule head argument`` | aggregate expression in body/guard/nested expr | none | `diag_flow_agg_in_body`, `diag_flow_nested_agg` |
| `E0558` | Types | ``aggregate `{a}` cannot output type `{t}` `` | head aggregate expr | `` `count` and `sum` require an integer column; `min` and `max` require a valid row column type`` | `diag_flow_agg_type` |
| `E0559` | Types | ``unbound variable `{a}` in flow rule`` | offending variable in guard, `!` atom, or head | `every variable must appear in a positive body atom or be equated to bound variables` | `diag_flow_unbound_head`, `diag_flow_unbound_guard`, `diag_flow_unbound_neg` |
| `E0560` | Types | ``relation `{a}` with an aggregate cannot be defined by multiple rules`` | second rule head; sec: first rule head (`first defined here`) | `combine inputs in an intermediate relation first` | `diag_flow_agg_multi_rule` |
| `E0561` | Types | ``unstratifiable dependency cycle through `{a}` `` | cyclic head/atom; sec: strict edge (`negated atom here` or `aggregate here`) | edge chain witness `r1 -> ... -> r1` | `diag_flow_unstratified_neg`, `diag_flow_unstratified_agg` |
| `E0562` | Types | ``disallowed operation `{a}` in flow rule`` | impure op, call, or `&!` mutation | `flow rules and queries must be pure` | `diag_flow_impure_guard`, `diag_flow_impure_where` |
| `E0563` | Types | ``expected a flow relation expression in `flow.{a}` `` | `rel` argument expression | `pass \`&flow_val.rel_name\` directly so the compiler can resolve its schema` | `diag_flow_where_detached`, `diag_flow_new_non_flow` |
| `E0564` | Types | `` `flow.where` requires an inline pure closure literal`` | predicate argument | none | `diag_flow_where_non_literal` |

#### Reused Existing Codes

| Code | Reuse Case | Case Name |
| --- | --- | --- |
| `E0201` | `pub` on `index`/rule, malformed `:-`, missing rule conjuncts | `diag_parse_flow_*` |
| `E0303` | `type F flow` collides with existing type name | `diag_flow_dup_decl` |
| `E0305` | Duplicate field inside inline relation struct | `diag_flow_dup_inline_field` |
| `E0409` | Unknown field in named atom (`r { bad = x }`), `index`, or `g.bad` | `diag_flow_unknown_col` |
| `E0419` | `flow.insert`/`remove`/`clear`/`step` while iterator/`WhereIter`/`Delta` live | `diag_flow_borrow_step_invalidated`, `diag_flow_borrow_where_invalidated` |
| `E0468` / `E0469` / `E0470` | Private flow relation access, cross-module `priv` field in row struct, `pub` relation exposing private struct | `diag_flow_priv_*` |
| `E0501` | Column unification type mismatch across rule atoms or `sum`/`min` args | `diag_flow_unify_mismatch` |
| `E0505` | Wrong arity to `count(x)` (`takes 0 argument(s), found 1`), `sum()`, etc. | `diag_flow_agg_arity` |
| `E0506` / `E0507` | Missing / duplicate field in named-field atom (`r { x = 1 }`) | `diag_flow_named_atom_missing`, `diag_flow_named_atom_dup` |
| `E0512` | Literal out of range for column integer width | `diag_flow_literal_range` |
| `E0517` | Recursive struct inside row column type | `diag_flow_row_recursive` |
| `E0604` / `E0605` | Integer overflow in `sum`/`count`/head arith, or div by zero during `step` | `panic_flow_sum_overflow` |
| `E0724` | `std/flow.plan_where` invokes `meta.error_at` for unindexed `flow.where` query | `diag_comptime_flow_unindexed_where` |

### 4.2 Representative Exact `stderr` Templates

Matches `diagnostics/render.tin` output format (`error[Code]: ...`, primary/secondary carets, notes):

**1. Unstratifiable Negation Cycle (`E0561`):**
```text
error[E0561]: unstratifiable dependency cycle through `b`
  --> test.tin:5:5
   |
 5 |     b(x) :- u(x), !a(x);
   |     ^              ---- negated atom here
 6 |     a(x) :- b(x);
   |     ---- positive dependency forms cycle `a -> b -> a`
```

**2. Unbound Variable in Negated Atom (`E0559`):**
```text
error[E0559]: unbound variable `y` in flow rule
  --> test.tin:5:25
   |
 5 |     safe(x) :- u(x), !ban(x, y);
   |                              ^
   = note: every variable must appear in a positive body atom or be equated to bound variables
```

**3. Unindexed `flow.where` Comptime Plan Error (`E0724` via `meta.error_at`):**
```text
error[E0724]: no index covers query on relation `edge`
  --> test.tin:12:20
   |
12 |     for e in flow.where(&g.edge, |r| r.to == target) {
   |                    ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
   = note: available indexes: edge(from, to); add `index edge(to);` to `Graph`
```

**Coverage Infrastructure Requirement:** Adding `evals/extras/flow/diag_*` cases requires adding `flow` to the suite regex in `scripts/diagnostics-coverage.sh` (`(lex|parse|decl|enum|names|types|flow|panic|lint|fmt|driver|render|closures)`) and keeping `docs/DIAGNOSTICS.md §8` in sync.

---

## 5. Index Planning and Physical Layout

### 5.1 Static Index Collection and Modular Stability

Each relation has a fixed-size handle. Permutations share a secondary pool, so adding a request in an importing flow leaves `sizeof[F]` and field offsets unchanged. The compiler groups requests by resolved row declaration across modules, including generic instantiations, and emits the implementation in the row’s defining module. Normal trait ownership rules apply. A `flow.where` call alone does not request a new index.

For each relation `r` of row type `R` (`m` columns `0..m-1`), the index planner collects prefix requests `P ⊆ [0..m-1]` from three intra-`flow` sources:
1. **Primary Index (always present):** full declaration order `P_0 = [0, 1, ..., m-1]`. Ensures `O(log N)` deduplication, deterministic primary scan order for `Rel[R]` / `InRel[R]`, and uniform `Contains` implementation across all flows sharing row type `R`.
2. **Explicit `index` items:** every `index r(c_0, ..., c_{k-1});` registers ordered prefix `[col(c_0), ..., col(c_{k-1})]`.
3. **Rule Join and Antijoin Probes:** for each step of the greedy join scheduler (§6.2), probing atom `B` with bound column subset `K` adds prefix request `K` (ordering equality columns by ascending column index, optionally followed by one range-constrained column).

#### Prefix Completion and Subsumption

1. **Key completion:** Every distinct prefix `P = [p_0, ..., p_{k-1}]` (`k <= m`) is completed into a total column permutation:
   `Full(P) = [p_0, ..., p_{k-1}] ++ [j for j in 0..m if j ∉ P]`
   Because `Full(P)` contains all `m` columns, every tuple has a unique, strictly totally ordered key in every index.
2. **Subsumption:** Request `A` is subsumed by index `B` iff `A.prefix` is a prefix of `B.full_order`. Redundant prefixes are eliminated, leaving minimal index set `Indexes(r) = { I_0 (primary), I_1, ..., I_k }`.

### 5.2 Flat `VecBuffer`-Pooled B+Tree Layout

To preserve Tinfold's relocatable value semantics (zero raw interior pointers) and automatic allocator scope propagation (`<out>`):

- Each index `I_j` stores row tuples directly in `I_j`'s leaf blocks (sorted under comparator `__flow_cmp_<R>_<perm_j>`), backed by two `VecBuffer` pools with `u32` block IDs (`NONE_NODE: u32 = 0xFFFF_FFFF`):

```tin
// Illustrative fixed-fanout node layout (`FLOW_BTREE_CAP = 16`; actual lowered node cap is selected statically per `meta.size_of[R]()`, bounded e.g. 4..=32 in `tables`).
type LeafNode[R] struct {
    len: u16;
    next: u32;             // next leaf block index (for range scans), or NONE_NODE
    prev: u32;             // prev leaf block index
    keys: [R; 16];
}

type InternalNode[R] struct {
    len: u16;              // number of keys (`len + 1` children)
    height: u16;           // 1 => children index into `leaves`; >1 => `internal`
    seps: [R; 15];
    children: [u32; 16];
}

type BPlusTree[R] struct {
    leaves: VecBuffer[LeafNode[R]];
    internal: VecBuffer[InternalNode[R]];
    root: u32;             // root block index (NONE_NODE when empty)
    height: u16;           // 0 => empty; 1 => root in `leaves`; >1 => root in `internal`
    free_leaf: u32;        // freelist head chained through LeafNode.next
    free_int: u32;         // freelist head chained through InternalNode.children[0]
    len: usize;
}
```

*(Fanout `B_CAP` is derived statically from `tables.tin` target node size (~256–512 bytes, bounded e.g. `4 <= B_CAP <= 32`) so leaf scans stay cache-resident while binary splits remain compact.)*

### 5.3 Struct Layout, `<out>`, `Drop`, and Relocatability

To keep `&InRel[R]` and `&Rel[R]` ABI-identical across independent flow declarations sharing row type `R`:
- `InRel[R]` (`pub` view field `f.edge`) stores `primary: BPlusTree[R]`, `last_delta: VecBuffer[DeltaEntry[R]]`, and input staging (`staged_add: VecBuffer[R]`, `staged_del: VecBuffer[R]`, `cleared: bool`). All fields of `InRel[R]` are `priv`.
- `Rel[R]` (`pub` view field `f.reach`) stores `primary: BPlusTree[R]` and `last_delta: VecBuffer[DeltaEntry[R]]`. All fields of `Rel[R]` are `priv`.
- Secondary indexes `[I_1, ..., I_k]`, per-relation `delta`/`next_delta` scratch pools, and Phase 3 DRed / group aggregate B+trees are lowered by the compiler directly into hidden `priv` fields of `F`'s lowered struct alongside each relation handle.
- **No interior pointers:** Every node link is a `u32` slot index inside a `VecBuffer`. Therefore moving `F` (`return flow.new[F]()<out>;`) moves headers bitwise with zero fixup.
- **`<out>` & `Drop` synthesis:** Because every field inside `InRel[R]`, `Rel[R]`, and hidden `__sec_*` fields holds only primitives and `VecBuffer`s (no manual `impl Drop` on `F`), `check/properties.tin` computes `owns_buffer(F) == true` and `preserves_storage`, `flow.new[F]()<out>` propagates the destination scope automatically to each `vec.new[...]()<out>`, and the compiler-synthesized field-wise `Drop for F` releases all pools in reverse order on scope exit or panic unwind.

### 5.4 Infallible Construction and Atomic `AllocErr` Semantics

1. **`flow.new[F]() -> F<out>` (Infallible):** Initializes all `VecBuffer`s to empty (`cap == 0`, `root = NONE_NODE`), matching `vec.new` and `set.new`. Zero allocation occurs until the first `insert` or `step`.
2. **Pre-reserve before commit (Strong Exception / `AllocErr` Safety):**
   - **Single-row `BPlusTree` insert:** For height `h`, splitting up to the root allocates at most `h + 1` leaves/internal blocks minus currently free slots (`free_leaf` / `free_int`). Before mutating *any* node or header across `I_0 .. I_k`, all trees involved compute needed new slots and call `bufs.grow` for both `leaves` and `internal`. If any `grow` returns `AllocErr.OutOfMemory`, no tree has been touched — primary and all secondary indexes stay 100% synchronized.
   - **`flow.step(&!f) -> void ! AllocErr`:** All delta derivations and index pre-reserves execute into scratch buffers before committing updates into any relation's `stable` trees, and `staged_add`/`staged_del` are cleared only once `step` commits. Pre-reserving all `I_0 .. I_k` B+trees per relation together ensures primary and secondary indexes of every relation can never diverge on `AllocErr`.

---

## 6. MIR and LLVM Lowering (Phases 1–3)

### 6.1 Compiler-Synthesized Lowering Targets

For each monomorphized flow type `F`, `check/lower.tin` and `mir/` generate:
- Lowered struct definition `__FlowLayout_<F>` containing `InRel[R]` / `Rel[R]` fields + hidden secondary index fields + Phase 3 scratch/support fields.
- Synthesized functions:
  - `__flow_new_<F>() -> F<out>`
  - `__flow_insert_<F>_<r>(rel: &!InRel[R], row: R) -> bool ! AllocErr`
  - `__flow_remove_<F>_<r>(rel: &!InRel[R], row: R) -> bool ! AllocErr` (Phase 3)
  - `__flow_clear_<F>_<r>(rel: &!InRel[R]) -> void ! AllocErr` (Phase 3)
  - `__flow_step_<F>(f: &!F) -> void ! AllocErr`
  - Per-index total comparators `__flow_cmp_<R>_<idx>(a: R, b: R) -> i8` (marked `@inline` for LLVM).

### 6.2 Phase 1: Append-Only Semi-Naive Fixed Point

Applies to positive, negation-free, aggregate-free flows with no `remove`/`clear`:

1. **Input Delta Materialization:** For each `in` relation `r`, sort/deduplicate `staged_add`, skip rows already present in `r.primary`, insert net-new rows atomically into `r`'s primary + secondary B+trees, populate `delta[r]` (and `last_delta[r]` if `flow.delta` is reachable for `R`), and clear `staged_add`.
2. **Stratum Execution (Ascending `stratum`, `scc_id`):**
   - **Rule Semi-Naive Expansion:** A rule with `m` positive body atoms `P_0, ..., P_{m-1}` expands into `m` delta join variants (executed when `!delta[P_j].is_empty()`):
     `Variant(j):  P_0^{stable} ⋈ ... ⋈ P_{j-1}^{stable} ⋈ P_j^{delta} ⋈ P_{j+1}^{old} ⋈ ... ⋈ P_{m-1}^{old}`
     where on **non-recursive** strata each variant probes upstream deltas produced in *this* `step()` against upstream `stable` (handling multi-step joins like `insert(a); step(); insert(b); step();` accurately in `O(|Δ|)`!).
   - **Recursive Fixed-Point Loop (`is_recursive == true`):**
     - *Base seeding (before loop):* Rules inside `S` whose bodies depend only on strictly earlier strata execute once against upstream `delta`s/`stable` tables to produce initial `delta[H]`, deduplicated against `stable[H]` and committed atomically into `stable[H]`.
     - *Fixed-point iteration:* While any relation in `S` has non-empty `delta`, run all recursive rule delta variants probing intra-SCC `delta`s against `stable`, filter candidate tuples not in `stable[H]`, deduplicate and commit them atomically into `stable[H]` (`I_0..I_k`), and move `next_delta` into `delta`.
3. **Greedy Join Scheduler + Range Probe:**
   - Start with the delta atom `P_j` (iterate sequentially over `delta[P_j]`).
   - Repeatedly pick remaining atom `P` (or negated `!N` once all its non-wildcard variables are bound!) maximizing the longest bound prefix matching an index `I ∈ Indexes(P)`.
   - Evaluate any pure guard `G` immediately once `free_vars(G) ⊆ bound_so_far`.
   - For rule joins the compiler emits one lower-bound seek. The probe stores a leaf ID and offset, reads through linked leaves and stops at the first prefix mismatch or secondary index boundary. A full key requires at most one candidate. The snapshot stays fixed while a rule writes candidates into separate staging buffers.

### 6.3 Phase 2: Stratified Aggregations and Comptime `flow.where`

#### 6.3.1 Aggregations

- By §3.6, every aggregating rule `H(G, agg(expr)) :- body` sits in a strictly higher stratum than every body relation; all body relations are finalized (`stable`) when `H`'s stratum begins.
- **Multi-step handling.** Negation and aggregates consume signed changes as described in §6.4. A changed input can affect many witnesses, so step cost depends on the affected joins and index probes.
- **Accumulator Semantics:**
  - Group witnesses by head key `G = (g_0, ..., g_{k-1})` in an ordered B+tree map `(G -> AggAcc)`.
  - `count()`: increments `u64`/`i128` witness counter by 1; final conversion to head column integer type performs checked cast (`E0604` on overflow).
  - `sum(expr)`: accumulates in signed `i128` (preventing spurious intermediate overflow when inputs cancel or reorder); final conversion to head column integer type checks bounds (`E0604` on overflow).
  - `min(expr)` / `max(expr)`: tracks best value under `__flow_cmp`.
  - **Non-empty groups only:** Groups with `0` matching body witnesses emit no row (`H.len() == 0` if input is empty).

#### 6.3.2 Comptime Closure-AST `flow.where` Contract (`std/meta` + `extras/flow`)

The implementation uses `std/meta/ast` and `@splice` to generate a pair of monotone partition predicates. For example, `r.symbol == symbol && r.price >= lo && r.price < hi && round_lot(r.size)` seeks the interval from `(symbol, lo)` inclusive to `(symbol, hi)` exclusive. The caller’s closure retains its captures for the remaining filter. A helper call or cross-column comparison alone cannot supply an index bound. The following protocol describes the design in terms of equivalent metadata.

1. **Front-End Recognition & Validation:**
   - When resolving a call to `names.flow_where` (`std/flow.where`):
     - Require `rel_arg` to statically resolve to a `&F.rel_name` / `&f.rel_name` projection whose `(FlowDecl, rel_idx)` is known (`E0563` on detached `&Rel[R]` / `&InRel[R]` values whose schema is unknown).
     - Require `pred_arg` to be an inline closure literal `|row| ...` (`E0564` otherwise) and verify predicate purity (§3.7, `E0562`).
     - Validate that every local captured from enclosing scopes is `Copy` (no `&!` mutable captures or non-`Copy` captures).
2. **Compiler AST & Schema Lowering (`lib/std/meta.tin`):**
   - Compiler lowers `rel`'s fixed `Indexes(r)` and column descriptors into static values of `meta.FlowRelSchema` and `meta.FlowPredAst`:
     ```tin
     pub type FlowCmpOp enum[u8] { Eq = 0; Ne = 1; Lt = 2; Le = 3; Gt = 4; Ge = 5; }

     pub type FlowColMeta struct {
         name: &<static>Slice[u8];
         col_idx: usize;
         type_id: TypeId;
         is_signed: bool;
         bit_width: u16;
     }

     pub type FlowIndexMeta struct {
         index_id: usize;
         col_order: &<static>Slice[usize];
     }

     pub type FlowRelSchema struct {
         rel_name: &<static>Slice[u8];
         cols: &<static>Slice[FlowColMeta];
         indexes: &<static>Slice[FlowIndexMeta];
     }

     pub type FlowPredTerm struct {
         col_idx: usize;
         op: FlowCmpOp;
         is_const: bool;      // true => compile-time constant slot; false => captured Copy slot
         source_idx: usize;   // index into call site's constant / capture expression table
         conjunct_bit: u64;   // bit identifying this conjunct in normalized `&&` conjunction
     }

     pub type FlowPredAst struct {
         conjunct_count: usize;
         indexable_terms: &<static>Slice[FlowPredTerm]; // simple `r.col <op> invariant_val` terms
         has_residual: bool;
     }
     ```
     *(Normalized predicates canonicalize swapped comparisons `5 < r.to` -> `r.to > 5` and top-level `a && b && c` trees into `conjunct_count` conjuncts; any `!=`, `||`, helper call, or cross-column expression `r.a == r.b` sets `has_residual = true`.)*
3. **Comptime Planner Execution (`lib/extras/flow.tin`):**
   - Compiler invokes `flow.plan_where(call_span, schema, pred)` inside the MIR comptime VM (`comptime/eval.tin`):
     ```tin
     pub type WhereBoundKind enum[u8] {
         Eq = 0;
         LowerInc = 1; // >=
         LowerExc = 2; // >
         UpperInc = 3; // <=
         UpperExc = 4; // <
     }

     pub type WhereBound struct {
         col_idx: usize;
         kind: WhereBoundKind;
         is_const: bool;
         source_idx: usize;
         conjunct_bit: u64;
     }

     pub type WherePlan struct {
         index_id: usize;
         eq_prefix_len: usize;
         bounds: &<static>Slice[WhereBound]; // equality bounds first, then optional range lower/upper
         covered_mask: u64;                  // bitmask of conjuncts proved strictly by the B+tree seek
     }

     pub comptime fun plan_where(
         call_span: meta.SourceSpan,
         schema: meta.FlowRelSchema,
         pred: meta.FlowPredAst
     ) -> WherePlan
     ```
   - `plan_where` scores every index `I` in `schema.indexes`:
     - Greedily matches leading index columns `I.col_order[0..k]` that have `Eq` terms in `pred`.
     - On `I.col_order[k]` (either `k == 0` with no equalities, or immediately after an equality prefix), optionally attaches lower (`>=` / `>`) and/or upper (`<=` / `<`) bounds for that single trailing column.
     - **Rejects full scans:** If NO index matches at least `1` equality prefix column OR at least `1` range bound on `col_order[0]`, `plan_where` calls `meta.error_at(call_span, ...)` (`E0724`), printing available index prefixes and suggesting `index rel_name(...)`. (Explicit full scans use `for row in &f.rel`.)
     - Picks the index maximizing `(covered_eq_cols, has_upper + has_lower, index_priority)` (`I_0` wins ties).
4. **MIR Query Lowering:**
   - Rewrites `flow.where(&f.r, |r| ...)` to construct a specialized stack-local `WhereIter[R]` cursor bound to `__sec_<r>_<plan.index_id>` (or `&f.r.primary` when `index_id == 0`) initialized from the captured `Eq`/`Lower`/`Upper` values (`inclusive`/`exclusive` flags handle boundary values like `u32.MAX` without arithmetic overflow).
   - `WhereIter.next(&!self) -> ?R` advances sequentially through `LeafNode` slices until the upper bound fails (early exit!), applying the retained predicate to candidates when residual conditions remain. The iterator uses no heap allocation.

### 6.4 Phase 3: Full DBSP Z-Set Incremental Maintenance

#### 6.4.1 Mode Specialization Soundness Theorem

After monomorphization (`mir/flow_mode.tin`), the compiler assigns **Append-Only Semi-Naive Mode** to flow `F` **if and only if**:
1. Neither `flow.remove` nor `flow.clear` is instantiated for an input handle type of `F`, **AND**
2. Every rule in `F` is strictly positive and aggregate-free (no `!` negations and no aggregates).

Why both conditions are required: inserting into a negated relation (`!whitelisted`) or an aggregated relation (`spend`) produces **retractions** even when `.remove` and `.clear` are never called. Flows violating (1) or (2) compile to **DBSP Incremental Mode**.

#### 6.4.2 Signed Input Staging and Algebraic Z-Set Deltas (Non-Recursive Strata)

1. **Coalesced Input Z-Set Staging:** Each `in` relation buffers `staged_add` and `staged_del` (`cleared: bool`). Between `step()` calls, inserting then removing the same tuple cancels (`0` net delta); calling `clear` drops `staged_add` and marks committed rows deleted unless re-inserted before `step()`.
2. **Bilinear Join Delta (`Δ(P_0 ⋈ ... ⋈ P_{m-1})`):**
   Each body variant carries signed weight `±1` per matching tuple combination (`ΔP` contributes `±1` per `Add`/`Remove`, `P_old`/`P_new` contributes `+1` while in set):
   `Δ(P_0 ⋈ ... ⋈ P_{m-1}) = Σ_{j=0}^{m-1} ( P_0^{new} ⋈ ... ⋈ P_{j-1}^{new} ⋈ ΔP_j ⋈ P_{j+1}^{old} ⋈ ... ⋈ P_{m-1}^{old} )`
3. **Antijoin Delta (`Δ(J ▷ N)`):**
   `Δ(J ▷ N) = (ΔJ ▷ N^{new}) - (J^{old} ⋉ ΔN)`
   Simultaneous insert/delete cancellation (`+1` to both `J` and `N`, or `-1` from both) evaluates algebraically to `0`. Multiple negated atoms fold left across this identity (`▷ N_1 ▷ N_2 ...`).
4. **Set Projection Support (`distinct`):**
   Each non-recursive, non-aggregating `rel` in incremental mode maintains a witness multiplicity `support: i64` per present tuple `R` in a parallel tree:
   - Transition `0 -> >0`: insert `R` into `stable[H]` and emit `(DeltaKind.Add, R)`.
   - Transition `>0 -> 0`: remove `R` from `stable[H]` and emit `(DeltaKind.Remove, R)`.
   - Transition `>0 -> >0`: adjust `support` only (zero output delta).
5. **Incremental Group Aggregates (`O(log N)` per witness change):**
   For each group key `G`:
   - `count`: update signed `count_acc: i128` (`0 -> >0` adds group; `>0 -> 0` removes group; value change emits `Remove(old)` + `Add(new)`). Checked cast (`E0604`) runs only on committed output counts.
   - `sum(v)`: maintain `support: u32` and `sum_acc: i128`. Adding `(+1, v)` adds `+v`; retracting `(-1, v)` subtracts `v`. Group disappears iff `support == 0` (correctly preserving `(G, 0)` when non-empty rows sum to `0`!).
   - `min(v)` / `max(v)`: maintain group `support: u32` plus an ordered per-group value multiset B+tree keyed by `(G, v) -> mult: u32`. Retracting the active minimum/maximum deletes `(G, v)` when `mult` hits `0` and recovers the new minimum/maximum in `O(log N)` via single cursor `seek_lower`/`seek_upper` on group `G`.

#### 6.4.3 Cyclic Recursive Strata: DRed (Delete → Rederive → Re-Insert)

Naive Z-set witness reference counting is **unsound on cyclic rules with deletions**: if `reach(1)` supports `reach(2)` and `reach(2)` supports `reach(1)`, deleting root `edge(0, 1)` leaves phantom `support == 1` on both nodes indefinitely.

Therefore, whenever negative deltas (`DeltaKind.Remove`) enter a **recursive stratum (`is_recursive == true`)**, `flow.step` runs **DRed**:

1. **Snapshot (`pre_stable`):** Preserve set memberships (or track symmetric difference bit/set) before updating stratum `S`.
2. **Over-Delete:** Propagate incoming `Remove` deltas forward through recursive rules in `S` ignoring alternative supports (`over_deleted` set), removing every transitively reached candidate tuple from `stable[r]`.
3. **Rederive:** For every candidate `t ∈ over_deleted`:
   - Test whether `t` is still derivable via base rules (from surviving earlier strata) OR via surviving `stable` tuples inside `S`.
   - Restore surviving tuples `t` back into `stable` and push into `rederive_delta`.
4. **Positive Semi-Naive Fixpoint:** Combine `rederive_delta` with incoming positive `Add` deltas from prior strata and run Phase 1 semi-naive fixpoint to convergence.
5. **Exact Set Delta Emission:** Compute net set delta `(pre_stable -> post_stable)`: tuples in `pre_stable \ post_stable` emit `DeltaKind.Remove` to `Δ[r]` (`last_delta`), tuples in `post_stable \ pre_stable` emit `DeltaKind.Add`, triggering exact downstream strata cleanly without false cycles or spurious retractions. (When recursive strata receive *only* positive `Add` deltas on a step, DRed short-circuits directly to Phase 1 semi-naive!)

---

## 7. `extras/flow` Module API and Borrow Contracts

### 7.1 Public Types and Trait Implementations (`lib/extras/flow.tin`)

```tin
enable @internals

import _col "std/col"
import _iter "std/iter"

pub alias std.InRel = InRel
pub alias std.Rel = Rel
pub alias std.Delta = Delta
pub alias std.DeltaKind = DeltaKind
pub alias std.DeltaEntry = DeltaEntry
pub alias std.FlowRel = FlowRel

// Sealed marker trait implemented only for `InRel[R]` and `Rel[R]`.
pub type FlowRel trait {
    type Row: Copy;
}

pub type DeltaKind enum[u8] {
    Add = 1;
    Remove = 2;
}

pub type DeltaEntry[R: Copy] struct {
    kind: DeltaKind;
    row: R;
}

pub type InRel[R: Copy] struct {
    priv primary: BPlusTree[R];
    priv last_delta: VecBuffer[DeltaEntry[R]];
    priv staged_add: VecBuffer[R];
    priv staged_del: VecBuffer[R];
    priv cleared: bool;
}

pub type Rel[R: Copy] struct {
    priv primary: BPlusTree[R];
    priv last_delta: VecBuffer[DeltaEntry[R]];
}

pub type RelIter[R: Copy] struct {
    // Compiler-private primary B+tree leaf cursor state (implements `Iter[Item = R]`).
    priv _state: usize;
}

pub type WhereIter[R: Copy] struct {
    // Compiler-private B+tree cursor, range bounds, and residual filter state (implements `Iter[Item = R]`).
    priv _state: usize;
}

pub type DeltaIter[R: Copy] struct {
    priv entries: &Slice[DeltaEntry[R]];
    priv idx: usize;
}

pub type Delta[R: Copy] struct {
    priv entries: &Slice[DeltaEntry[R]];
}
```

#### Standard Trait Integrations

| Type | `Iterable` (`Item`) | `Len` | `Contains` (`Key`) | `Iter` (`Item`) |
| --- | --- | --- | --- | --- |
| `InRel[R]` | `Item = R`, `Iter = RelIter[R]` | Yes | `Key = R` | — |
| `Rel[R]` | `Item = R`, `Iter = RelIter[R]` | Yes | `Key = R` | — |
| `Delta[R]` | `Item = DeltaEntry[R]`, `Iter = DeltaIter[R]` | Yes | — | — |
| `RelIter[R]` | — | — | — | `Item = R` |
| `WhereIter[R]` | — | — | — | `Item = R` |
| `DeltaIter[R]` | — | — | — | `Item = DeltaEntry[R]` |

This enables standard generic iteration and collection helpers immediately:
- `for row in &g.edge { ... }` and `for row in &g.reach { ... }`
- `for row in flow.where(&g.reach, |r| r.from == start) { ... }` (plus trailing closure syntax `flow.where(&g.reach) |r| { return r.from == start; }`)
- `for d in flow.delta(&g.reach) { ... }`
- `col.len(&g.reach)`, `col.contains(&g.reach, row)`, `col.count(&g.reach)`, `col.to_vec(&g.reach)?`

### 7.2 Public Functions (`lib/extras/flow.tin`)

| Signature | Phase | Semantics |
| --- | --- | --- |
| `pub fun new[F]() -> F<out>` | 1 | Infallible zero-allocation construction of flow `F` in `<out>` scope. Rejects non-flow `F` (`E0563`). |
| `pub fun step[F](f: &!F) -> void ! AllocErr` | 1 | Atomically flushes staged `in` changes, runs fixpoint/DBSP strata, populates reachable `Delta`s, and commits `stable`. |
| `pub fun insert[R: Copy](rel: &!InRel[R], row: R) -> bool ! AllocErr` | 1 | Stages insertion of `row` for the next `step`. Returns `true` if `row` becomes net-present relative to committed+staged state; `false` if already present. Rejects `&!f.derived_rel` (`E0555` / `E0501`). |
| `pub fun remove[R: Copy](rel: &!InRel[R], row: R) -> bool ! AllocErr` | 3 | Stages deletion of `row` for the next `step`. Returns `true` if `row` was net-present; `false` if absent. |
| `pub fun clear[R: Copy](rel: &!InRel[R]) -> void ! AllocErr` | 3 | Clears pending adds and stages deletion of all committed rows in `rel` for the next `step`. |
| `pub fun contains[C: FlowRel](rel: &C, row: C.Row) -> bool` | 1 | `O(log N)` membership probe on committed `primary` B+tree. |
| `pub fun len[C: FlowRel](rel: &C) -> usize` | 1 | Returns committed row count (`O(1)`). |
| `pub fun where[C: FlowRel](rel: &C, pred: &fun(C.Row) -> bool) -> WhereIter[C.Row]` | 2 | Comptime-planned indexed seek + inlined filter iterator over committed tuples (`E0563`/`E0564`/`E0724` if invalid/unindexed). |
| `pub fun delta[C: FlowRel](rel: &C) -> Delta[C.Row]` | 3 | Returns committed net `Add`/`Remove` tuples produced for `rel` by the most recent `flow.step(&!f)` (empty before first `step`). |

**Snapshot Consistency Contract:** `insert`, `remove`, and `clear` stage input mutations without modifying committed `primary` trees until `flow.step(&!f)` runs. Therefore `len`, `contains`, `for row in &f.rel`, `where`, and `delta` always observe a mutually consistent post-`step` snapshot, and an `AllocErr` inside `step()` never leaves `in` and derived `rel`s out of sync.

### 7.3 Borrow Checker and Storage Invalidation Rules

1. **Standard field & whole-struct invalidation (`E0419`):**
   - `for row in &f.reach`, `it := flow.where(&f.reach, ...)`, and `d := flow.delta(&f.reach)` hold shared borrows of `f.reach` (derived from `f`).
   - Calling `flow.step(&!f)` takes `&!f` (exclusive whole-flow borrow) -> conflicts with any live borrow/iterator/delta view on *any* relation of `f` (`E0419`).
   - Calling `flow.insert(&!f.edge, ...)` / `remove` / `clear` takes `&!f.edge` -> conflicts with any live borrow/iterator/query on `&f.edge` (`E0419`), while disjoint `&f.reach` borrows remain valid until `flow.step(&!f)`!
2. **No borrow escape (`E0418` / `E0420`):** Returning or storing `WhereIter[R]`, `RelIter[R]`, or `Delta[R]` derived from a local flow triggers `E0418`/`E0420` cleanly; row values yielded by iteration are `Copy`, so yielded values outlive the iterator freely.
3. **`<out>` and `VecBuffer` scope propagation:** Returning `flow.new[F]()<out>` preserves caller `<out>` storage without hidden heap leaks; callers consume `F` via move, return, or `defer Drop.drop(f);` (`E0415` otherwise).

---

## 8. Worked Examples

### 8.1 Phase 1: Graph Reachability with Explicit Storage Scope

```tin
import flow "extras/flow"
import io "std/io"

pub type Reachability flow {
    pub in edge { from: u32; to: u32; };
    pub rel reach { from: u32; to: u32; };

    index edge(to, from);
    index reach(to);

    reach(x, y) :- edge(x, y);
    reach(x, z) :- edge(x, y), reach(y, z);
}

fun build_graph() -> Reachability<out> ! AllocErr {
    g := flow.new[Reachability]()<out>;
    _a := flow.insert(&!g.edge, Reachability.edge { from = 1, to = 2 })?;
    _b := flow.insert(&!g.edge, Reachability.edge { from = 2, to = 3 })?;
    _c := flow.insert(&!g.edge, Reachability.edge { from = 3, to = 1 })?; // cycle safe
    flow.step(&!g)?;
    return g;
}

fun main() {
    run() or (err) {
        return;
    };
}

fun run() -> void ! AllocErr {
    g := build_graph()?;
    defer Drop.drop(g);
    for r in &g.reach {
        if r.from == 1 && r.to == 3 {
            io.write_stdout(b"reachable\n") or (_err) {
                return;
            };
        }
    }
}
```

### 8.2 Phases 2 & 3: Streaming Fraud Monitor (Negation, Aggregates, `flow.where`, DBSP Deltas)

```tin
import flow "extras/flow"
import io "std/io"

pub type FraudMonitor flow {
    pub in tx { id: u64; account: u64; amount: u64; };
    pub in whitelisted { account: u64; };
    pub rel spend { account: u64; total: u64; };
    pub rel tx_count { account: u64; total: u64; };
    pub rel suspect { account: u64; };

    index tx(account);

    spend(acct, sum(amt)) :-
        tx(_, acct, amt),
        !whitelisted(acct);

    tx_count(acct, count()) :-
        tx(_, acct, _),
        !whitelisted(acct);

    suspect(acct) :-
        spend(acct, total),
        total > 10000;
}

fun monitor() -> void ! AllocErr {
    m := flow.new[FraudMonitor]();
    defer Drop.drop(m);

    _t1 := flow.insert(&!m.tx, FraudMonitor.tx { id = 1, account = 42, amount = 6000 })?;
    _t2 := flow.insert(&!m.tx, FraudMonitor.tx { id = 2, account = 42, amount = 5500 })?;
    _w1 := flow.insert(&!m.whitelisted, FraudMonitor.whitelisted { account = 42 })?;
    flow.step(&!m)?;

    // Whitelisted at t0 => not suspect yet. `flow.where` uses `index tx(account)` + residual `amount`.
    for row in flow.where(&m.tx, |t| t.account == 42 && t.amount >= 6000) {
        _seen := row.id;
    }

    // Removing the exemption lets the aggregate and downstream rule see the transactions.
    _rw := flow.remove(&!m.whitelisted, FraudMonitor.whitelisted { account = 42 })?;
    flow.step(&!m)?;

    for d in flow.delta(&m.suspect) {
        match d.kind {
            DeltaKind.Add -> {
                io.write_stdout(b"flagged\n") or (_err) {
                    return;
                };
            }
            DeltaKind.Remove -> {
                io.write_stdout(b"cleared\n") or (_err) {
                    return;
                };
            }
        }
    }
}
```

### 8.3 Phase 3+: Compiler Borrow / Liveness Analysis (Enum Columns + Stratified Recursion)

```tin
import flow "extras/flow"

pub type BorrowKind enum[u8] {
    Shared = 0;
    Mut = 1;
}

pub type BorrowCheck flow {
    pub in cfg_edge { from: u32; to: u32; };
    pub in loan_issued { point: u32; loan: u32; place: u32; kind: BorrowKind; };
    pub in loan_killed { point: u32; place: u32; };
    pub in loan_used { point: u32; loan: u32; };

    pub rel live_loan { point: u32; loan: u32; };
    pub rel conflict { point: u32; loan_a: u32; loan_b: u32; };

    index loan_issued(loan);
    index loan_killed(point, place);
    index live_loan(point, loan);

    live_loan(p, loan) :- loan_issued(p, loan, _, _);
    live_loan(next, loan) :-
        live_loan(p, loan),
        cfg_edge(p, next),
        loan_issued(_, loan, place, _),
        !loan_killed(next, place);

    conflict(p, a, b) :-
        live_loan(p, a),
        loan_used(p, b),
        a != b,
        loan_issued(_, a, place, BorrowKind.Mut),
        loan_issued(_, b, place, _);
}
```

*Stratification check:* `loan_killed` (stratum 0) has a `Strict` edge into recursive `live_loan` (stratum 1); `live_loan`'s self-edge `live_loan -> live_loan` is `Plain`, so the SCC stratifies cleanly.

---

## 9. Phased Rollout, Seed Policy, and Verification Plan

### 9.1 Implementation Phases

- **Phase 1 (Core Flows, Positive Rules, Indexes, B+Tree Storage):**
  - Lexical `RuleDef` (`:-`), contextual parsing & recovery (`flow`, `rel`, `index`), formatter & IDE symbols, `tables.tin`/`wellknown.tin` tables.
  - Inline row struct synthesis (`Flow.rel`), `FlowRow` validation (`E0550`–`E0554`, `E0556`, `E0559`, `E0562`), primary + secondary B+trees (`<out>`, `Drop`), `extras/flow` core (`new`, `step`, `insert`, `contains`, `len`, `Iterable`/`Len`/`Contains`).
  - Append-only semi-naive lowering with cyclic positive recursion and greedy join planner.
- **Phase 2 (Stratification, Negation, Aggregates, `flow.where`):**
  - Tarjan SCC stratification (`E0561`), negation `!atom`, body expression desugaring, aggregates `count()` / `sum` / `min` / `max` (`E0557`, `E0558`, `E0560`).
  - `std/meta` `FlowRelSchema`/`FlowPredAst` + comptime `std/flow.plan_where` + zero-alloc `WhereIter` (`E0563`, `E0564`, `E0724`).
- **Phase 3 (DBSP Z-Set Incremental Engine + `.remove`/`.clear`/`.delta`):**
  - Mode specialization theorem (§6.4.1).
  - Signed Z-set staging (`remove`, `clear`), bilinear join/antijoin deltas, per-group incremental aggregates (`O(log N)` `(G, V)` min/max B+tree), cyclic DRed on recursive strata, and `flow.delta` (`Delta[R]`).
- **Phase 4 (Bootstrap Seed Minimal Subset, If Adopted by `compiler/src/`):**
  - Per [DECISIONS.md](DECISIONS.md), only after `compiler/src/` adopts `flow` internally: add minimal positive `flow` lowering to `bootstrap/src/` (no semantic/stratification/borrow diagnostics in the Rust seed; positive `evals/bootstrap/` fixture only) and verify fixed-point bootstrap (`scripts/selfhost.sh`).

### 9.2 Verification Plan (`evals/extras/flow/`)

Add concrete fixtures per phase under `evals/extras/flow/` and keep `scripts/diagnostics-coverage.sh` passing (`flow` added to suite filter):

#### Phase 1 Eval Cases

| Case | Kind | Verifies |
| --- | --- | --- |
| `flow_reachability_cycle` | Positive | Cyclic positive recursion converges, deduplicates, iterates in primary column order |
| `flow_incremental_multi_step` | Positive | Binary join `a(x,y), b(y,z)` across `insert(a); step(); insert(b); step()` hits all `m` delta variants |
| `flow_named_and_inline_rows` | Positive | Both `in e: ExternalRow` and inline `Flow.rel { ... }` construction/naming (`Flow[T].rel` generic flow) |
| `flow_named_atom_puns` | Positive | Named-field rule atoms `r { x, y = y + 1, .. }` parity with positional rules via `same_as=` |
| `flow_out_scope_return_mem` | Positive | `<out>` return from `build_graph()`, automatic `Drop` cleanup, verified leak-free with `--mem-hooks` |
| `flow_enum_cols_and_nested_struct` | Positive | Fieldless `enum[u8]` & nested `Copy` struct columns sort/join deterministically |
| `flow_alloc_err_atomic` | Positive | Simulated OOM (`std/mem` test hook) in `insert` / `step` preserves prior consistent index state with zero leaks |
| `diag_flow_empty`, `diag_flow_empty_inline_rel`, `diag_flow_priv_inline_field` | Negative (`E0205`–`E0207`) | Exact parser diagnostic templates & recovery |
| `diag_flow_duplicate_rel`, `diag_flow_dup_inline_field` | Negative (`E0325`, `E0305`) | Duplicate relation / inline field diagnostics |
| `diag_flow_row_*` (`non_struct`, `linear_col`, `float_col`, `borrow_col`, `payload_enum`, `recursive`) | Negative (`E0550`, `E0517`) | Full `is_flow_key_type` rejection coverage |
| `diag_flow_arity`, `diag_flow_rule_writes_in`, `diag_flow_insert_into_rel`, `diag_flow_unknown_rel`, `diag_flow_head_wildcard`, `diag_flow_head_rest`, `diag_flow_index_dup_col` | Negative (`E0551`–`E0556`) | Arity, `in`/`rel` directionality, head wildcards, index duplicates |
| `diag_flow_unbound_head`, `diag_flow_unbound_guard`, `diag_flow_impure_guard` | Negative (`E0559`, `E0562`) | Range-restriction & MIR transitive purity checks |
| `diag_flow_borrow_step_invalidated` | Negative (`E0419`) | `flow.step(&!f)` inside `for row in &f.reach` |
| `flow_fmt_roundtrip` | Tooling | `tinfold fmt` idempotence on rules, `:-`, inline `{ ... }`, `index`, `flow.where` |

#### Phase 2 Eval Cases

| Case | Kind | Verifies |
| --- | --- | --- |
| `flow_stratified_negation_wild` | Positive | Antijoin `!ban(x, _)` existential wildcard & non-recursive/upstream stratified negation |
| `flow_aggs_all` | Positive | `count()`, `sum()`, `min()`, `max()` across multiple groups & enum/int keys + empty-group suppression |
| `flow_where_indexed_ranges` | Positive | `flow.where` matching equality prefix + `<`/`<=`/`>`/`>=` bounds + boundary `u8.MAX` seek + trailing closure |
| `flow_where_residual_filter` | Positive | Partial index seek + residual `!=` / `||` / computed predicate + zero heap allocs (`--mem-hooks`) |
| `flow_where_multi_step_retract_neg_agg` | Positive | Adding to `!ban` or base table updates `spend` & downstream `suspect` across `step()` calls |
| `diag_flow_unbound_neg` | Negative (`E0559`) | Unbound named variable `y` in `!ban(x, y)` |
| `diag_flow_agg_in_body`, `diag_flow_nested_agg`, `diag_flow_agg_type`, `diag_flow_agg_arity`, `diag_flow_agg_multi_rule` | Negative (`E0557`, `E0558`, `E0505`, `E0560`) | Exact aggregate placement, type, arity, and single-rule diagnostics |
| `diag_flow_unstratified_neg`, `diag_flow_unstratified_agg` | Negative (`E0561`) | Direct and indirect negation & aggregate cycles |
| `diag_comptime_flow_unindexed_where` | Negative (`E0724`) | Uncovered `flow.where` emits comptime `meta.error_at` listing available indexes |
| `diag_flow_where_detached`, `diag_flow_where_non_literal`, `diag_flow_impure_where`, `diag_flow_borrow_where_invalidated` | Negative (`E0563`, `E0564`, `E0562`, `E0419`) | Detached handle, closure literal rule, impurity, borrow invalidation |
| `panic_flow_sum_overflow` | Panic (`E0604`, exit `3`) | `sum()` result overflowing narrow output integer column (`u8`) |

#### Phase 3 Eval Cases

| Case | Kind | Verifies |
| --- | --- | --- |
| `flow_dbsp_remove_clear_antijoin` | Positive | `.remove` / `.clear`, staging cancelation before `step`, simultaneous `ΔJ` + `ΔN` antijoin algebra |
| `flow_dbsp_dred_cyclic_delete` | Positive | Self-supporting cyclic graph (`1 -> 2 -> 1`): deleting root retracts cycle cleanly (`reachable.len() == 0`), while secondary bridge preserves true support |
| `flow_dbsp_agg_min_max_retract` | Positive | Retracting current `min`/`max` falls back to next extreme; retracting last row removes group; zeroed `sum` stays present while `support > 0` |
| `flow_dbsp_delta_stream` | Positive | Exact `DeltaKind.Add` / `DeltaKind.Remove` order and cancellation via `flow.delta` |
| `flow_dred_closure_oracle` | Positive | Nonlinear recursive closure and every signed delta compared with Warshall’s algorithm over 100 batches |
| `flow_dbsp_abort` | Positive | Retry after rollback and bounded rederivation storage under duplicate proposals |
| `flow_append_only_mode`, `flow_generic_retract` | Positive | Support storage elision and preserving witnesses when a generic helper retracts a row |
| `flow_dbsp_no_alloc_leak_churn` | Positive | 1,000 insert/remove/clear/step cycles under `--mem-hooks` with bounded freelist node reuse |
| `diag_flow_remove_from_rel`, `diag_flow_borrow_delta_invalidated` | Negative (`E0555`, `E0419`) | `.remove`/`.clear` on derived `rel`; mutating flow while `Delta[R]` view is live |
