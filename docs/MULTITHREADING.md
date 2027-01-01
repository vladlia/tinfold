# Unified Multi-Threading (`with workers`, Thread Closures, and Parallel Slice Helpers)

**Status:** proposed design (Stage 0 specification).

This specification unifies Tinfold’s CPU multi-threading into **one module (`std:thread`)** and **one single execution primitive (`with workers`)**, **retiring all legacy thread-creation APIs** (`thread.scope()`, `thread.join_all`, `Scope`, `Scoped[R]`, `join_scoped`, and unstructured `thread.spawn` / `thread.join` / `Thread[R]`) during migration and updating all in-repo callers and evals in lockstep.

Why dropping unstructured `thread.spawn` is viable in Tinfold:
- Zero callers in `compiler/`, `std/`, `libs/`, or `tools/` use `thread.spawn`. Every real concurrent subsystem—including long-lived servers (`std/net/loop/server.tin`), parallel compiler passes (`mainline/par.tin`, `prove_par.tin`), and `tools/runner/`—already uses structured scoped threads.
- Making `with workers` the **only** way to spawn threads gives Tinfold 100% structured concurrency (no detached or frame-escaping threads anywhere), eliminates `TypeKind.Thread`, `MirOp.ThreadSpawn`, `MirOp.ThreadJoin`, and the `E0423` immediate-`defer` special case (`check/lower.tin:9435-9438`), and leaves zero competing threading idioms.

Delivered in three independently sound stages:

1. **Stage A — Lexical `with workers g { ... }` + hard cutover:** Replaces `thread.scope()` / `defer thread.join_all` and `thread.spawn` / `thread.join` with `with workers g { ... }` + `spawn_in` (`A: DropSafe`) / `spawn_in_pending` (`&!?A`) / `join_in`; replaces dummy `?Thread[u8]` linearity markers in `std:tls`, `std:net/loop`, and `std:http/client` with `?Sender[u8]`; makes `Group` and `Task[R]` strictly thread-affine; unlinks joined `TfThread` records in O(1) (preserving the 80-byte record size) in `runtime/tinfold-rt.c` and `interp/thread_ops.tin`; migrates all callers, examples, benchmarks, and evals via a generated migration manifest + zero-residual check; deletes legacy APIs and verifies full bootstrap + self-hosting fixed point.
2. **Stage B — Callable-aware `spawn_in` (`&fun(A) -> R`):** Generalizes `spawn_in`, `spawn_in_with_stack`, and `spawn_in_pending` from `fun(A) -> R` to `&fun(A) -> R`, copying the outer callable object inline into `TfThread` while preserving all nested capture dependencies.
3. **Stage C — Standalone synchronous parallel slice helpers (`for_each`, `for_each_mut`, `map_into`, `reduce`, `try_for_each`):** Each helper creates its own private internal `with workers` group, with exact-once sequential fallback, `U: Copy` / `Acc: DropSafe` with preallocated `?Acc` slots, region-level storage/escape checks, pairwise alias rejection across all live groups, and deterministic `ParOutcome[E]` precedence.

**Explicitly deferred to Stage D (separate future specs):** reusable thread pools (`Pool`), public `slice.split_at_mut`, and `Task[R]: Drop`.

