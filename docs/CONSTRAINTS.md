# Data constraints

## Implemented subset

The language supports [pairs](LANGUAGE.md#pair-constraints),
[quantified slice constraints](LANGUAGE.md#quantified-slice-constraints),
[sorted slices](LANGUAGE.md#sorted-slices) and
[index arguments and results](LANGUAGE.md#index-results). Check an invariant when its
owner is built. Pass the constrained value through function arguments
and results. [Operation proofs](PROOFS.md#using-constraints-at-the-operation)
describe exactly when a check can disappear.

| Owner in the compiler | Fact and use |
| --- | --- |
| [Visible diagnostic span](../compiler/src/span.tin) | Ordered endpoints justify width subtraction. Raw diagnostic offsets may be reversed after remapping. |
| [MIR program](../compiler/src/mir/view.tin) | Instruction and span counts match. Function and name counts match. A successful read covers the paired index. |
| [Line rows](../compiler/src/diagnostics/sites.tin) | Each line start has a file. |
| [Formatter](../compiler/src/format/pieces.tin) and [IDE](../compiler/src/ide/match.tin) | Pair tokens with roles and argument facts with shapes before walking them. |
| [Panic messages](../compiler/src/driver/native.tin) | Check endpoint order, containment and non-overlap in one traversal. The following slice needs both order and containment. |
| [Module search](../compiler/src/driver/modules.tin), [library search](../compiler/src/driver/manifest.tin), [token search](../compiler/src/format/imports.tin), [target searches](../compiler/src/driver/toolchain.tin) and [error lookup](../compiler/src/tables.tin) | Every present result indexes its input, independent of how current callers use it. |
| [Runtime marker](../compiler/src/driver/runtime_object.tin), [first register](../compiler/src/check/assembly.tin) and [primitive row](../compiler/src/tables.tin) | The length is a valid missing-value sentinel. It can end a prefix but cannot index an element. |

## Compiler applications

The 17 additional searches found by scanning for returned range indices
now declare their bounds. When a lookup only needs to read its owner,
use a shared reference so that a call cannot invalidate the range.

| Searches | Evidence |
| --- | --- |
| [Files](../compiler/src/ide/index.tin), [external libraries](../compiler/src/driver/paths.tin), [shown functions](../compiler/src/interp/shown.tin), [flow helpers](../compiler/src/syntax/flow_check_names.tin) | Return the induction variable over the owner's field. The external resolver requires that same bound as an argument. |
| Three [standard traits](../compiler/src/check/ownership.tin), three [namespace searches](../compiler/src/check/namespaces.tin), [metadata module](../compiler/src/check/meta_info.tin) | Match the complete field path. Validate a parent module obtained from the import map. Forward a successful child lookup through `?`. |
| [Backing arguments](../compiler/src/check/backing.tin) and [type parameters](../compiler/src/check/lookup.tin) | Return a relative position within the range. |
| [Token recovery](../compiler/src/ide/recover_target.tin) and [function at PC](../compiler/src/interp/machine.tin) | Check a saved candidate or fallback entry before returning it. Recovery passes the result to three helpers requiring a valid token index. |
| [Open files](../compiler/src/interp/files.tin) and [metadata interning](../compiler/src/check/meta_registry.tin) | Overwriting a closed slot preserves the length. An append establishes a new final index. Reserve the parallel metadata slot first and return no index on failure. |

## Further opportunities

Other recurring patterns require more than a loop index.

* [Line lookup](../compiler/src/diagnostics/sites.tin) also depends on sorted starts. Prove order while appending lines across file boundaries before carrying that fact into binary search. A second full scan would add work. A floor index also needs a nonempty table and a suitable first key.
* [Path scanning](../compiler/src/check/namespaces.tin) and [import scanning](../compiler/src/driver/import_rules.tin) advance from a caller-supplied cursor. The result can exceed the length if the input already does. These need an entry bound and a loop invariant.
* [MIR clone lookup](../compiler/src/mir/specialize.tin) returns an ID into the function table. A bound against the searched clone table would be wrong. Relate each entry to the function table at publication.
* [MIR pruning](../compiler/src/mir/reachable.tin) edits paired buffers in place. Proving restoration at every exit would let the mutable builder carry the same invariant as the published view.

Multiple argument clauses, general effect summaries, fallible casts and
restoration blocks remain proposals.

## Proposed design

**Proposal for discussion.** Tinfold already uses [`where` and `proven` for storage](MEMORY.md#storage-tags-and-proofs). This extends them to facts about values. Examples below use proposed syntax and abbreviated compiler types.

**Put each fact on the smallest piece of data that can guarantee it.** A span knows its endpoints are ordered. Only a source can guarantee that all its spans fit its text. A caller need only supply a valid index.

```tin
type Span struct {
    start: usize;
    end: usize;
    where start <= end;
}

type Source<s> struct {
    text: &<s>Slice[u8];
    spans: &<s>Slice[Span];

    where for span in spans {
        span.end <= text.len;
    }
}

fun width(src: &Source, i: usize) -> usize
    where i < src.spans.len
{
    s := src.spans[i];
    return src.text[s.start..s.end].len;
}
```

The caller proves the index. Reading element `i` supplies the upper bound. Copying the span carries the endpoint order. Together they justify the slice, including an empty span at EOF. They do **not** justify reading `src.text[s.start]`. Nor does passing the same span to another source establish containment there.

This builds on the real [Span](../compiler/src/span.tin) and [source buffers](../compiler/src/diagnostics/render.tin). Before migrating, check synthetic spans, sentinels and which buffer each span addresses. Keep raw offsets separate wherever the stronger claim would be false.

## Three operations

| Form | Meaning |
| --- | --- |
| `where p` | Require a proof. A successful check supplies the fact to consumers. |
| `@cast?(T, value)` | Explicitly validate a candidate for constrained type `T`. Return `T ! ConstraintErr`. |
| `if proven(p)` | Select code at compile time using evidence already available. Never evaluate `p` at runtime. |

Only the fallible cast adds a new operator spelling. Keep ordinary `@cast`, result propagation, storage constraints and ordinary checked arithmetic unchanged. No new contract language, proof objects in values or unchecked assumptions.

### Where facts live

| Place | Example | Obligation |
| --- | --- | --- |
| Type alias | `type Nonzero = usize where self != 0;` | Every value satisfies the predicate. |
| Record or payload | `where start <= end;` | Every completed value satisfies the relation between its fields. |
| Parameter relationship | `fun at(xs: &Slice[u8], i: usize) -> u8 where i < xs.len` | Caller proves it on entry. |
| Return relationship | `fun find(xs: &Slice[u8], key: u8) -> ?usize where result < xs.len` | Callee proves it on every present, successful return. |
| Local state | `cursor: Nonzero = 1;` | The type applies to every assignment. |
| Program point | `where write <= read;` | Prove it here. Later writes can invalidate it. |
| Loop | `for read < n where write <= read { ... }` | Prove before the first test and on every back edge, including `continue`. |

Repeat clauses for conjunction. In a value clause on a signature, the contextual name `result` designates the returned value. Such clauses refer to exit-state inputs. Other signature clauses describe entry. Reserve that name only in result clauses and diagnose ambiguity with a parameter of the same name. A `break` carries only facts true along that exit. An empty quantified range satisfies its clause.

Use existing `if`, `match`, range iteration and early returns to introduce local evidence. Use an alias for a persistent constraint on one value and a small record for coupled mutable state. No extra syntax for local contracts, phase markers or predicates.

### Crossing a boundary

```tin
type Nonzero = usize where self != 0;

a: Nonzero = 1;
b := @cast?(Nonzero, input) or 1;
if input != 0 {
    c: Nonzero = input;
}
```

An ordinary assignment needs proof. A known violation is an error. Unknown means the caller must branch or validate. An explicit cast keeps the same result type under all proof outcomes. Proven success folds to success, proven failure to an error. `input?` already propagates an existing error and cannot silently acquire a new meaning.

For records, let the cast take a **candidate literal** directly, as in `@cast?(Span, Span { start, end })?`. Inside this operator only, the outer literal supplies fields without first constructing a valid Span. Check field types and nested invariants normally. An ordinary guard such as `if start <= end` works too. Raw input, foreign code and deserializers must establish the same facts before publishing typed values. A cast cannot manufacture valid storage, references or UTF-8 from arbitrary bits.

Evaluate each input once, validate, then commit. On failure the destination stays unchanged. Side effects of evaluating inputs remain. Follow normal ownership and cleanup rules for consumed candidates. Initially support copyable candidates only. Never copy or roll back a large owning structure implicitly.

### Mutation and dependencies

Track the actual places read by a predicate, including lengths, projections, aliases and the identity of backing storage. A write to an unrelated field preserves evidence. Changing text bytes preserves a length bound but can destroy a UTF-8 fact. Growing a buffer can preserve a numeric bound while invalidating a borrow into its old allocation. Ownership rules still apply.

* For a declared invariant, prove the new state before a field write. Reject a mutable borrow of any field read by the invariant, including a borrow of a subplace or one passed through a call. An exclusive borrow of the whole constrained value retains its obligations.
* For a derived fact, forget it on a possibly overlapping write unless preservation is proved. At control-flow joins keep only facts established on every incoming path. Unknown effects invalidate affected facts. Exclude volatile or concurrently mutable observations without stable access.
* For coupled updates, build a valid replacement. For large buffers keep an unconstrained builder and publish a constrained borrowed view. This allows partial work and allocation failure without exposing an inconsistent value. There is no implicit transaction.

For example, [MIR pruning](../compiler/src/mir/reachable.tin) compacts instructions and spans together. A view can require `where insts.len == spans.len;`. One successful index test then covers both arrays. A builder may truncate them in sequence before publishing the view. Equal lengths alone cannot prove that each span still describes the right instruction.

### Exclusive updates (proposed extension)

For owning records, `relax &!pair restore on exit` permits temporary violations and requires proof of restoration on every exit. The initial implementation uses immutable views and whole-value replacement. The following is future syntax.

```tin
relax &!pair restore on exit {
    vec.push(&!pair.insts, inst)?;
    vec.push(&!pair.spans, span)?;
}
```

This example **must fail** if the second push can return an error after the first has committed. The first failure is safe only if a failed push leaves its length unchanged. Reserve both capacities before changing either length and use operations proved infallible, or restore the first length on the second error path.

1. Enter with exclusive access and establish the declared invariants. Record the places each predicate reads. Keep entry-state facts about the old values separate from current facts.
2. Suspend only clauses a write might falsify. Replacing an element preserves length equality. A push changes one length, invalidating equality and any conclusions that relied on the old length. Unknown writes affect every possibly aliased dependency. A predicate about elements can depend on their entire range.
3. Continue checking reads and writes normally. Until equality is restored, a successful instruction access cannot justify the same index into spans. A helper may borrow a disjoint field or a single affected component under a checked effect summary. Do not expose the incomplete record, allow a component borrow to escape or let a callback observe it.
4. Restore a fact as soon as it follows again. From equal initial lengths and two successful increments equality follows without comparing the new lengths. At joins require evidence on every path. For nested blocks the outer owner keeps its obligations.
5. Prove suspended clauses after cleanup on every edge leaving the block, including fallthrough, `return`, `?`, `break`, `continue` and recoverable panic. Reject an unresolved obligation at that edge and identify the write that suspended it. Disallow potentially unwinding operations while inconsistent unless cleanup can be proved. Never assume rollback, hide a scan or defer a broken invariant to the caller.

### Restoring selected state in a loop (proposed)

`restore pair.insts, pair.spans;` requires proof here of each suspended
clause depending on either place. The compiler derives the clauses from
the state named. Later writes can suspend them again. Leaving the block
always requires all remaining proofs, even without an explicit checkpoint.

```tin
relax &!source restore on exit {
    source.text = shorter;
    for i in 0..source.spans.len {
        if source.spans[i].end > source.text.len {
            source.spans[i].end = source.text.len;
        }
        restore source.spans[i];
    }
}
```

This example assumes raw spans with only the end bound. An ordered span
also requires repairing its start if necessary. The checkpoint proves the
current element on every path reaching the back edge. At iteration `i`
the prefix `0..i` is valid. After the checkpoint the prefix extends through
`i`. Normal exhaustion proves the whole slice, including the empty case.
The proof requires stable length, storage and text bound, and no later
write to an already restored element. For adjacency clauses track each
pair by its right endpoint and include the preceding element in the reads.

A `continue` before restoration leaves a hole unless the skipped element
is independently proved valid. A `break` carries only the proven prefix.
Reject unknown coverage, including arbitrary index permutations, until
another explicit proof covers the remaining range. Never fill a proof gap
with a generated runtime scan. The implemented shared-view checker uses
the simpler returning-guard rule in [PROOFS.md](PROOFS.md#bounded-slice-clauses).

## Specialization is a language decision

The [line index](../compiler/src/diagnostics/sites.tin) stores line starts. A general lookup could choose binary search for an ordered index and a scan for arbitrary input.

```tin
if proven(ordered(starts)) {
    return upper_bound(starts, offset);
}
return count_at_most(starts, offset);
```

Define both paths to count entries at or below the offset, including duplicates. A line number also needs a nonempty index and a first start at or below the offset before subtracting one. Test empty input, duplicates and EOF against the scan. This illustrates an API choice, not a claim that today's indexed lookup scans.

* `if ordered(starts)` executes a test. `if proven(ordered(starts))` asks whether evidence exists. Unknown and refuted both choose the fallback. Only proof of the negation establishes disorder.
* Use a specified, versioned set of front-end rules. Start with exact facts, field projection, copies, branch comparisons, conjunction, transitive unsigned bounds and substitution of a known in-range index into a bounded universal. No general induction or search through arbitrary functions. Both arms must type-check under their available facts. The fallback receives no negative fact.
* Resolve proof queries before optional MIR optimization. Debug, release, interpreter, audit and proof-disabled builds must agree. An optimization timeout cannot change the selected branch. Require equivalent observable results for algorithm specializations as a library contract. The compiler checks safety in both arms and does not claim general equivalence. Treat any change in query rules as a language compatibility decision.
* Specialize direct calls only on the queried answers. Share identical bodies. Limit distinct queries per function by a published language limit with a diagnostic, never by silently changing answers. Preserve today's restrictions on indirect calls until the function type can express the requirements. No runtime proof flags.

**Bootstrap rule.** For value queries in compiler source the C11 seed always selects the fallback of `if proven(p)`. It needs no proof engine. Both implementations must produce the same observable results, including emitted IR and diagnostics. Never use the selected arm to decide language semantics. The compiler built by the seed implements the full selection rules when compiling the next stage. Compare both paths in evals and verify the existing [self-hosting fixed point](COMPILER.md#self-hosting-fixed-point). This proposal leaves storage queries unchanged.

### What can count as evidence?

Start with total, side-effect-free expressions over stable data. Prove the safety of indexing and arithmetic inside a predicate before using its conclusion. Keep checked overflow semantics. For example, prefer `start <= len && count <= len - start` over an unproved `start + count <= len`. A definition cannot establish itself. No circular reasoning between a chosen implementation and its own prerequisites.

Later admit ordinary boolean helpers whose bodies are verified pure, terminating, nonallocating and free of traps. Treat a call as an opaque predicate on its dependencies unless a specified rule unfolds it. A successful explicit guard can supply that fact. Bound quantifiers to finite ranges. Never insert an implicit scan. Initially restrict fallible casts to scalar comparisons and fixed field projections. Use an explicit validator for traversal, or require static evidence. A standalone `where` always requires proof.

## Compiler experiments

### First experiment — spans and paired buffers

The [first measurements](../benchmarks/constraints.md) cover publication and source-site generation. They show one fewer bounds comparison in the loop and no overall speedup.

For a further experiment use [Span](../compiler/src/span.tin), [diagnostic rendering](../compiler/src/diagnostics/render.tin) and [prune](../compiler/src/mir/reachable.tin). Compare an unmodified compiler with one using constrained views on the same inputs. Count checks remaining in emitted IR, validation passes, compiler wall time, peak memory, binary size and source lines. Verify identical diagnostics and source locations. If the existing optimizer already removes a check, count no speed win. Reject a design that rescans every span on every lookup.

### Harder experiment — the reachability queue

In [number_reachable](../compiler/src/mir/reachable.tin), let `n` be the function's instruction count. The caller supplies at least `n` queue slots and `n + 1` numbering slots. During traversal only the first `n` marks participate.

1. Maintain `head <= tail <= n`. Every queued PC is below `n`. Marked PCs correspond exactly to the unique entries in the prefix `queue[0..tail]`.
2. If a successor is out of range or marked, enqueue does nothing. Otherwise there is an unmarked PC, so `tail < n`. The next write fits. Marking it and extending the prefix restores the correspondence.
3. Each PC enters at most once. The traversal terminates after at most `n` pops. The later renumbering phase may discard the correspondence. Its separate sentinel write at index `n` needs that extra slot.

A bound on `tail` alone cannot prove capacity before insertion. The full proof requires cardinality and induction, beyond the initial rules. Keep the existing checked implementation until those steps are independently checkable. A useful diagnostic identifies the missing link between an unmarked PC and spare capacity.

## Downstream uses

Each row needs its own implementation and evidence. The same clauses express the prerequisites.

| Effect | Compiler example and limit |
| --- | --- |
| Bounds and error elimination | A valid function range justifies instruction access. A nonzero divisor excludes division by zero. Preserve declared result types and any other failure paths. |
| Refinement subtyping | An offset below 4096 fits a 12-bit domain. Implication permits widening within one base type. Integer conversions and distinct nominal IDs retain their existing rules. |
| Representation and niches | [Site tables](../compiler/src/diagnostics/sites.tin) use column and line limits. Validate before packing. A nonzero ID can leave zero for `none`. Respect layout, reflection and ABI guarantees. |
| Borrow splitting | Two disjoint function bodies in the same instruction buffer can support separate mutable slices while storage stays stable. Bounds alone do not imply disjointness. |
| State and exhaustiveness | Tie a [MIR](../compiler/src/mir.tin) opcode to valid operands. A restricted opcode domain can rule out match arms. A checked phase view can require resolved IDs before code generation. |
| Canonical identity | A [type interner](../compiler/src/check/intern.tin) can replace structural comparisons with IDs only within a table that proves uniqueness for that equality. Hash equality is insufficient. |
| Algorithm selection | A sorted line index permits binary search. A verified dense ID range permits direct addressing. Neither justifies changing duplicate or missing-key behavior. |
| Parallel work | Distinct output slots for independent function bodies remove one conflict. Also prove stable inputs, no conflicting effects and deterministic diagnostics, failures and publication order. |
| Incremental analysis | A span-only edit may preserve a control-flow fact while invalidating source locations. Cross-build reuse additionally needs dependency tracking, stable identities and versioned cache keys. |
| Test generation | Generate empty, reversed, EOF and foreign-buffer spans. Mutate one premise at a time. Compare checked and specialized paths on the same valid inputs. |
| Agent diagnostics | For a failed byte read, report known `start <= end <= len` and the possible case `start == end == len`. Distinguish a verified counterexample from an incomplete proof. |

## Implementation order

1. Specify the value rules in [PROOFS.md](PROOFS.md) before implementing them. Start with scalar aliases, Span, field writes, guards and fallible validation. Add paired views, bounded element facts and loop clauses next. Keep proof search independent from checking. A failed mandatory proof is a diagnostic. An unproved ordinary array access retains its runtime check.
2. Add direct-call summaries and `proven` selection. The [current MIR prover](PROOFS.md#how-a-proof-works) starts with no caller assumptions. Import only verified facts tied to the correct version of each value. Record facts once per declaration and share them at use sites. Audit eliminated checks and compare behavior with proofs disabled.
3. Before using the feature in compiler source, teach the C11 seed the accepting path and matching runtime behavior, including explicit validation and the fallback for value specialization. Keep rejection in Tinfold. Use existing name tables. Add positive bootstrap cases, positive, negative and exact diagnostic mainline cases, interpreter parity, proof audits, random proof comparisons and self-hosting fixed-point checks per [project instructions](../AGENTS.md).
4. Measure the first experiment before adding richer predicates, graph proofs or automatic layout changes. No speedup is assumed. Keep proof details out of ordinary code when the compiler can derive them.
