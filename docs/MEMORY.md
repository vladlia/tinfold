# Memory and ownership

**Implemented.** Tinfold supports lexical and thread arenas, `with heap`, allocation scopes selected with `f(args)<scope>`, typed arena stores, and scope-aware owning buffers. The compiler checks linear ownership, borrow escapes and inferred invalidation. Supported signatures can use storage tags and `proven(...)`. See the [storage tags and proofs](#storage-tags-and-proofs).

[Ownership and Drop](#ownership-and-drop) defines when a value transfers or is destroyed.

| Kind | Owner | Reclamation |
| --- | --- | --- |
| Local stack | The frame or local scope | When that storage goes out of scope |
| Global heap | A linear owner per program-owned allocation | When its owner releases it |
| Local arena | A lexical arena scope | In bulk when the scope exits |
| Thread arena | The thread | In bulk at thread exit |

The program chooses the scope for dynamic allocation. Inline values and fixed-size temporaries use the stack. The compiler does not promote escaping data to the heap or thread arena.

String literals use process-lifetime read-only storage. For example, `"ready"` has the inferred type `&<static>str`, and `b"ready"` has `&<static>Slice[u8]`. A result declared with this tag promises that exact storage on each successful return. Compile-time evaluation can also publish immutable static data explicitly via `std:meta` (`publish_slice`, `publish_value`), copying live evaluator storage into read-only data with `<static>` provenance rather than retagging `<out>` values; mutable references, non-static borrows, linear/`Drop` owners, and callable objects cannot be published. [Comptime static publication](COMPTIME.md#stage-1b--explicit-static-data-publication--relocations)

## 1. Local stack

Locals, parameters and fixed-size temporaries live in the frame. A stack-local vector descriptor can refer to a buffer in another memory kind. Where the descriptor lives has no effect on the buffer's tag. For example, `v := vec.new[u8]()` creates a local descriptor and selects the current allocation scope for its buffer.

A borrow of a local cannot survive that local. A function can copy local data into its result arena to return it. Frame size is fixed at compile time. Variable-sized temporary data goes into a local arena.

## 2. Global heap

A heap allocation transfers with its linear owner. For example, `vec.with_cap[u8](16)<heap>?` creates a heap-backed vector.

A heap owner's contents keep their storage dependencies. A heap-backed byte vector can survive the request that created it. A heap vector that holds request borrows must be consumed before those borrows end. Moving the owner preserves those dependencies. A heap owner crosses a thread boundary only if its contents are sendable.

The existing allocation limits and heap hooks also apply to heap backing blocks used by arenas. Threading requirements for allocation IDs, hooks and the live bit are in [Memory hooks](RUNTIME.md#allocation-hooks-and-profiling) and [Threads](RUNTIME.md#threads-and-synchronization).

## 3. Local arena scopes

A lexical arena starts empty and reclaims all its storage on normal exit, early return, error propagation, loop exit, or unwind. Pending defers and automatic destructors registered inside the block run before reclamation. Scoped children holding loans into the arena must join before reclamation.

The default and minimum chunk size are 4 KiB. For example, `with arena scratch(8192)` requests an 8 KiB chunk. The size expression is a `usize` evaluated once on entry. An optional second `usize` expression caps total allocated bytes: `with arena scratch(8192, 65536)` returns `AllocErr` for any allocation or in-place buffer growth that would push total bytes allocated from `scratch` above 65,536 (zero-byte allocations still succeed, and earlier allocations stay intact until scope exit). A refill takes the largest of the configured size (capped to the remaining limit when bounded), 4 KiB, and the requested size, then rounds up to a 4 KiB multiple. The aligned bump allocator serves typed objects and containers. Refills link new chunks, so earlier allocations keep their addresses. A failed refill leaves existing chunks available until scope exit.

### Allocation scopes on calls

The suffix `f(args)<scope>` selects an existing allocation scope for a single invocation. The `<` immediately follows the call's closing `)`. The scope can be an active lexical arena, `heap`, or the enclosing function's `out` when its signature names it. Any function call can use the suffix, including calls whose signature does not mention `<out>`.

The caller evaluates the callee expression and arguments in its current scope. In `save(build())<request>`, `build()` runs in that scope and `save` runs in `request`. Unsuffixed calls inherit the current allocation scope, including calls from ordinary helpers. `with arena scratch { ... }` creates an arena and selects it for the block. `f()<scratch>` selects that same arena for the invocation. `with heap { ... }` selects the heap for a block. The surrounding allocation scope resumes when the invocation or block ends. In the absence of an enclosing selection, the thread arena is the default. A deferred call resolves its destination at registration.

An `<out>` result promises the exact scope selected on entry, even if the function opens a nested arena. `<static>` describes read-only data. A function returning `&<static>Slice[u8]` can run as `f()<request>` and still return a static slice.

The selected scope is the default for fresh allocations, including temporary buffers and allocations made by unsuffixed helpers. For example, `append_marker(&!buffer)<scratch>` would still grow an existing `request`-backed buffer in `request`. Growth and release use the allocator carried by the buffer.

For a `VecBuffer[T]<out>` result, the exact backing promise applies to the vector's element slots. A mutable reference, push or reserve can preserve that proof even if `T` owns buffers. The checker separately verifies every stored dependency and invalidates views affected by growth. A helper that may replace the descriptor through an alias can lose the proof (E0424), even for bytes. [Vector return proofs](analysis/VECTOR-RETURN-PROOF.md) explains the conservative cases.

An allocation scope name is available for allocation and call selection. A tag on an input describes its backing or borrow lifetime and grants no allocation authority. Calls returning an input view may select another scope for their temporary allocations. A bare borrowed result allocated by the callee requires arena storage. Allocating a new heap result requires returning its owner.

## Ownership and Drop

A linear value has one owner at a time and owes consumption or cleanup. A move transfers ownership. A borrow leaves ownership with the caller. `Copy` identifies values that can be duplicated. Some types, such as atomics, are move-only without being linear. [Copy bounds](LANGUAGE.md#copy)

Vectors are move-only. Moving a vector preserves its backing allocator and any dependencies of its elements. A heap-backed vector needs cleanup even for bytes. An arena-backed vector needs cleanup only for linear elements. Calling `Drop.drop` directly on a non-linear move-only value such as `vec.new[u8]()<scratch>` compiles to a consuming no-op (still checking moves and borrow invalidation), while a `T: Drop` trait bound rejects it with E0529. Arena exit reclaims the backing in bulk.

The compiler synthesizes standard `Drop` for vectors that need cleanup if every linear element supports `Drop`. It visits initialized elements in reverse order and releases heap backing last. If an element destructor panics, cleanup resumes at the preceding element. A vector of linear elements without `Drop` requires explicit consumption, such as `vec.drop_with`.

The checker distinguishes arena, heap, mixed and parameter backing in type identity. A call returning an owner in `<out>` instantiates its backing from the selected allocation scope. Moves, structural wrappers and generic arguments carry that information. Branches that can deliver either kind of storage retain a cleanup obligation. The descriptor determines whether to free the backing at runtime. Borrow checking still distinguishes the lifetime of each arena.

An unqualified `VecBuffer[T]` in a type-only query has no fixed backing. Only a linear element with `Drop` guarantees a destructor for every backing. At a call such as `release[VecBuffer[u8]](bytes)`, the argument supplies the backing before the checker evaluates `T: Drop`. For heap bytes the bound succeeds and `meta.type_info[T]().has_drop` is true inside the specialization. For scratch bytes the bound fails with E0529.

A backing tag names an allocation destination. A borrow follows a particular owner's storage even when multiple owners use the same allocator. Owning results can use `<out>`.

A function that consumes an owner can name its storage and return an owner in it, as in `fun grow<s>(text: String<s>) -> String<s>`. The result must be the consumed owner or be built from it, so replacing its buffer with one from elsewhere is E0433. The storage name must belong to exactly one parameter (E0432). An optional owner result, such as `?String<s>`, isn't supported.

### Consuming destruction

```tin
type Drop trait {
    fun drop(self: Self);
}
```

- Types supply destructor bodies. A handwritten implementation makes an ordinary custom type linear and move-only. Non-linear values never receive a destructor. Direct `Drop.drop(value)` on a non-linear move-only value or generic `T: DropSafe` parameter compiles to a consuming no-op (preserving move, borrow-invalidation, and `defer` checks), while concrete `Copy` values, manual-drop linear owners without `Drop`, and unsatisfied `T: Drop` bounds fail with E0529. Linear structs and payload enums without a handwritten `Drop` receive an automatic synthesized destructor when all of their linear fields or variant payloads support `Drop` (dropping struct fields in reverse declaration order). The compiler resolves and inserts calls to `Drop.drop`. Collections use this same call.
- Only the destructor's receiver is exempt from automatic cleanup. It must be consumed before any operation that can unwind. Intact `self` cannot move into a binding, call, or aggregate. A struct destructor destructures it, and explicit generic implementations for optionals and results use an exhaustive consuming `match`. Fields and active payloads become ordinary owners with their usual cleanup.
- On fallthrough, return, error propagation, loop exits, and unwind, drop each initialized linear value still owned on that path. A definite move transfers ownership without a source drop. Use an ownership flag or distinct cleanup paths where ownership differs at a join. During argument evaluation, any moved argument still held by the caller remains eligible for cleanup until call entry.
- Drop invalidates the owner and requires conflicting loans to have ended. Run cleanup in reverse registration order alongside defers, before reclaiming dependent arenas. An invocation that has started is never retried. A destructor panic during unwind follows the existing double-panic rule. [Panics](RUNTIME.md#panics-and-recovery)
- For replacement (of a local or struct field whose type supports `Drop`), evaluate the new value first, then install it before dropping the old value. If evaluation fails, the old value remains. If its destructor panics, the replacement is already in place.

### Enum ownership and layout

A fieldless enum has the size and alignment of its unsigned tag and cannot implement `Drop`. A payload enum stores the tag at offset zero. Its alignment is the maximum of the tag and all payload alignments. Round the tag size up to this alignment to obtain the shared payload offset. Add the largest payload size and round up again for the total size. A zero-sized payload still participates in ownership and destruction. Published static values zero padding and unused payload bytes.

A payload enum is linear if any payload is linear or the enum implements `Drop`. Synthesized cleanup dispatches on the discriminant and drops only the active payload. Inline fields drop in reverse declaration order. A handwritten destructor overrides this behavior. Inside the defining module, consuming a variant transfers its fields to the bindings without repeating the outer destructor. Outside the module, a handwritten destructor rules out consuming matches and borrowed payload bindings. Tag reads remain available.

A by-value `match` consumes a linear enum even on a unit arm. Bind every linear field, including in each alternative of an or-pattern. A failed guard leaves the enum intact. Linear bindings become available only after the guard succeeds. A tag-only `is` and `@enum_tag` read without moving. A binding `is` consumes on success. If a later `&&` condition fails, the earlier consumption still counts and automatic cleanup runs before `else`. A manual-drop binding cannot cross that failure path.

Matching a shared or mutable reference projects references to the payload or its fields without consuming the enum. A reference field gains another reference layer. A mutable match gives the guard shared references and the selected body mutable ones. A borrowed match may omit linear fields. Projections retain the storage lifetime and invalidation constraints of the source, including every possible origin across alternatives.

### Destructuring

```tin
let (a, b) = pair;
let (first, _) = next_step()?;
let (only,) = single();
let Pair{left, right} = make_pair();
let Pair{left, _} = pair;
let Pair{right: _, left: first} = pair;
```

Use a flat, exhaustive `let` pattern to unpack a tuple (in any module) or a nominal struct (in its defining module) from any owned expression. Nested patterns and `..` rest patterns are not supported. Both forms also work as `if` and `for` condition-list clauses (`if let (k, v) = opt_pair, k != "" { ... }`), where an optional RHS unwraps or branches to `else` and a non-optional RHS acts as a plain binding clause.

- **Evaluation and ownership.** The RHS expression is evaluated before any pattern bindings enter scope. A `Copy` local on the RHS is copied and remains usable; a move-only or linear local is moved (requiring an intact whole value and invalidating conflicting loans). Destructuring a struct consumes the value without calling its outer destructor.
- **Tuple patterns.** `let (a, b) = expr;` requires a tuple of matching arity (1-tuples require a trailing comma: `let (a,) = expr;`). Each position is an identifier or `_`.
- **Struct patterns.** `let Pair{...} = expr;` requires a matching nominal struct (with generic arguments inferred from the RHS) in its defining module. Account for every field exactly once. A bare `_` takes the field at that position and requires declaration order throughout the pattern. Named fields, including `field: _`, can be reordered in patterns without a bare hole.
- **Holes and cleanup.** A `_` hole may discard any non-linear element or field (including non-linear move-only values such as arena-backed buffers). A linear element or field must be bound even if it implements `Drop` (E0460). Bound locals preserve element/field types, storage scopes, and embedded borrows, and register cleanup in declaration order (running in reverse order at scope exit or unwind).

### Containers and files

- A container destructor consumes its fields and walks the live elements before freeing backing. It advances a local cursor before each element drop. On unwind, the pending cleanup resumes from that cursor. Destruction leaves container metadata and slot bytes untouched. An owning heap backing handle then calls `heap.free` with the pointer and allocation layout. The handle owns storage, and the container owns initialized elements.
- Ordinary insertion owns the pending item until commit and drops it if allocation fails or a callback unwinds before commit. A missing destructor is diagnosed where cleanup is required, identifying the element type. `*_pending` entry points keep the item in a caller-owned optional across potentially unwinding preparation and allocation failure, and `drop_with` supports explicit cleanup. Commit transfers ownership without unwinding. [Recovering insertion](LANGUAGE.md#recovering-insertion)
- `file.open(path, mode)` returns an owned `File`. Use `FileMode.Read` to read and `FileMode.WriteTruncate` to create or truncate. `Drop` closes the handle once. Moving the file transfers the close obligation. Borrowing the file or its handle leaves that obligation with the owner. Explicit, consuming `file.close` reports close errors. Automatic close discards a reported error and never retries or panics because of it.

### Collection element bounds

Use `T: DropSafe` when an implementation owns elements of type `T` and needs to clean up every linear element. A non-linear type satisfies this constraint without acquiring a destructor. A linear type satisfies it when the compiler can resolve its cleanup. Use `T: Drop` when the body needs an unconditional destructor call. For example, `Queue` constrains its item and `Map` constrains its value. A collection of manual owners still needs an explicit consumption strategy.

### Drop name resolution

The compiler loads `std:drop` and resolves `.Drop` and `std.Drop` to its consuming trait. Unqualified `Drop` uses the root alias when local lookup leaves it unshadowed. A user-defined `Drop` is an ordinary trait. Automatic cleanup and explicit standard destructor calls use the standard trait's declaration identity. [Module namespaces](LANGUAGE.md#module-paths-and-visibility)

## Struct backing

The place holding a struct value and the allocations owned by its fields can have different lifetimes. Moving a value copies its descriptors and transfers ownership. The allocations stay where they are. Owning structs do not need to declare `<...>` parameters to participate in `<out>` or use-site scope contracts: an undeclared struct tracks each owning field independently and accepts uniform (`JsonDoc<out>`), field-override (`JsonDoc<out, strings = heap>`), and existential (`JsonDoc<_>`) use-site tags. A [struct storage parameter](LANGUAGE.md#struct-storage-parameters) is optional and ties the fields that mention it (for example, all four buffers of `DirEntries<s>` share `s`, even before the first allocation), while `<heap>` on a field pins that field to heap storage. [Use-site scopes](analysis/USE-SITE-SCOPES.md)

| Result | Vector backing | Element backing |
| --- | --- | --- |
| `VecBuffer[DirEntries]<out>` | Selected by the caller | Deep by default: the same selection for every listing |
| `VecBuffer[DirEntries<_>]<out>` | Selected by the caller | Existential/heterogeneous: each listing hides its own backing |
| `VecBuffer[DirEntries<heap>]<scratch>` | `scratch` arena | Each listing owns heap-backed buffers |

Inside `with arena scratch`, the call `vec.new[DirEntries<_>]()<out>` selects the caller's destination for the vector while leaving elements heterogeneous. Returning the empty vector from this block is valid. Adding a listing from `<out>` or `<heap>` preserves that proof (subject to cleanup obligations). Without `<_>`, `VecBuffer[DirEntries]<out>` propagates `<out>` deeply into every unpinned owning element (stopping at borrows such as `VecBuffer[&Slice[u8]]<out>`), requiring proof of equality with the selected backing. A listing that depends on the shorter-lived `scratch` cannot be stored in an enclosing arena (E0437). [Nested return eval](../evals/mainline/storage/storage_nested.tin)

The compiler checks equality separately from lifetime ordering. Two live arenas can both outlive a call while having distinct identities. A conflicting initializer or mutation fails with E0480. Unavailable evidence can also prevent an exact return (E0424). Growing through an existing descriptor preserves the allocator but can invalidate a loan. Cleanup still follows each descriptor and the element's `Drop` contract.

A function can bind an input's backing with `item: DirEntries<s>`. Reusing `s` in the signature requires equality. The name supplies evidence for arena constraints and `proven`. It grants no permission to allocate. Heap selection does not establish an arena proof, even for two heap-backed values. [Proof eval](../evals/mainline/storage/storage_proven.tin)

The current proof representation identifies whole arguments. For a backing named through a multi-parameter input, vector element or grouped referent, `proven` conservatively yields false. A bound requiring that component alone is rejected. Equality checks at construction and insertion still distinguish individual components. [Independent components](../evals/mainline/storage/storage_components.tin)

## Borrow lifetimes and constraints

A borrowed value that has no name, as in `&f(x)` or `f(x)[lo..hi]` over an array, lives like a local declared at that point: until the enclosing block ends, and in a loop until the round ends. Keeping the borrow longer is E0419, and returning it is E0418.

Today direct calls can infer where an untagged borrowed result came from. Named input lifetime tags are supported for read-only slices and shared owner references. A signature can separately name the element and outer scopes of a slice or vector. Signature bounds relate either named scope to the selected allocation scope.

A borrowed parameter with no lifetime tag is available for the duration of the call. Name a lifetime in the signature to make the returned view or retained borrow part of its contract. Nested tags describe independent lifetimes. In `&<list>Slice[&<src>Slice[u8]]`, `list` tracks the outer list and `src` tracks the path bytes. In `VecBuffer[&<static>Slice[u8]]<out>`, the vector uses the selected scope and retains static paths.

- `where src outlives out` requires the caller to prove that `src` remains valid throughout `out`. The function body can rely on that relationship when it stores a borrow.
- `where out outlives src` requires the reverse relationship. The same scope satisfies either direction. `src == out` expresses exact storage identity.
- `<static>` outlives every scope. An enclosing arena outlives its child. For a heap borrow, the compiler needs a specific owner whose allocation and destruction enclose the destination arena. The owner and its storage must remain valid throughout that arena, including across calls that could move, release, or grow the buffer.

Scope constraints belong on function signatures. A signature can name the storage of a slice and the borrow held in each element. The constraint specifies the relationship the operation requires. In a generic signature, `where T outlives out` requires every embedded borrow in a value of type `T` to outlive `out`, recursively through fields and elements. A scalar such as `usize` carries no borrows, so it satisfies the bound automatically.

### Stores and results

The compiler checks embedded borrows at every arena store, including stores through mutable references, helpers, and containers. An arena can keep borrows from enclosing storage. A store of a shorter-lived borrow fails even if a later write would clear it. The copy constructors can prove a heap borrow outlives a lexical arena when its original vector owner remains valid throughout the arena. The heap allocator by itself gives no lifetime guarantee for a borrow. Bare arena allocations such as `arena.box` require values without individual cleanup obligations.

An `arena.any` snapshot borrows the selected arena and retains all the
payload's source loans. Each must outlive the destination. Copying the
holder into a container preserves those loans. Heap destinations, mutable
loans, opaque captures, erased payloads and move-only values are forbidden.
An `any<out> ! AllocErr` result must use the exact result arena.

A failed call leaves allocations in its caller's arena until that arena ends. When retrying work, use a short-lived arena for each attempt and allocate into the final destination after validation.

### Generic container copies

`col.to_vec(source)<scope>` reads a borrowed `Iterable` and returns an owning `VecBuffer[T]<out> ! AllocErr`, where `T` is the source's item type. Borrow the vector as `&Slice[T]` to get a read-only view tied to the owner. The vector grows through its original allocator regardless of the scope selected at the call that grows it.

`slice.from(source)<scope>` takes a slice and copies it into an exact-length, read-only `&<out>Slice[T] ! AllocErr` backed by the selected arena. The returned slice follows that arena. To allocate a fresh copy on the heap, use `col.to_vec(source)<heap>` and keep its owner.

Both functions copy copyable items in order. A copy of a reference preserves the referent's lifetime. The `where T outlives out` bound applies recursively to these embedded borrows. Producing new linear items requires an explicit operation that constructs them. At an explicit heap copy with `col.to_vec(..)<heap>` or `slice.from`, embedded borrows must be static. `closure.heap` is different: like `vec.push` into a heap vector, it makes a holder that keeps its captures' regions. [Collection APIs](LANGUAGE.md#container-iteration)

### Worked example

The example visits a vector and the slice returned by `view_paths` in `request`. It copies the list into `report` with both constructors, then uses both copies after `request` closes. The path bytes stay in static storage or in the heap vector `packed`, whose lifetime encloses both arenas.

```tin
import col "std:col"
import io "std:io"
import mem "std:mem"
import slice "std:slice"
import vec "std:vec"

fun copy_paths<src>(paths: &Slice[&<src>Slice[u8]])
    -> VecBuffer[&<src>Slice[u8]]<out> ! AllocErr where src outlives out {
    return col.to_vec(paths)<out>;
}

fun view_paths<list, src>(paths: &<list>Slice[&<src>Slice[u8]])
    -> &<list>Slice[&<src>Slice[u8]] {
    return paths;
}

fun print_path(path: &Slice[u8]) {
    io.write_stdout(path)!;
    io.write_stdout(b"\n")!;
}

fun main() {
    packed := col.to_vec(b"reports/january.csvreports/february.csv")<heap>!;
    bytes := &packed;
    split := b"reports/january.csv".len;

    with arena report {
        growing := vec.new[&Slice[u8]]()<report>;
        fixed: &Slice[&Slice[u8]] = [];

        with arena request {
            paths: &Slice[&Slice[u8]] = [b"README.md", bytes[0..split], bytes[split..bytes.len]];
            owned := copy_paths(paths)<request>!;

            for path in owned { print_path(path); }
            view := view_paths(&owned);
            for path in view { print_path(path); }

            fresh := copy_paths(view)<report>!;
            old := mem.replace(&!growing, fresh);
            Drop.drop(old);
            fixed = slice.from(view)<report>!;
        }

        for path in growing { print_path(path); }
        for path in fixed { print_path(path); }
    }
}
```

`copy_paths` copies the entries and checks their embedded borrows against the destination. `view_paths` preserves the list's outer storage. The copy constructors preserve the origins of the path bytes independently of the outer list. [Executable eval](../evals/mainline/collections/container_file_list.tin)

## 4. Thread arena

Each thread's arena is its initial default allocation scope. Code can use a lexical arena for temporary allocations and return a result backed by the thread arena when its signature establishes that lifetime.

Thread arenas open lazily and acquire backing chunks as needed. The main thread's arena is reclaimed after `main` returns or finishes unwinding. `std.env.exit` starts terminal reclamation before exiting the process. If a panic escapes a shutdown hook, the process reports it, reclaims the remaining chunks, and exits with status 3. Execution never resumes with borrows into the closed arena. As with other arenas, a zero-length copy opens the arena if needed and requires no backing chunk. Once shutdown starts, implicit copies into this arena return `AllocErr`. A long-running loop can use a lexical scope to release iteration data before the next iteration.

Scoped loans and thread-local runtime state are described in [Threads](RUNTIME.md#threads-and-synchronization).

## 5. Borrowing

The [language reference](MEMORY.md#storage-tags-and-proofs) describes the implemented scope and storage-tag syntax. The borrow forms below also apply to arena-backed data. See [Decisions](DECISIONS.md) for the seed policy.

### Inferred invalidation

A temporary view requires its owner and the referenced storage to remain valid through the view's last possible use. The compiler rejects a move, release, growth, or other operation that may invalidate a view while it is still in use. After moving an owner, take a fresh view from the new owner. A view stored in an arena must remain valid until that arena closes.

Within one thread, `&!` grants write access. An in-place byte assignment can coexist with a live shared view because it leaves the referenced storage valid. Operations that can invalidate storage require overlapping views to end first. Scoped thread loans separately enforce shared reading or exclusive writing. [Invalidations](MEMORY.md#3-invalidations) · [Scoped threads](RUNTIME.md#threads-and-synchronization)

The compiler infers invalidation from function bodies and propagates it through calls. For example, `vec.push` can grow its buffer, so calling this wrapper can invalidate views into `dst`. The wrapper uses an ordinary mutable parameter.

```tin
import vec "std:vec"

fun append_marker(dst: &!VecBuffer[u8]) -> void ! AllocErr {
    return vec.push(dst, b'!');
}

fun first_byte() -> u8 ! AllocErr {
    buffer := vec.with_cap[u8](1)?;
    vec.push(&!buffer, b'A')?;

    view := &buffer;
    first := view[0];
    append_marker(&!buffer)?;
    return first;
}
```

The view's last use is the assignment to `first`, so the call can grow the buffer. Replacing the code from `view := &buffer` through `return first` with the following makes the view live across the call and is rejected.

```tin
view := &buffer;
append_marker(&!buffer)?;
return view[0];
```

[Function summaries](MEMORY.md#5-function-summaries) describes how the checker maps the wrapper's inferred effect to the caller's buffer.

### Text borrows

A `&str` promises that its bytes are valid UTF-8, so in-place writes are not harmless under one. While a `&str` may still be used, any write that can reach its bytes is E0484. This covers a direct store, a write through `&!`, and a call that writes through an argument. A struct, optional, vector, map, closure or iterator that holds a `&str` counts as a use of it.

```tin
buffer[0] = b'J';                    // fine: no text yet
text := str.from_utf8(&buffer)!;
show(text);
buffer[0] = b'M';                    // fine: `text` is not used again
```

Moving the second write above `show(text)` rejects it. `str.as_bytes(text)` is an ordinary byte slice, so it does not hold the bytes still by itself.

A `&!str` holds its bytes still in the same way, except for writes made through it. Those keep its own range valid UTF-8, so the `&!str` stays usable, and so do the ones it was cut from. Any other view of the same bytes may then start inside a character, so using it later is E0484:

```tin
text := str.from_utf8_mut(&!buffer)!;
part := &!text[0..3];
str.reverse_in_place(part);          // fine: `text` and `part` are still text
str.reverse_in_place(text);          // rejected if `part` is used again
```

The checker follows a `&!str` back to its source through range slices, optionals and calls that take one borrow. A variable that is assigned more than once doesn't count as a source.

Text stored behind a parameter stays in use for the caller. After `out.name = text`, the function may not change the bytes of `text`, even when it doesn't read `out.name` again. A write before the store is allowed, and so is one after `out.name`, or a struct around it, has been given other text. If the function has copied the text out of `out`, the text counts as in use while the copy is, and to the end of the function when the copy is stored somewhere.

A function summary also records which parameters a function views as text. It pairs each with the parameters whose bytes may change while that text is in use. Passing overlapping storage as such a pair, as in `rewrite(&buffer, &!buffer)`, is rejected at the call. A function that is finished with its text before it writes accepts it. An indirect call is assumed to read every argument as text when the program turns any bytes into text.

A call writes through the `&!` borrows its closures captured, whether it calls the closure or receives it as an argument.

A write also goes through a `&!` stored in a vector, array or struct: `items[0][0] = b'M'` changes the buffer that `items[0]` borrows, here or in a helper that is given `items`. Replacing the stored borrow, as in `items[0] = &!other`, changes no text.

Assigning one field of a local struct is fine while text borrows another, as in `p.n = 2` under text from `p.a[..]`.

A value that holds a `&str` next to other shared borrows holds all of them still. Keep an unrelated byte slice outside the struct if its bytes must change while the text is in use.

### Shared borrows: `&T`

- **Type:** `&T` for any `T`. `&Slice[E]` stays the slice type, and `&VecBuffer[E]` is a shared reference to a buffer. A `&T` is a pointer, 8 bytes, and is never linear, even when `T` is.
- **Taking one:** `&x` for a local `x`:

| `x` has type | `&x` gives |
| --- | --- |
| `VecBuffer[E]` or `&!VecBuffer[E]` | `&Slice[E]`, a view, as today |
| `&!T` or `&T` | `&T`, the same pointer |
| anything else, `T` | `&T`, pointing at `x`'s frame slot |

  `&x` where a slice is expected and `x` isn't a buffer is still E0504 ``cannot borrow `{type}` as a slice``. `print_bytes(&x)` keeps its byte view.
- **Coercion:** a `&!T` is accepted wherever a `&T` is expected, a `&!Slice[E]` wherever a `&Slice[E]` is, and a `&!VecBuffer[E]` wherever a `&VecBuffer[E]` is. Nothing converts the other way.
- **Reading through it:** `p.f` reads a field through a `&T` exactly as through a `&!T`, and `p.len` and `p.cap` read a `&VecBuffer`'s header. **A borrow read through a `&` stays shared:** a `&!U` field reads as `&U`, and a `&!Slice[E]` field as `&Slice[E]`. So no chain of reads starting at a `&` reaches anything writable.
- **No writing through it:**
  - assigning `p.f = v` through a `&` is E0504 ``cannot assign to `{path}` through a shared `&` reference``;
  - `&!p.f` through a `&` is E0504 ``cannot borrow `{path}` mutably through a shared `&` reference``;
  - the buffer operations (`push_within_cap`, `heap_grow`, `pop`, element stores) take `&!` and reject a `&` as today (E0504 `builtin_arg`).
- **No moving out:** reading an owned field by value through a `&` is E0413 ``cannot move `{path}` out of a `&` reference``.

### Field-place borrows: `&x.f` and `&!x.f`

- **Syntax:** `&` and `&!` apply to a whole field chain: `&!x.f.g` is `&!(x.f.g)`. The chain starts at a local or parameter, and each step is a struct field, through a `&!` or `&` wherever the chain meets one.
- **Result:** the same as borrowing a local of the field's type, at the field's address:
  - a buffer field gives `&Slice[E]` for `&x.f`, and `&!VecBuffer[E]` for `&!x.f`, or `&!Slice[E]` where that's expected;
  - any other field gives `&F` or `&!F`.
- **Mutability:** `&!x.f` needs every reference the chain passes through to be a `&!`. One `&` anywhere makes it the E0504 error above. `&x.f` works through either.
- **Ownership:** borrowing a field is a use of `x`, not a move, so `x` must not have been moved (E0411). An owned field stays owned by `x`. For example, borrowing `&!state.entries` lets code grow a state's owned buffer. Moving it out with `heap_free(state.entries)` moves the whole state (E0411 on later use).
- **Elements:** `&!x.f[i]` borrows the element, like `&!list[i]` does for a local. It follows the rules above for mutability and ownership. `(&!x.f)[i]` still reads the element by value.

### Closure captures

**Partly implemented** in the Tinfold compiler and the seed: literals and captures, the trailing form, the three function types and their conversions, calls through locals, fields and indexes, `closure.heap`, `&fun` callbacks in `std` (sorting, `col.fold`, `col.each`, the map `*_by` lookups, every `drop_with`, `chan.free_with` and `recovery.discard_pending`), and checks E0473–E0476, E0478, E0418, E0420 and E0539. Planned: precise effect summaries, result tags and the remaining checks, closures for `worker.run`, `thread.spawn`, `thread.spawn_in`, `map.new_with` and `set.new_with`, `std:inspect`, and inlining. [Closures](LANGUAGE.md#closures) · [Decision](DECISIONS.md#10-closures)

A closure copies what it captures when it's created. Its callable object starts in a frame slot. Where it can go from there depends on its kind:

| | Non-escaping `&fun(T) -> R` | Escaping `fun<heap>(T) -> R` |
| --- | --- | --- |
| Environment | a frame slot of the creating function; never allocates | one heap block, made by copying with `closure.heap` (`AllocErr` on failure) |
| Ownership | an ordinary `&` borrow of the slot | a move-only heap owner; its compiler-provided `Drop` frees the block |
| May capture | Copy values, including borrows of locals and of arena data | the same, carried as the owner's regions |
| Lifetime | until the slot is overwritten or the frame ends | until dropped, bounded by any borrowed captures |
| Never captures | move-only values (E0473) | move-only values (E0473) |

**Frame slots.** Each literal has one frame slot, and each evaluation overwrites it, as with [array literals](LANGUAGE.md#array-literals). Evaluating a literal again invalidates `&fun` values from the previous evaluation. Using one is E0474, with a note pointing to `fun<heap>`. Closures created and used within one iteration are unaffected.

**Escaping closures are heap owners holding regions.** `closure.heap(f)` copies `f`'s callable object to the heap, and the new owner carries `f`'s regions, as `VecBuffer[&Slice[u8]]` carries its elements'. The existing rules then apply unchanged:
- **Bounded by its borrows:** a `fun<heap>` holding a borrow can't be returned past it (E0418) or stored where the caller sees it (E0420).
- **Threads:** it can't reach another thread while it holds a borrow (E0421).
- **Moves and drops:** moving it moves the block, and dropping it frees the block. A `&c` of it is a view of its owner, invalidated by moving or dropping `c` (E0419).
- **Containers:** a struct or container that stores one becomes move-only and drops it in its destructor. It can't be stored in an arena (E0436).
- **Unbounded closures:** a `fun<heap>` without borrowed captures can live until the program ends and move between threads.

**Effects travel with the closure.** A closure value carries the effect summary of its body over captured memory: which regions it reads, writes and invalidates, and which of its arguments it stores into captured memory. Without the store effect, `feed` below would let a borrow from its scratch arena escape into `names`:

```tin
n := &!names;
feed() |s| { vec.push(n, s) or { return; }; };   // feed passes s from its own arena
```
- **Calls:** a call through the closure applies that summary, as a call to a named function applies its own.
- **Holders and copies:** a holder of closures carries the union of their summaries, and copies of a `&fun` carry the same summary. An `any` wrapping a `&fun` is a holder too.
- **Callees:** a function that receives closures records:
  - "calls parameter `p`, while holding these borrows, in the inherited scope, passing it a borrow of these regions";
  - "calls closures reachable from parameter `p`", for holders such as `h.cb()`;
  - "sends `p`'s captures to another thread".

  Each caller checks these facts against the closure it passes. A store of a callee-local borrow into captured memory is E0420, or E0437 for an arena store. Sending a closure that captured a borrow is E0421. Summaries for closures that capture closures are computed to a fixed point.
- **Captures as a source.** A body can also store a borrow it captured: through another capture (`|| { *k = b; }`), in an argument, or through a closure it calls. The first and the last are checked where the literal is, because the body does them whenever it runs. The second is checked at the call that passes the argument. Each capture has its own lifetime, so the summary names the captured field on both sides.
- **Two roots.** A `&fun` depends on its object's frame slot and on its capture set. Re-evaluating the literal invalidates the slot root, and the capture regions follow the captures. `closure.heap(f)` keeps only the capture regions.

For example, with a closure `grow` that captures `&!buf` and pushes to it:
- `s := (&buf)[0..1]; apply(grow); use(s);` is E0419, because `apply` calls `grow`, which invalidates `buf`.
- `col.each(&c.items) |x| { visit(c, x); }` is accepted exactly when the same `for` loop would be.

Closures are re-entrant. Nothing limits how often or how deeply they're called.

**Captured `&!` is the pointer.** For `b := &!buf`, the closure stores `b`'s pointer to `buf`, not a pointer to the local `b`. The outer `b` stays usable. Conflicts between it and the closure surface through the closure's effects, as with any two borrows.

**Results name their storage.** Any closure result that can carry a borrow (a bare borrow, a struct, an optional, `any`, or a closure) borrows only `<out>`, `<static>` or a named tag on one of the closure's own parameters. It never borrows captured memory (E0478). Closures can't return `&!T`.
- **Arena results can't be undone by a later call.** `<out>` results live in the selected arena, which only releases memory when it closes or when a vector outgrows its own chunk. A closure call can't close it, and growth invalidates only views into that vector.
- **Heap destinations.** A bare borrow can't be allocated on the heap. A call that runs a closure with an `<out>` borrow result under the heap scope is E0438. That includes calls inside a callee that inherited the heap, found through the "calls parameter `p` in the inherited scope" summary.

**Scoped threads.** Passing a `&fun` to `thread.spawn_in`, or lending a holder of one, lends the closure's captured regions and its object slot. Re-evaluating the literal while the thread runs is E0422, so a loop that spawns scoped closures passes per-iteration data through `arg`. A region is exclusive when the closure's summary writes or invalidates it, and shared otherwise, whatever reference the closure was reached through (E0422). This amends the rule that a chain of reads from a `&` reaches nothing writable: a closure's write effects count as writes.

**No ownership moves into closures.** This matches loop bodies, which can borrow an outer owner but can't move it (E0412). To use `buf: VecBuffer[u8]` in a closure, capture `b := &buf;`.

**Generic captures.** Region and effect checks run on each generic instance. A `T: Copy` capture instantiated with a borrow carries that borrow's region.

**Arenas inside the body.** A closure body can open `with arena` blocks and select scopes with `f(args)<scope>` under the usual rules. Unsuffixed calls in the body inherit the allocation scope of the call that invoked the closure.

**Capture cost.** Copies happen once, when the closure is created. A non-escaping closure may refer to a captured local in place instead of copying it, when nothing writes the local, through any alias or callee, while the closure is alive. The copies are read-only, so the result can't differ. `closure.heap` costs one allocation per copy, so copy once outside hot loops.

## Storage tags and proofs

Each thread’s arena opens lazily and is reclaimed after pending defers and automatic destructors. Functions with an `<out>` result currently require direct calls. Scope selection also works through ordinary function pointers. An allocation scope name grants allocation authority and has no value representation in source code. [Borrow checking](#borrow-checking)

A string literal such as `"ready"` infers `&<static>str`. Its bytes live for the process in read-only storage, so any arena can keep the borrow without allocating. Use an explicit return tag to promise this storage to callers:

```tin
fun label() -> &<static>str { return "ready"; }
```

A tagged static result can return a literal, a subslice with the same provenance, or a proven static result from another tagged direct call. A copy into any arena has that arena’s provenance and fails the static return check. An explicit static return tag applies to the result. A function pointer uses the ordinary byte-slice signature. A borrow-only function can also return a literal as plain `&Slice[u8]`. Copy a literal into `out` when the signature promises the exact `&<out>Slice[u8]` tag.

A named storage tag ties a borrowed result to an input slice or shared owner reference.

```tin
fun prefix<src>(data: &<src>Slice[u8]) -> &<src>Slice[u8] {
    return data[0..1];
}
```

A named tag accepts any live input origin and gives the function no allocation capability. Each declared name binds one borrowed slice, shared owner reference, or the shared-reference elements of a slice or vector. The compiler checks those bindings when it reads the declaration and resolves generic types at instantiation. A signature can declare separate outer and element names and preserve both in a returned slice. The origin follows the selected argument at each direct call, so the caller can use the result only while that argument’s storage remains live. Fallible signatures apply the tag to successful results. Functions with an `<out>` result or an explicit static-element parameter cannot become function pointer values. (Planned: closures allow `<out>` results through function values, and keep rejecting functions whose bodies use `proven`, whose signatures have `where` clauses, or whose parameters have static-element tags. [Closures](LANGUAGE.md#closures)) The checker uses other callee contracts when it can prove an indirect target. Other indirect calls use the function pointer signature and conservative borrow checks.

An ordinary borrow-only signature such as `prefix(data: &Slice[u8]) -> &Slice[u8]` still infers the result’s origin. Both forms reject returning a borrow into the function’s own scratch arena.

A signature can name independent outer and element scopes, as in `&<list>Slice[&<src>Slice[u8]]`. Element tags can also be `<static>`. A `where` clause can require `src outlives out`, `out outlives src`, or `src == out`. Calls must establish the declared relation. [File-list example](MEMORY.md#worked-example)

A tagged `<out>` function can test compile-time storage relationships with `proven(src == out)` (or `proven(out == src)`) and `proven(src outlives out)`, where `src` is a declared named input tag on the enclosing function.

```tin
import arena "std:arena"
import slice "std:slice"

type Page struct { title: &Slice[u8]; }

fun copy_or_reuse<src>(input: &<src>Slice[u8]) -> &<out>Slice[u8] ! AllocErr {
    if proven(src == out) {
        return input;
    }
    return slice.from(input)<out>;
}

fun make_page<src>(title: &<src>Slice[u8]) -> &<out>Page ! AllocErr {
    if proven(src outlives out) {
        return arena.box(Page { title = title });
    }
    copy := slice.from(title)?;
    return arena.box(Page { title = copy });
}
```

Equality (`src == out`) means the input's exact storage identity is proven at the call site to be the same arena as the call's selected destination (for example, bytes copied into `request` passed to a call targeting `request`, or main-thread arena bytes passed to a call targeting the main-thread arena). Outlives (`src outlives out`) additionally holds for `<static>`, the main thread arena, and any enclosing lexical arena that closes after the destination arena, allowing the borrow to be stored inside an `out`-allocated record without copying (but not returned directly as `&<out>Slice[u8]`). The current `proven` tests exclude heap views and mixed-origin slices. Signature `where` clauses can check an enclosing heap owner for the supported copy paths. `proven` supplies neither a runtime allocator value nor allocation authority (`f()<src>` is rejected). The compiler checks all polarities against the `<out>` return and arena-store contracts and specializes call sites at MIR level with no runtime tag argument.

Use storage tags where a signature promises where data lives. The compiler infers local tags. Plain scalar results need no tag.

## Borrow checking

The Tinfold compiler checks borrow escapes, invalidation, arena stores, and scoped thread loans in MIR. Examples of invalid borrows:

```tin
// Freed while borrowed.
v := &b;
s := v[0..1];
heap_free(b);
io.write_stdout(s) or (e) { return; };

// Moved by heap_grow while borrowed.
s := v[0..1];
heap_grow(&!b, 4096) or (e) { return; };
io.write_stdout(s) or (e) { return; };

// Returned past its owner's free.
fun dangle() -> &Slice[u8] {
    b := heap_reserve[u8](8) or (e) { return b"x"; };
    defer heap_free(b);
    v := &b;
    return v[0..1];
}
```

Per [Decisions](DECISIONS.md) §1, these checks live in the Tinfold compiler only. The seed trusts its input. [Bootstrap PRD](COMPILER.md#c11-seed) §4 already asks for "borrow conflicts, last-use borrow ending"; this is that rule, made precise. It covers all four memory kinds in [Memory kinds](MEMORY.md): local stack, global heap, local arena and thread arena. [Threads](RUNTIME.md#threads-and-synchronization) adds the rules for lending across threads.

### 1. The rule in one sentence

An operation may invalidate storage only after the last possible use of every borrow into it. An arena store must also prove that any borrow it keeps remains valid until that arena closes.

Within one thread, shared and mutable borrows may coexist. An in-place write can leave other views valid. Freeing, moving, or removing referenced storage invalidates views into it.

Arena allocation leaves prior allocations in place. When a vector’s reserved storage ends at the current arena cursor and the chunk has enough room, growth extends the allocation by the capacity difference, even if some slots are unused. Otherwise ordinary vector growth copies the live elements into a new allocation. If the old storage is at least 64 KiB and has a chunk to itself, the runtime releases that chunk, because growth already invalidates every view into it. Smaller or shared chunks stay until the scope exits. Reclaiming a scope invalidates its allocations together, including on an early exit or unwind.

Scoped thread loans use write tracking to enforce shared reads or exclusive writes. [Threads](RUNTIME.md#3-scoped-threads)

### 2. Regions

A **region** names memory a borrow can point into: `(root, depth)`.

**Roots** correspond to the memory kinds:

| Root | Memory kind | Lives until |
| --- | --- | --- |
| A local or a temporary | Local stack and the heap allocations it owns | The end of its scope, or a move |
| `P_p.f`, a parameter and one field path (§5) | The caller's memory, whatever kind | As allowed by the caller’s storage and invalidations |
| A local arena scope | The arena's allocations | The scope's exit |
| Call allocation scope | The selected arena, named `out` by a tagged signature | The selected arena’s exit |
| `thread` | The current thread's arena | The thread's exit |
| `static` | String literals and other rodata | The process's exit |

**Depth** counts owned indirections from the root's frame slot:

| Depth | Memory | Reached by |
| --- | --- | --- |
| 0 | The root's frame slot: a struct's bytes, a buffer's header, an owned field in place | `&!x`, `&x`, `&!x.f`, `&v` of a scalar |
| 1 | The heap block the root's buffer owns, or its owned field's buffer | `&b`, `v[i..j]`, `&!b[i]`, a view of `x.f` |
| 2 | The blocks the elements of that block own: chunk bytes in an arena | `&chunks[k]` then slicing it; `arena.copy` |
| *n* | One more owned buffer inside | and so on |

Depth is bounded by how deeply owned buffers nest in the root's type, so it's small. A global-heap buffer held in a local `b` is `(b, ≥1)`. A lexical arena's bytes have that scope as their root. The byte-copy operation records its result as `(a, 1)`. The thread arena's bytes are `(thread, 2)`.

Every value whose type contains a borrow (`&T`, `&Slice`, `&!Slice`, `&!T`, `&!VecBuffer`, or a struct, optional, enum or result holding one, at any depth) carries a **region set**: every region it may point into.

- **Taking a borrow** gives the region of the place borrowed, from the table above. That includes field-place borrows `&!x.f` and `&x.f` ([Memory kinds](MEMORY.md) §5), which are `(x, 0)`.
- **Copying or slicing** a borrow keeps its regions: `s := v[2..4]` has `v`'s regions.
- **Reading a borrow out of a field** gives the field's regions, not the struct's. `c.source` is a `&Slice` stored in the checker. Reading it through `c: &!Checker` yields a borrow of the source text, whose memory `c` doesn't own and can't free.
- **Shared borrows stay shared:** reading a `&!` field through a `&` gives a `&` with the same regions ([Memory kinds](MEMORY.md) §5).
- **Building a struct, enum, optional or result** unions the regions of everything stored in it.
- **A string literal** has `{static}`, and `@thread_arena()` gives `{(thread, 0)}`. Nothing invalidates `static`, and nothing invalidates `(thread, ≥2)` while the thread runs.

**Variant tests.** When checking whether a return escapes a local borrow,
the checker refines the origins of a copyable enum local on the successful
path of a binding `if v is Integer(n)` or a single-variant `match` arm.
It drops embedded origins if the selected payload is absent or its
concrete type contains no borrows. This applies before a guard runs.
A copy made on that path inherits the smaller set. An earlier copy keeps its own regions. Reassigning
the local supplies the replacement's regions, and joins take the union
across paths, including loop back edges.

This rule concerns the value. Taking `&v` still borrows the local. The
checker stays conservative for aliased slots, fields, patterns through
references, alternatives and nonbinding `is` tests. Arena storage checks
still use the full region set. For example, `arena.box(v)<outer>` can
still fail with E0437 when the input text belongs to an inner arena,
even in the `Integer` arm.
[Examples and scope](analysis/VARIANT-BORROWS.md)

### 3. Invalidations

| Operation | Invalidates |
| --- | --- |
| `heap_grow(&!b, n)` | `(b, 1)` only: the element block moves, the header stays, and so do blocks the elements own |
| `pop(&!b)` | `(b, ≥1)`: the popped element leaves the buffer, along with anything it owns |
| `vec.clear(&!b)` | `(b, 1)` only: the elements leave the buffer and its capacity is retained |
| Replacing an optional | Borrows of its old payload, including through a parameter |
| `heap_free(b)` | `(b, ≥1)` |
| Moving `x` by value (a call, a return, a struct field, a channel send) | `(x, ≥0)`: the new owner may free it |
| The end of `x`'s scope | `(x, ≥0)` |
| A call | whatever the callee's summary says (§5), mapped to the arguments' regions |

Allocating in an arena leaves earlier allocations in place. Scope exit invalidates that arena's allocations together. Moving or growing a container still has the container's ordinary invalidation rules. Unlocking a mutex guard is a move of the guard ([Threads](RUNTIME.md#threads-and-synchronization) §4).

Appending within capacity and an in-place field or element write leave the referenced storage valid. A write that replaces an optional can invalidate a borrow of its previous payload. Replacing an eligible live owner via automatic destruction invalidates its borrows. Overwriting a linear element is rejected (E0417). Replacing a live owner without an applicable destructor is rejected (E0414).

Moving a buffer while a view of it is in use is rejected, even into a struct whose new owner frees nothing. Ownership moved, so the new owner could free it at any point. Take the view from the new owner instead.

**Enums:** replacing an enum invalidates references to the active payload, even when both values have the same tag. Writing a disjoint field in place preserves references to siblings. A projection from an indexed enum also depends on the backing buffer.


### 4. When a borrow is in use

A borrow-carrying value is **live** at a program point if some path from that point reaches a use of it.

- **A use** is any read of the value: passing it to a call, returning it, copying it, slicing it, indexing through it, or reading a field of it. The operand of `heap_free` isn't a use of the borrows stored inside the buffer, because freeing never reads them.
- **Paths are real control flow.** They include loop back edges (a borrow used at the top of a loop body is live at the bottom), every branch, `break`, `continue`, `return`, `?` and `or` exits, defers on every exit, and unwind edges. Disjoint branches don't conflict: freeing `b` in an `if` that returns doesn't conflict with a use of `s` after the `if`.
- **Reassignment** ends the old value's liveness: after `s = other[0..1];` the old `s` is dead.

**The check:** at each invalidation of region `R`, reject it if any value that is live just after the operation has a region overlapping `R`. `(x, d)` overlaps `(x, ≥e)` when `d ≥ e`, and the same root at the same depth always overlaps. `(P_p.f, d)` and `(P_p.g, d)` don't overlap when `f` and `g` are different fields. Arguments to a call are all live during that call, so `f(&!b, v[0..1])` is rejected when `f`'s summary grows its first parameter.

### 5. Function summaries

Each function gets a **summary**, inferred from its body, so callers can check calls without annotations.

**Parameter roots are field-sensitive, one level deep.** Inside a function, parameter `p` has a root `P_p` for its own referent, and a root `P_p.f` for each field `f` of its type that holds a borrow or an owned buffer. Anything deeper merges into that field's root. So for `c: &!Checker`, `c.syms` and `c.struct_defs` are separate roots. A callee that inserts into `c.syms` invalidates only `(P_c.syms, 1)`, not every buffer the checker holds.

A summary records:

- **Invalidates:** for each parameter root, the depths the function may invalidate, including through calls it makes.
- **Writes:** for each parameter root, the depths the function may write through. Only [Threads](RUNTIME.md#threads-and-synchronization) §3 reads this.
- **Returns:** the regions the returned value may carry. The checker maps the hidden allocation scope to the call's selected arena (§6).
- **Stores:** for each pair of parameter roots, whether the function may store borrows from one into memory reachable from the other, for example `map.insert(&!m, key, v)` storing `key` into `m`'s entries.
- **Thread arena:** whether the function reaches `thread`, and at which depths it invalidates it. Only growth, `(thread, 1)`, is possible.

**At a call site,** each parameter root maps to the argument's regions. `(P_p, k)` maps to `(r, d + k)` for each region `(r, d)` of the argument passed for `p`. `(P_p.f, k)` maps through the regions the argument holds in field `f`. An argument of type `&!x` or `&x` carries `(x, 0)`, plus every region `x` holds, field by field. When `x` is a local struct that holds a parameter's borrow, the region also records the word of `x` where it lies, so reading `p.f` through a pointer `p` to `x` gives back the parameter that `f` holds and no other. A place that the checker can't tell counts as every field. A callee that may move a borrow within what an argument holds, or store one there, has the same effect on every local that the argument leads to. Then:

- the summary's invalidations become invalidations at the call (§3);
- the result's regions are the mapped return regions;
- for each stores pair, every root of the destination argument also holds the source argument's regions from then on.

Field roots keep this precise where it matters, as in a context struct holding many buffers. Beyond one field level it's conservative: everything inside a field's buffer counts as one root. That's still safe, because every region a callee really invalidates is still covered.

**Inference:** summaries are computed in call-graph order, callees first. A group of mutually recursive functions repeats until no summary changes. That always ends: summaries only grow, and there are finitely many roots and depths. Generic functions are monomorphized ([Trait dispatch](LANGUAGE.md#trait-dispatch)), so each instantiation gets its own summary. That matters: `Map[Hashed[&Slice[u8]], usize]` stores borrows and `Map[usize, usize]` doesn't.

**Indirect calls** that cannot be resolved to a single function are checked conservatively. Writable arguments may be invalidated at depth ≥1 or receive borrows from other arguments. Writable arguments can also invalidate a borrow of an optional payload. A borrow in the result can depend on any argument or the selected arena.

**Worked examples:**

| Function | Summary | So, at the caller |
| --- | --- | --- |
| `span_text(c: &!Checker, span) -> &Slice[u8]` | Invalidates nothing; returns `(P_c.source, 0)` | The result points into the source text; `find_sym(c, ...)` beside it is fine, even when it inserts into `c.syms` |
| `slice.from(data) -> &<out>Slice[u8]` | Allocates in `out` and returns a borrow into it | Earlier independent allocations in the same arena remain valid |
| `map.insert(m: &!Map[K, V], key: K, value: V)` | Stores `key` into `P_m.entries`; invalidates `(P_m.entries, 1)` and `(P_m.slots, 1)` | The map's buffers hold the key's regions, so freeing the key's text while the map is in use is rejected |

### 6. Escapes

A borrow of something the function owns must not be visible after the function returns.

For caller-selected arena results and holder stores, see [Stores and results](#stores-and-results). A heap holder retains the lifetime dependencies of its contents, even when the holder moves. Growth and removal can invalidate a container view regardless of its backing allocator.

#### Baseline borrow contracts

- **Returning:** every region in a returned value must be a parameter region, `thread` or `static`. A slice of a local buffer, of a local arena, or a struct holding one, is rejected however deeply it's nested. So is a borrow of an owned parameter, which the callee frees or moves. A thread-arena slice may be returned: it lives as long as the thread.
- **Storing through a parameter:** storing a value with a local region into memory reachable from a parameter is rejected, since the caller would see it. That covers `push_within_cap(out, s)`, `out[i] = s` and `p.f = s` when `out` or `p` comes from a parameter. Fresh data backed by the current call scope is also rejected when stored through a caller parameter. Static references can be retained.

Inside one function, storing a borrow into a local container makes the container a holder (§5): it then carries the stored regions for liveness. So this is rejected, because `slices` is used after `tmp` is freed:

```tin
slices := heap_reserve[&Slice[u8]](4)?;
defer heap_free(slices);
if true {
    tmp := heap_reserve[u8](8)?;
    defer heap_free(tmp);
    v := &tmp;
    push_within_cap(&!slices, v[0..0]);
}
use(&slices);
```

The fix is to pick the memory kind that lives long enough: allocate `tmp` before `slices`, copy into a local arena declared before `slices`, or copy into the thread arena.

Function summaries retain all possible origins. At a concrete conflict, control-flow analysis checks which origins can still reach the use. An overwrite kills the old origin on paths that execute it. An aliasing store can add a new origin to a holder and its aliases. A partial overwrite clears an origin when it covers every part of the slot that could carry it.

### Borrow diagnostics

E0418 reports a return escape, E0419 an invalidation while a borrow is in use, and E0420 a store escape. A call invalidation can name the operation reached through the callee's summary. [Diagnostic codes](DIAGNOSTICS.md#84-names-e04xx)

### 8. Implementation

**Borrow facts.** Lowering supplies slot identities, borrow and write-access metadata, and source spans. Analysis-only MIR instructions mark borrowed returns, ownership moves, and local scope exits. Arena cleanup is also visible in MIR.

- `borrow/facts.tin` defines the shared program and region tables.
- `borrow/summary.tin` propagates possible regions and call effects until summaries converge. It includes the operation reached by each recorded call invalidation.
- `borrow/flow.tin` computes backward liveness and forward reaching origins over the MIR control-flow graph, including cleanup edges.
- `borrow/check.tin` checks escapes and invalidations before codegen and reports source locations.

Fact tables grow and analysis restarts if their initial capacity is too small. An allocation failure rejects the compile. Liveness iterates to a fixed point.

### 9. Special cases and limits

- **Panic reports.** `PanicReport.text` and `.frames` point into per-thread runtime buffers that are valid only during the reporter call. A reporter's `PanicReport` parameter is checked as a non-escaping borrow (E0420 if stored anywhere that outlives the call).
- **Index-precise regions.** `&!out[0]` and `&!out[1]` are the same region. Code that needs disjoint element borrows uses separate locals.