All new compiler checks and diagnostics live in `compiler/src/`, with minimal runtime updates in `runtime/tinfold-rt.c` and pure-Tinfold library code in `std:thread`. The C11 seed (`bootstrap/`) is untouched ([Decisions §1](DECISIONS.md#1-seed-expressive-and-trusting-the-tinfold-compiler-complete-and-checking)).

---

## 1. Unified Mental Model

| Concern | Single Tinfold Idiom |
| --- | --- |
| **Memory & lifetime scopes** | `with arena`, `with heap`, `<out>`, `<src>` |
| **All CPU threads (short-lived or long-lived servers)** | `with workers g { ... }` + `thread.spawn_in` / `thread.join_in` |
| **Data-parallel slice work** | `thread.for_each`, `for_each_mut`, `map_into`, `reduce`, `try_for_each` (private internal `with workers`) |
| **I/O concurrency** | `std:net/loop` (one event loop per OS thread inside `with workers`; no fibers or `async`/`await`) |
| **Cross-thread coordination** | `std:chan`, `std:ring`, `std:mutex`, `std:atomic` (kept public; only unsafe `@*` intrinsics stay `@internal`) |

---

## 2. Stage A — Lexical `with workers` & Hard Cutover

### 2.1 Contextual Syntax (Zero New Reserved Keywords)

`compiler/src/syntax/body.tin:1173` already dispatches `with` blocks on contextual words (`arena`, `heap`) via `p.names`. Add one contextual word `workers` (`p.names.workers_word` in `tables/wellknown.tin`):

```tin
with arena request {
    with workers g {
        a := thread.spawn_in(&!g, left_ctx, work) or (_e) {
            return;
        };
        b := thread.spawn_in(&!g, right_ctx, work) or (_e) {
            _a := thread.join_in(a) or (_p) { return; };
            return;
        };
        va := thread.join_in(a) or (_p) {
            _b := thread.join_in(b) or (_p2) { return; };
            return;
        };
        vb := thread.join_in(b) or (_p) {
            return;
        };
        total = va + vb;
    } // automatic @thread_join_all(g) on fallthrough, return, `?`, break, continue, or unwind
}
```

- Preserves surrounding allocation authority (unlike `with arena` at `check/lower.tin:9368-9374`), full enclosing control flow (`return`, `?`, `break`, `continue`), linear moves, and `<out>`/`proven`/`where` contracts.

### 2.2 Semantics, Thread Affinity, and Prompt Record Release

- **Lowering:** Opens `Group` via `@thread_scope` and registers an automatic exit/unwind `@thread_join_all(g)` cleanup—running in reverse registration order alongside defers and destructors, *before* any enclosing `with arena` is reclaimed or any local declared before `with workers` is dropped.
- **Manual joins preserved:** `Task[R]` remains linear without `Drop` (matching `Scoped[R]` today), because `R` being sendable does not imply `R: DropSafe` (e.g., `Task[Sender[u8]]`, `Task[VecBuffer[u8]<heap>]`). Normal control flow requires explicit consumption of every live `Task[R]`; `join_all` guarantees emergency joining on unwind.
- **Strict thread-affinity for *any* `Group` and `Task[R]`:** Both `Group` and `Task[R]` are thread-affine. Only the group-owning thread may submit, join, unlink, or drain its tasks. Transferring a `Group` or `Task[R]` (or any reference to either) across a thread boundary is rejected (`E0422`/`E0423`), including through explicit `arg: A`, closure captures, aggregates, borrowed mutable holders, or forwarding helpers. Same-thread helpers taking `&!Group` remain allowed.
- **Prompt release of joined `TfThread` records (`runtime/tinfold-rt.c` & `interp/thread_ops.tin`):** Replace the obsolete `joined` field in `TfThread` (`tinfold-rt.c:2268-2279`) with an intrusive pointer-to-link backlink (`TfThread **prev_link`) so `tf_scope_join` unlinks and frees each joined record in O(1) immediately while **preserving the existing 80-byte record size** (matching `interp/heap.tin:135-137`, verified by a native layout assertion). Update `compiler/src/interp/thread_ops.tin:183-195` to release charged scoped records on join as well, and update `evals/mainline/stdlib/process_sync_budget.tin` to assert the new prompt-release contract (repeatedly spawning and joining within a 1-record memory budget succeeds in both native and `--interpret`).
- **Shutdown-order rule (preventing migration deadlocks):** Structured concurrency guarantees lifetime containment, not automatic progress. *Any shutdown operation required for worker progress (e.g., `chan.close(&jobs)`, socket/wakeup signaling) must execute before emergency group joining:* register shutdown cleanup via `defer` **inside** `with workers g` (after group creation) while keeping the underlying resources (`jobs`) declared **outside** `with workers g` so they remain alive until `join_all` completes.
- **Lifetime ordering preserved (`E0423`):** Locals declared *inside* `with workers g { ... }` drop before `join_all(g)` runs, so lending them into `g` remains rejected by `borrow/scoped.tin:87-97` (`E0423`).

### 2.3 Hard Cutover & Full Migration Plan (Stage A)

No legacy compatibility surface ships after Stage A (temporary coexistence inside the implementation branch may be used to verify steps in order before deleting legacy paths):

- **Stage A public `std:thread` API (non-closure `fun(A) -> R`; generalized to `&fun(A) -> R` in Stage B):**
  ```tin
  pub fun spawn_in[A: DropSafe, R](g: &!Group, arg: A, work: fun(A) -> R) -> Task[R] ! ThreadErr
  pub fun spawn_in_with_stack[A: DropSafe, R](g: &!Group, arg: A, stack_bytes: usize, work: fun(A) -> R) -> Task[R] ! ThreadErr
  pub fun spawn_in_pending[A, R](g: &!Group, pending: &!?A, work: fun(A) -> R) -> Task[R] ! ThreadErr
  pub fun join_in[R](t: Task[R]) -> R ! Panic
  pub fun min_stack_size() -> usize
  ```
  - Moving `spawn_in_pending` (`&!?A`, following `std/vec.tin:146`: failure leaves `*pending` intact, success consumes it) and `A: DropSafe` into Stage A cleanly handles manual-drop callers (`chan_mutex.tin`, `work_queue.tin`, and `std/net/loop/server.tin`’s `Seat` after audit) without waiting for Stage B.
- **Replace hidden `?Thread[u8]` dummy linearity markers:**
  - `std/net/loop.tin:85-90` (`Loop`), `std/http/client/state.tin:184` (HTTP client), and `std/tls.tin:19-28` (`Session`), plus `join_dummy_thread` in `std/net/loop/alloc.tin:395-399`, currently use `priv must_close: ?Thread[u8]` (always `none`) solely to enforce manual-close linearity (`E0415`).
  - Replace these with `priv must_close: ?Sender[u8]` (always `none`, consumed on close) — **never `?Task[u8]`**, which would wrongly inject thread-affinity into network/TLS handles. Verify `tls/diag_session_unclosed`, `net/diag_loop_unclosed`, `http/diag_client_unclosed`, and `http/diag_http_thread_unclosed`.
- **Removed public APIs & compiler/runtime code:**
  - `std/thread.tin`: remove `scope`, `join_all`, `join_scoped`, `spawn`, `spawn_with_stack`, `join`.
  - `compiler/src/`: remove `TypeKind.Thread`, `MirOp.ThreadSpawn`, `MirOp.ThreadJoin`, `@thread_spawn`, `@thread_spawn_stack`, `@thread_join`, and the `E0423` immediate-`defer` check (`check/lower.tin:9435-9438`). Keep `@thread_scope` and `@thread_join_all` strictly `@internal` as the MIR lowering target of `with workers`.
  - `runtime/tinfold-rt.c`: remove `tf_thread_join` (only `tf_scope_spawn`, `tf_scope_join`, `tf_scope_join_all` remain, with `tf_thread_spawn` becoming an internal helper).
- **Complete migration inventory (manifest + zero-residual check):**
  - Generate an exact repository-wide migration manifest and verify **zero residual legacy references** at Stage A completion. Known targets include:
    - Core & tools: `compiler/src/mainline/{par,prove_par}.tin`, `std/net/loop*.tin`, `std/http/client/state.tin`, `std/tls.tin`, `tools/runner/{reuse,runner}.tin`, `examples/concurrency/{work_queue,parallel_sum}.tin`, `benchmarks/plb/httpbench.tin`.
    - Evals (~120 overlapping `.tin` files + `.expect`s): `concurrency`, `http`, `net`, `tls`, `closures`, `interpreter`, `stdlib`, `proofs`, `strings`, `runtime`, `storage`, `collections/queue_push_back_pending.tin`, `ownership/manual_pending_insertion.tin`, `niche/optional_handles.tin`, and `evals/ml/tensor/product_precision.tin`.
    - Docs & syntax highlighters: `docs/{RUNTIME,LANGUAGE,MEMORY,COMPILER,NET,DIAGNOSTICS}.md`, `docs/langref/runtime-and-concurrency.md`, `tools/tree-sitter-tinfold/queries/highlights.scm`, `tools/zed/languages/tinfold/highlights.scm`.
  - **Diagnostic impact (`scripts/diagnostics-coverage.sh`):**
    - Retire `E0423` immediate-`defer` diagnostic (`"scoped threads need defer thread.join_all(s)..."`); keep `E0423` lifetime-order and non-movable `Group` diagnostics active.
    - `E0421` (`NotSendable`) remains active and covered for `Task[R]` return values, `Channel[T]`, `Mutex[T]`, and Stage C `T`/`U`/`Acc`.
    - Update `diag_names_thread_unjoined.tin` to test unjoined `Task[R]` inside `with workers`.
  - **Tradeoff explicitly accepted:** A function cannot return a running thread handle out of a constructor; long-lived workers live inside a `with workers` block in the owning function (or take `&!Group` via `start_in(&!g)`), matching Tinfold’s `<out>` arena ownership model.

---

## 3. Stage B — Callable-Aware `spawn_in` (`&fun(A) -> R`)

### 3.1 Generalizing `spawn_in` Signatures to `&fun(A) -> R`

Stage B generalizes the Stage A `spawn_in` family from `fun(A) -> R` to `&fun(A) -> R` (keeping `A: DropSafe` on `spawn_in` / `spawn_in_with_stack` and `&!?A` on `spawn_in_pending`):

```tin
pub fun spawn_in[A: DropSafe, R](g: &!Group, arg: A, work: &fun(A) -> R) -> Task[R] ! ThreadErr
pub fun spawn_in_with_stack[A: DropSafe, R](g: &!Group, arg: A, stack_bytes: usize, work: &fun(A) -> R) -> Task[R] ! ThreadErr
pub fun spawn_in_pending[A, R](g: &!Group, pending: &!?A, work: &fun(A) -> R) -> Task[R] ! ThreadErr
pub fun join_in[R](t: Task[R]) -> R ! Panic
```

### 3.2 Shallow Task-Owned Callable Copy

A `&fun(A) -> R` literal lives in a hidden frame slot (`check/closure.tin:335-354`). `spawn_in` copies the **outer callable object bytes** (header + size word + captured copies, per [DECISIONS.md §10](DECISIONS.md#10-closures)) inline into `TfThread`’s payload alongside `arg`:
- Plain `fun` values (header bit 0 = 0): store only the 8-byte tagged code pointer.
- Closure objects (header bit 0 = 1): copy the outer callable bytes inline into `TfThread` (single allocation per task, freed with `TfThread`).
- **Shallow-copy borrow rule (critical):** Remove **only** the copied *outer* callable object’s own frame-slot dependency. **Preserve every dependency reachable through its captured values**, including any nested `&fun` callable-object slots or borrowed `fun<heap>` owners captured inside `work`.

### 3.3 Exact Ownership & Failure Cleanup Matrix

| Transition | Callable Copy | Moved `arg: A` | Result `R` |
| --- | --- | --- | --- |
| Stack-size validation fails | Not copied | Dropped via `A: DropSafe` | — |
| `TfThread` alloc / `pthread_attr` / `pthread_create` fails | Freed with `TfThread` | Dropped via `A: DropSafe` (or retained in `*pending` for `spawn_in_pending`) | — |
| Child returns normally | Freed with `TfThread` (on `join_in` / `join_all`) | Consumed by child | Copied to joiner’s slot on `join_in` |
| Child panics | Freed with `TfThread` | Unwound inside child | `Panic` variant returned to joiner |

### 3.4 Borrow Checking & ABI Normalization

- **Borrow checker (`borrow/summary/send.tin`, `borrow/scoped.tin`, `borrow/escapes.tin`):**
  - Inspect **both** `arg` (`lhs_off`) and `work` (`rhs_off`)’s captured regions (excluding only the copied outer callable slot).
  - Every captured region of `work` (including nested callable slots/owners) must outlive `g` (`E0423`); read captures become shared loans, write/invalidation captures become exclusive loans (`E0422`); transferring any `Group` or `Task[R]` is rejected; `R` must be sendable (`E0421`, checked at the region/storage level per `borrow/escapes.tin:109-144`, never borrowing the worker’s thread arena).
  - Unrepresentable or unknown closure effects (e.g., param index > 63 in `summary/send.tin:8-10` or bit 63 in `summary/spawns.tin:12-20`) fail conservatively.
- **Trampoline & interpreter ABI (`llvm/threads.tin`, `interp/thread_ops.tin`, `check/lower.tin`):**
  - Add a distinct `callable` flag bit to `TrampKey` (`llvm/threads.tin:15-33`) or normalize all thread spawns to pass a callable-object pointer so plain code pointers and callable objects never share incompatible trampolines.
  - Decode `code_ptr = header & -4` and invoke `code_ptr(ptr %tls, ptr %callable_obj, ...)`, preserving scalar, pointer, aggregate, and unwind ABIs.
  - Update `interp/thread_ops.tin:114-134` to resolve callable objects and install `%env`, and update `std:worker.run` (`check/lower.tin:5133-5144`) to accept `&fun(A) -> R`.

---

## 4. Stage C — Standalone Synchronous Parallel Slice Helpers

Synchronous parallel helpers create their **own private internal `with workers` group** *after* constructing all helper-local state (cancel token, chunk descriptors, result slots). They do **not** take a caller’s `&!Group`:

```tin
pub type CancelToken struct { ... }  // thin wrapper over Atomic[bool]
pub fun cancel(tok: &CancelToken)
pub fun is_cancelled(tok: &CancelToken) -> bool

pub type ParOutcome[E] enum {
    Ok;
    Err: E;
    Panicked: Panic;
}

pub fun for_each[T](items: &Slice[T], work: &fun(&Slice[T])) -> void ! Panic
pub fun for_each_mut[T](items: &!Slice[T], work: &fun(&!Slice[T])) -> void ! Panic
pub fun map_into[T, U: Copy](src: &Slice[T], dst: &!Slice[U], work: &fun(&T) -> U) -> void ! Panic
pub fun reduce[T, Acc: DropSafe](
    items: &Slice[T],
    init: &fun() -> Acc,
    fold: &fun(&!Acc, &Slice[T]),
    combine: &fun(&!Acc, Acc)
) -> Acc ! Panic
pub fun try_for_each[T, E](
    items: &Slice[T],
    work: &fun(&Slice[T], &CancelToken) -> void ! E
) -> ParOutcome[E]
```

*(Optional `*_with_workers(workers: usize, ...)` overloads allow callers to pass an explicit worker cap; default caps at `min(host_cpus, MAX_WORKERS)` with `MAX_WORKERS = 64`.)*

### 4.1 Exact Execution, Cleanup, and Precedence Contracts

- **Exact-once sequential fallback:** Compute fixed chunk boundaries `[start_k..end_k]` up front. If spawning worker `k` fails with `ThreadErr` after workers `0..k-1` started, execute chunks `k..m-1` sequentially on the caller thread inside a `std:worker.run` recovery boundary—never repeating submitted chunks and never changing chunk boundaries.
- **`reduce` semantics:**
  - Empty input (`items.len == 0`): calls `init()` once on the caller thread under a recovery boundary and returns it.
  - Non-empty input: workers publish completed accumulators into preallocated, individually owned `?Acc` result slots declared **before** the helper’s private `with workers` group, and return `void` (cleanup-free). On normal exit or emergency unwind (`join_all`), all workers join *before* the `?Acc` slots’ typed `DropSafe` destructors run—guaranteeing zero leaks even if the helper panics before explicit joins, without requiring `Task[R]: Drop`. Join every worker before starting sequential left-to-right `combine` on the caller thread.
- **`map_into` semantics:**
  - `U: Copy` (initial implementation; avoids manual-owner overwrite and panicking-destructor traps).
  - Requires `src.len == dst.len` (panics if mismatched). If any worker panics, all siblings are joined before returning `Panic`; `dst` remains fully initialized (containing a mix of original values and completed chunk writes).
- **`try_for_each` (`ParOutcome[E]`) precedence:**
  1. Join all started workers.
  2. A `Panic` takes precedence over any domain error `E`.
  3. Among multiple observed panics, return the lowest chunk index’s `Panic`.
  4. Otherwise return the lowest chunk index’s observed `Err(e)`.
  5. Cancellation stops unstarted/cooperating chunks without suppressing already-observed failures (and does not promise deterministic selection among errors prevented by cancellation).

### 4.2 Complete Soundness Rules for Concurrent Fan-Out

1. **Structural AND storage-level sendability (`borrow/escapes.tin:126-144`):** `T`, `U`, and `Acc` must be sendable both structurally and by actual storage region (rejecting `&!Slice[&!u8]`, parent-arena-backed `VecBuffer` elements grown concurrently, worker-arena-backed values written into `dst` or `Acc`, and heap closures holding borrowed captures).
2. **No capture writes in ANY concurrent callback:** `work`, `init`, and `fold` must have **zero writes or invalidations** to captured outer regions (`E0422`). Only interior-synchronized types (`Atomic`, `Mutex`, `Channel`) and writes to the callback’s own `&!Slice[T]` / `&!Acc` parameter are allowed.
3. **Pairwise disjointness between mutable slice parameters and ALL captures (reads AND writes):**
   - `for_each_mut(&!items, work)`: `items`’s region set must be disjoint from every region read OR written by `work`’s captures.
   - `map_into(&src, &!dst, work)`: `dst`’s region set must be disjoint from `src`’s region set AND from every region read OR written by `work`’s captures.
4. **Compatibility across ALL live groups (including nested groups):** Enforce the full [RUNTIME.md:211-217](RUNTIME.md#3-scoped-threads) loan matrix (an active shared loan on any live group rejects helper writes; an active exclusive loan rejects both helper reads and writes).
5. **No storing borrowed chunks into captures & no capturing any `Group` or `Task[R]`.**
6. **Narrow trusted partitioning boundary:** Inside `@internal` `std:thread`, one small primitive partitions `&!Slice[T]` into non-overlapping bounds-checked sub-slices inside the helper’s private `with workers` block; callers see one exclusive whole-slice loan.

---

## 5. Stage D — Deferred Extensions (Separate Future Specs)

1. **Reusable `Pool`:** Dedicated runtime specification covering trusted heterogeneous task records, queue ownership, non-unwinding group draining (avoiding `tf_in_unwind` double-panic aborts at `tinfold-rt.c:2906, 3028`), retained `&Pool` borrows, and stack-size rules.
2. **Public `slice.split_at_mut`:** Separate projection-ancestry representation (not packed into `borrow/facts.tin`’s occupied 64-bit word) proving disjointness only for opposite descendants of the same partition.
3. **`Task[R]: Drop`:** Typed abandoned-result cleanup restricted to `R: DropSafe`.

---

## 6. Required Adversarial Eval Matrix (`evals/mainline/concurrency/` & `closures/`)

Every stage adds positive, negative, and exact `diag_*` evals with `scripts/diagnostics-coverage.sh` passing:

| Stage | Adversarial Eval | Required Outcome |
| --- | --- | --- |
| **A** | `with workers g` exiting via fallthrough, `return`, `?`, `break`, `continue`, unwind | All tasks joined before enclosing `with arena` closes |
| **A** | Second `spawn_in` fails via `?` while first `Task` is live | Compile-time rejection (unconsumed linear `Task`) |
| **A** | First `join_in` propagates `Panic` via `?` while second `Task` is live | Compile-time rejection (unconsumed linear `Task`) |
| **A** | Local declared inside `with workers g` lent to a task | Rejected (`E0423`) |
| **A** | Task in nested `inner` group receives `&!outer` or an outer `Task[R]` (including via mutable holder) | Rejected (`E0422`/`E0423`: thread-affine `Group` and `Task[R]`) |
| **A** | `Task[R]` escapes its group through a returned aggregate or buffer | Rejected (`E0418`/`E0419`) |
| **A** | Repeated immediately joined and non-LIFO joined tasks in `with workers g` under a 1-record memory budget (native & `--interpret`) | 80-byte intrusive unlinking (`prev_link`); every subsequent spawn succeeds |
| **A** | Parent panics with a blocked channel consumer (`work_queue.tin` / `chan_mutex.tin` pattern) + partial startup failure | Timeout-guarded clean shutdown via inner `defer chan.close(&jobs)` before `join_all` |
| **A** | `tls/diag_session_unclosed`, `net/diag_loop_unclosed`, `http/diag_client_unclosed`, `http/diag_http_thread_unclosed` | `E0415` preserved via `?Sender[u8]` linearity marker |
| **A** | Full generated migration manifest + zero residual legacy references | All affected suites pass on native & `--interpret`; `scripts/diagnostics-coverage.sh` + clean bootstrap + self-hosting fixed point pass |
| **B** | Helper returns `Task[R]` created from local closure literal; loop spawns multiple closures | Succeeds safely (outer callable copied inline into `TfThread`) |
| **B** | Outer `fun<heap>` owner drops before `join_in` with surviving captures | Succeeds safely (outer callable copied; captures stay live) |
| **B** | Copied closure captures another local `&fun` that expires before `join_in` | Rejected (nested callable-slot dependency preserved) |
| **B** | Copied closure captures a borrowed `fun<heap>` whose owner drops before `join_in` | Rejected (nested owner dependency preserved) |
| **B** | Worker returns thread-arena-backed storage | Rejected (`E0421`/`E0418`) |
| **B** | `TfThread` record allocation fails (via controlled memory limit / test failure point) after `arg` transfer | Zero leaked record or `arg` (verified via record accounting + `Drop`); `spawn_in_pending` preserves `*pending` |
| **B** | `pthread_create` fails (via test failure point) after callable + `arg` copies | Exactly-once cleanup of callable copy, record, and `arg`; `spawn_in_pending` preserves `*pending` |
| **B** | Same closure-enabled tests under `--interpret` | Identical results to native |
| **C** | Helper operates on slice created inside a caller’s `with workers` block | Succeeds safely (helper uses private group) |
| **C** | Helper panics internally after submitting workers; panic during thread-arena reclamation (`tinfold-rt.c:2298-2303`) | Private `with workers` joins all workers before `?Acc` destructors run; zero leaked accumulators |
| **C** | Live shared task loan overlaps `for_each_mut` / `map_into` destination; live exclusive task loan overlaps helper read | Rejected (`E0422`) |
| **C** | Concurrent `work`, `init`, or `fold` writes captured storage | Rejected (`E0422`) |
| **C** | `original := &items; for_each_mut(&!items) \|c\| { c[0] = original[0]; }` | Rejected (`E0422`: capture aliases mutable slice) |
| **C** | `map_into(&items[..n-1], &!items[1..n], f)` | Rejected (`E0422`: overlapping `src` and `dst`) |
| **C** | `for_each_mut` over `&!Slice[&!u8]` or worker storing worker-arena owner into destination | Rejected (`E0421`/escape error) |
| **C** | `reduce` with 3 successful workers + 1 panicking worker; `combine` panics mid-merge | Every unclaimed `Acc` destroyed exactly once (`Acc: DropSafe`) |
| **C** | `try_for_each` with simultaneous cancellation, `Err(e)`, and `Panic` | Deterministic precedence (`Panic` > `Err`, lowest chunk index) |
| **C** | Worker 3 spawn fails after workers 0–2 started | Every chunk executes exactly once with original boundaries |

---

## 7. Phased Delivery & [DECISIONS.md §13](DECISIONS.md#13-what-every-solution-optimizes-for) Verification

| Stage | Scope | Verification & Required Measurements |
| --- | --- | --- |
| **A** | Contextual `with workers g { ... }` (`syntax/body.tin`, `format/`, `lint/`, `ide/`, `tree-sitter-tinfold`, `zed`); thread-affine `Group` & `Task[R]` checks; 80-byte intrusive O(1) `tf_scope_join` unlinking (`prev_link`) in `runtime/tinfold-rt.c` & `interp/thread_ops.tin`; `spawn_in` (`A: DropSafe`) + `spawn_in_pending` (`&!?A`); replace dummy `?Thread[u8]` markers in `std/tls`, `std/net/loop`, `std/http/client` with `?Sender[u8]`; **hard cutover** removing legacy thread APIs, `TypeKind.Thread`, `MirOp.ThreadSpawn`/`ThreadJoin`, and `E0423` immediate-`defer` check; migrate full manifest + docs. | Clean bootstrap + full self-hosting fixed-point verification (not `--fast` alone), all affected suites (`concurrency`, `borrows`, `closures`, `http`, `net`, `tls`, `interpreter`, `stdlib`, `proofs`, `strings`, `runtime`, `storage`, `collections`, `ownership`, `niche`, `evals/ml`), `scripts/diagnostics-coverage.sh`, zero residual legacy references; compare retained records, compiler binary size (expect net reduction), and lines added/removed. |
| **B** | Generalize `spawn_in`, `spawn_in_with_stack`, and `spawn_in_pending` to `&fun(A) -> R` with inline shallow callable copy in `TfThread` (updating `interp/heap.tin` accounting), `TrampKey` ABI normalization, `borrow/` capture-effect propagation, `worker.run` & `interp/thread_ops.tin` parity. | Stage B evals + `--interpret`; measure plain `fun` vs. small/large closures (spawn/join latency, `--mem-profile=copies` copied bytes, peak RSS, binary size). |
| **C** | `CancelToken`, `ParOutcome[E]`, standalone `for_each`, `for_each_mut`, `map_into`, `reduce`, `try_for_each` in `std:thread` with private `with workers`, exact-once sequential fallback, `U: Copy` / `Acc: DropSafe` with preallocated `?Acc` slots, storage/escape & pairwise alias checks. | Stage C adversarial evals; benchmark sequential baseline vs. Tinfold parallel vs. Rust Rayon (`--release` time, scaling, chunk thresholds, peak RSS, `--cpu-profile` / `--mem-profile`, code size). |
| **D** | Deferred separate specs: runtime `Pool`, projection-ancestry `split_at_mut`, `Task[R]: Drop`. | Independent specs + soundness proofs before implementation. |
