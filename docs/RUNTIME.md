# Runtime design

The native runtime lives in [`runtime/tinfold-rt.c`](../runtime/tinfold-rt.c) and [`runtime/tinfold-dwarf.c`](../runtime/tinfold-dwarf.c). It uses C11 and only the system C library: `libSystem` on macOS, and glibc with `libm`, `libdl` and `libgcc_s` on Linux. [tinfold-os.h](../runtime/tinfold-os.h) holds the small differences between the hosts. The compiler supplies typed MIR lowering, explicit unwind edges, and DWARF 4 debug metadata. [Compiler design](COMPILER.md)

## Panics and recovery

### 1. Model

- **Panics are bugs; errors are outcomes.** Running out of memory (`AllocErr`) and I/O failures (`IoErr`) are error values (`T ! E`) that the caller handles. A condition the program is expected to recover from is never a panic.
- **Recovery happens only at a boundary.** There's no `recover` within a frame. A panic unwinds every frame up to the innermost **recovery boundary**, the point where a **worker** was started. There it becomes an error value for the code that started the worker. A frame never resumes after a panic, so linear ownership never sees a half-moved state.
- **A worker** is a function run with `std.worker.run`, in the same thread as its caller. Workers can start workers.
- **A thread's entry is a recovery boundary too.** A panic on a spawned thread unwinds that thread only and comes back from `join` as `Panic.<variant>`. Panics never cross threads.
- **Without a boundary**, the panic unwinds to `main` and the process exits with status 3.
- **Implementation scope:** the Tinfold compiler only. The seed keeps exit-on-panic ([Decisions](DECISIONS.md) §1).

#### Panics

| Code | Variant of `Panic` | Message |
| --- | --- | --- |
| E0601 | `IndexBounds` | `index {i} out of bounds for length {n}` |
| E0602 | `SliceBounds` | `slice range {a}..{b} out of bounds for length {n}` |
| E0603 | `PushCapacity` | `push exceeds capacity {cap}` |
| E0604 | `Overflow` | `integer overflow in {op}` |
| E0605 | `DivZero` | `division by zero` |
| E0606 | `CastOverflow` | ``value {v} does not fit in `{type}` `` |
| E0607 | `StackOverflow` | `stack overflow` (native stack red-zone limit exhausted; frame-size dependent) |
| E0608 | `DoubleFree` | `free of a buffer that is not live` |
| E0609 | `Explicit` | `{msg}`, from `@panic(msg: &str)` |
| E0610 | none: never caught | `panic while unwinding` |
| E0613 | `StrBoundary` | `string index {n} is out of range or inside a character` |
| E0614 | `NotAllowed` | ``the sandbox doesn't allow `{intrinsic}`, which needs `{capability}` ``, only in the [sandbox](SANDBOX.md) |

A failed cast of a float shows its whole part, or the nearest `i64` if that is out of range. NaN shows as 0.

A boundary catches ordinary panics. Double panics and panics that escape a hook during explicit process shutdown are terminal.

### 2. The trap sequence

For an ordinary panic, the trap runs these steps in order:

1. **Capture** the stack trace into the trap's own fixed buffer, before anything else runs. The buffer size is a row in the limits table, and capturing never allocates.
2. **Report.** Build a `PanicReport` and pass it to the panic reporter (§4). The default reporter writes the diagnostic and the rendered trace to stderr.
3. **Unwind.** From the panic site out to the boundary, leave every frame, running its pending defers and automatic destructors in reverse registration order. Memory hooks report the frees those cleanups perform.
4. **Land.**
   - **Inside a worker:** restore the worker's recovery boundary (`tf_tls.boundary_fp`), fill the caller's `PanicSite`, and return `Panic.<variant>` from `run`.
   - **Outside any worker:** exit with status 3.

`std.env.exit` starts terminal main arena reclamation. If a panic escapes a cleanup hook, the trap captures and reports it, the runtime reclaims the remaining chunks, and the process exits with status 3. Worker recovery and caller defers do not run during this shutdown.

Unwinding preserves changes to global state. That covers the memory hook slot, the reporter slot, the allocation ID counter and bytes already written to any file. Cleanup may make further changes. Per-thread state (the stack limit, recovery boundary, panic flags and panic text) belongs to the panicking thread only; other threads never see it.

#### Double panic

A panic during step 3, in a defer, destructor, or memory hook triggered by cleanup, is a **double panic**. A panic inside the reporter during step 2 is one as well. On a double panic, the trap:

- **Bypasses the reporter** and writes straight to stderr: first the second panic's diagnostic and trace, then `error[E0610]: panic while unwinding`. The first panic was already reported in step 2, unless the reporter itself panicked. In that case the first panic's default report is written first.
- **Runs no further cleanup and ignores every boundary.**
- **Exits 3.**

A defer that panics while its scope exits *normally* causes an ordinary panic, not a double panic.

### 3. Workers

```
import worker "std:worker"

type PanicSite struct { file: &Slice[u8]; line: usize; column: usize; }

pub fun run[A, R](arg: A, site: &!PanicSite, work: fun(A) -> R) -> R ! Panic
```

- **Ownership:** `arg` moves into the worker. If the worker panics, it returns nothing. The worker runs pending defers and automatic destructors for the values it still owns. Manual owners need a registered cleanup to be consumed during unwind.
- **The caller's frame isn't unwound.** Its later code, including any explicit frees, runs as usual.
- **The returned `Panic` is an ordinary error.** Handling it, or propagating it with `or (err) { return err; }`, is not a panic.
- **`site`** is written only when `run` returns a panic. Line and column are one-based, and the column counts Unicode scalar values, as diagnostics do. `file` points into rodata.
- **Nesting:** the innermost boundary catches.
- **Closures (planned):** `work` becomes `&fun(A) -> R`, so a capturing closure can run as a worker; `@panic_catch` passes its callable object as the hidden environment. [Closures](LANGUAGE.md#closures)
- **The intrinsics under `run`:** `@panic_enter() -> usize` makes the frames below the caller a worker's and returns the previous boundary. `@panic_catch(arg, work)` calls `work(arg)` with no unwind check after it, so the boundary keeps going while the panic is pending. `@panic_leave(prev, site) -> ?Panic` restores the boundary and, after a panic, clears it, fills `site` from the trace's first frame, and returns the variant.

### 4. Panic reporter

```
import panic "std:panic"

type PanicReport struct {
    code: Panic;
    site: PanicSite;
    text: &Slice[u8];      // the default report
    frames: &Slice[Frame]; // the full captured trace
}

pub fun set_reporter(report: fun(PanicReport))   // over @panic_set_reporter
pub fun clear_reporter()                         // over @panic_clear_reporter
```

- **One process-wide slot.** When it's empty, the default reporter writes `text` to stderr. A GUI app can install a reporter that shows a dialog, and a server one that writes a log line.
- **Threads:** the runtime reports one panic at a time, under a lock, so reports never interleave. A reporter used while threads run must be safe to call from any thread. Swapping reporters per worker with `defer` is safe only while one thread runs.
- **Workers swap it with `defer`:** for example, `panic.set_reporter(log_request)` followed by `defer panic.clear_reporter()`. Reporting happens before unwinding, so the worker's own reporter is the one that sees its panic.
- **The reporter runs at the panic site** after the trace is captured. It may call anything: it can allocate, do I/O, and trigger memory hooks. It can't cancel the panic or change its result. A panic inside it is a double panic.
- **Silencing:** a reporter that does nothing is the only way. There's no quiet flag.
- **A reporter stack reserve:** after an `E0607` stack overflow the reporter runs in the opened guard and the 64 KiB below it. Before invoking the reporter, the runtime sets `tf_tls.boundary_fp` to the reporter's frame, then restores it afterward, so a panic inside it is traced from the reporter down.
- **Lifetime:** `text` and `frames` point into the panicking thread's own buffers and are valid only while the reporter runs. A reporter that needs them later copies them ([Borrow checking](MEMORY.md#borrow-checking) §9).
- **By value,** like a memory hook's `MemEvent`. The runtime builds the report itself, so `@panic_set_reporter` checks that `Panic`, `PanicSite` and `PanicReport` match the declarations in `std:panic`, and rejects any other with E0519. The panic table in `compiler/src/tables.tin` maps each panic code to its `Panic` variant.

### 5. Stack traces: `std:stack`

```
import stack "std:stack"

pub fun capture(out: &!VecBuffer[Frame]) -> usize          // over @stack_capture
pub fun render(frames: &Slice[Frame], out: &!VecBuffer[u8])
```

- **Usable anywhere,** not only on a panic: for example, to log where a slow path was entered. The trap uses the same mechanism.
- **Never allocates.** `capture` fills `out` up to its capacity and returns the full depth, so a result larger than `out.len` means the trace was cut short.
- **Frames:**
  - Frame 0 is the function that called `capture`, or the one that panicked, at that exact expression.
  - Each later frame is a caller, at the call expression that led to the frame before it.
  - The trace ends at the innermost worker function, or at `main` when there is no worker.
- **Rendering:** frame 0 is written as `` in `{function}` at {file}:{line}:{column} ``, and every later frame as `` called from `{function}` at {file}:{line}:{column} ``. Each line is indented two spaces.
- **Long traces:** a trace deeper than 20 frames renders the innermost 16, then `  ... {n} more frames`, then the outermost 4. Both counts are rows in the limits table. `frames` itself is never shortened.
- **`@stack_capture(out)`** is the intrinsic under `capture`: it appends the frames of the caller of the function that uses it. It needs `Frame` with exactly the layout above (the runtime writes it), and the checker rejects any other `Frame` with E0518.
- **Implementation:** frame-pointer walk (`x29` or `rbp`) plus an in-process Mach-O and ELF DWARF 4 reader in `runtime/tinfold-dwarf.c` ([LLVM lowering](COMPILER.md#7-stack-traces-native-stack-and-dwarf-4)). On a panic, frame 0 remains exact from the trap's `site_idx`; caller frames `1..N` (and all frames of `@stack_capture`) are walked within the thread's stack bounds up to `tf_tls.boundary_fp`, filtering out C runtime frames, and symbolized from `<bin>.dSYM` (`tinfold build`) or Mach-O `N_OSO` `.o` files (`tinfold run`) on macOS, and from the executable itself on Linux.
- **Release builds and fallback:** DWARF 4 `DW_TAG_inlined_subroutine` metadata recovers `file:line:column` and inlined frames in both debug and `--release` builds. Sibling tail calls or `-O2`-merged sites (line `0`) may omit or collapse a caller frame. If `.dSYM` or `.o` debug info is absent at runtime, the walker falls back to `dladdr` function names (or `<unknown>`) with `0:0` for line and column.

### 6. Report format

In debug builds, the default report is the E06xx diagnostic with its 2-line source snippet and caret, followed by the rendered trace:

```
error[E0605]: division by zero at panic_div.tin:2:14
 2 |     return a / b;
   |              ^
  in `ratio` at panic_div.tin:2:14
  called from `main` at panic_div.tin:6:10
```

In `--release` builds, the 2-line source snippet is omitted so binaries do not embed raw source lines (`@tf_line_text`/`@tf_lines`), while the error code, formatted message, `file:line:col`, and full stack trace stay identical:

```
error[E0605]: division by zero at panic_div.tin:2:14
  in `ratio` at panic_div.tin:2:14
  called from `main` at panic_div.tin:6:10
```

## Threads and synchronization

### 1. API: `std:thread`

```tin
thread <= @import("std:thread");

// Owned threads
pub fun min_stack_size() -> usize
pub fun spawn[A, R](arg: A, work: fun(A) -> R) -> Thread[R] ! ThreadErr
pub fun spawn_with_stack[A: DropSafe, R](arg: A, stack_bytes: usize, work: fun(A) -> R) -> Thread[R] ! ThreadErr
pub fun join[R](t: Thread[R]) -> R ! Panic

// Scoped threads
pub fun scope() -> Scope
pub fun spawn_in[A, R](s: &!Scope, arg: A, work: fun(A) -> R) -> Scoped[R] ! ThreadErr
pub fun spawn_in_with_stack[A: DropSafe, R](s: &!Scope, arg: A, stack_bytes: usize, work: fun(A) -> R) -> Scoped[R] ! ThreadErr
pub fun join_scoped[R](h: Scoped[R]) -> R ! Panic
pub fun join_all(s: Scope)
```

- **Function parameters come last** and are non-capturing today ([Function pointers](LANGUAGE.md#function-values)). Planned with [closures](LANGUAGE.md#closures): `spawn` takes `&fun(A) -> R` and copies it with `closure.heap`, mapping a failed copy to `ThreadErr.SpawnFailed`, and `spawn_in` takes `&fun(A) -> R` and borrows it until the join. Data goes in through `arg`, which moves into the new thread, as with [`worker.run`](#3-workers).
- **`Thread[R]`, `Scope` and `Scoped[R]` are linear.** Each must be consumed by a join. A thread can't be detached.
- **`ThreadErr`** is an error, not a panic: the OS refused a thread, or its stack couldn't be allocated.
- **A thread's entry is a recovery boundary.** A panic in the thread unwinds it to its entry, runs its pending defers and automatic destructors, and reclaims its thread arena. `join` returns `Panic.<variant>`. Panics never cross threads. A double panic on any thread still ends the process (E0610).
- **The process ends when `main` returns**, or when any thread calls `@sys_exit`. Threads still running are stopped. Because thread handles are linear, `main` must join or hand off every thread it starts.

### 2. Owned threads

`spawn[A, R]` requires `A` and `R` to be **sendable**: owned and borrow-free.

- **Sendability includes storage tags and contents.** Scalars, borrow-free aggregates, and designated handles such as `Sender[T]`, `Receiver[T]` and `Thread[R]` can move. A `Vec[u8]<heap>` can move with its owned buffer. A vector backed by an arena, a heap container holding an arena borrow, and a `Scope` cannot move between threads. Planned: a `fun<heap>` closure moves when its captures hold no borrow, and a `&fun` never moves to an owned thread.
- There's no trait system. The compiler checks the actual argument and result storage contracts at `spawn` and checks the message at `send` (E0421). A receiving thread gets only values that satisfy that check.
- An owned thread shares nothing with its parent, except through channel ends it received or atomics behind a sendable handle (§4). So the borrow check needs nothing new.

```tin
fun count(text: VecBuffer[u8]) -> usize {
    defer heap_free(text);
    return words(&text);
}

with workers g {
    t := thread.spawn_in(&!g, text, count)?;   // `text` moves into the worker
    n := thread.join_in(t)?;
}
```

### 3. Structured workers (`with workers`)

Every worker is spawned inside a lexical `with workers g { ... }` block, which automatically joins all workers on every exit path (normal exit, `return`, `?`, or panic unwind). Workers may borrow their parent's data, because the block joins them all before that data can end.

```tin
fun sum(items: &Slice[usize]) -> usize { ... }

with workers g {
    v := &items;
    left := thread.spawn_in(&!g, v[0..mid], sum)?;    // both workers share `items`
    right := thread.spawn_in(&!g, v[mid..n], sum)?;
    total := thread.join_in(left)? + thread.join_in(right)?;
}
```

Results come back through `join_in`. Regions don't track element indices, so lending `&!out[0]` to one worker and `&!out[1]` to another counts as two exclusive borrows of the same region (E0422). Give each worker its own output local, or return the result.

- **`Workers` is lexically scoped and thread-affine.** `Workers` cannot be moved, returned, or stored in a type or buffer (E0423), and neither `Workers` nor `Worker[R]` (nor references to them) may cross a thread boundary (E0421). On the normal path every `Worker[R]` has been joined already, and the block's implicit join returns at once. During unwinding it waits for every worker still running, after any inner `defer`s have run and before any outer frame they borrow from is popped.
- **Handle lifetime:** a `Worker[R]` handle borrows its `Workers` group, so returning it or escaping it past the `with workers` block is rejected (`E0418`/`E0419`).
- **Lent memory must outlive the workers group.** Every region in `arg` must have a root declared before the `with workers` block, a parameter's root, `thread` or `static` (E0423). Defers run innermost first, so each owner's cleanup then runs after the block joins.
- **The handle holds what it was lent.** `Worker[R]` carries `arg`'s region set, each region marked **shared** (it came from a `&`) or **exclusive** (it came from a `&!`). Until the handle is joined:
  - nobody may write or invalidate a shared region;
  - nobody else may read, write or invalidate an exclusive region;
  - two live handles may not hold overlapping regions where either one is exclusive.

  A violation is E0422, naming the handle and the access.
- **Writes count here.** Single-threaded, a write through a `&!` is never a conflict ([Borrow checking](MEMORY.md#borrow-checking) §1). Across threads it's a data race. So this check uses the `Write` facts and the summaries' **writes** entry ([Borrow checking](MEMORY.md#borrow-checking) §5, §8), and compares them against the live handles.
- **`R` must be sendable:** a result can't borrow the child's frame or its thread arena.
- **Linear arguments:** `spawn_in` requires `A: DropSafe`; for linear (non-`DropSafe`) arguments such as `Sender[T]` or `Receiver[T]`, use `spawn_in_pending(&!g, &!pending, work)` which atomically consumes `pending: ?A` on spawn success and leaves it intact for caller cleanup on `ThreadErr`.
- **Each child has its own allocation context.** Its initial result destination is its own thread arena. A child can receive a loan of parent data, but parent allocator capabilities do not cross the thread boundary. Reclamation of a parent arena with lent data must wait for the child to join, including during unwinding.
- **The shared read-only data in the API list is just this:** a `&` lent to several scoped threads, which nobody writes until they're joined.

### 4. Sharing: channels, mutexes, atomics

These are the only types two threads may change at once. Each is a table row in the compiler (Decisions §6), and its operations are intrinsics or library code over them. Writing them through a `&` doesn't count as a `Write` fact.

#### Channels: `std:chan`

```tin
pub fun open[T](capacity: usize) -> Channel[T] ! AllocErr
pub fun sender[T](c: &Channel[T]) -> Sender[T]
pub fun receiver[T](c: &Channel[T]) -> Receiver[T]
pub fun send[T](s: &Sender[T], value: T) -> ?T   // none once sent; the value back if closed
pub fun recv[T](r: &Receiver[T]) -> ?T          // waits; none once closed and empty
pub fun close[T](c: &Channel[T])
pub fun release_sender[T](s: Sender[T])
pub fun release_receiver[T](r: Receiver[T])
pub fun free[T](c: Channel[T])
pub fun free_with[T](c: Channel[T], consume: fun(T))
```

- **A bounded queue** of `T` with many senders and many receivers. `T` must be sendable: sending moves the value to the receiving thread.
- **Storage** is one heap block holding the queue, a `pthread_mutex_t`, two `pthread_cond_t`s and an atomic reference count, so its address never moves. `Channel`, `Sender` and `Receiver` each hold one reference. All three are linear, so each must be released. The block is freed when the last reference goes.
- **Ends are sendable,** so owned threads can be connected. Scoped threads may use the `Channel` directly through a lent `&`.
- **Closed channels:** `send` returns the unsent value to its caller. For a linear element type, `chan.free` is rejected at compile time (E0445). Use `chan.free_with` to close the channel and pass each queued element to a consuming callback.

#### Mutexes: `std:mutex`

```tin
pub fun new[T](value: T) -> Mutex[T]
pub fun lock[T](m: &Mutex[T]) -> Guard[T] ! Poisoned
pub fun value[T](g: &!Guard[T]) -> &!T
pub fun unlock[T](g: Guard[T])
pub fun into_inner[T](m: Mutex[T]) -> T
```

- **The lock word is an `os_unfair_lock`,** stored inline. `Mutex[T]` is **non-copyable** (move-only / linear, consumed by `into_inner` or a dedicated drop) and must not move while locked or waited on; waiting or holding a lock needs a live `&Mutex`, so the borrow check already rejects moving it then.
- **`T` must be sendable** (borrow-free, E0421), matching `Channel[T]`. This prevents smuggling a non-sendable borrow or thread-local reference across threads through a `&Mutex[T]`.
- **`Guard[T]` is linear,** and `value(&!g)` is a borrow rooted at the guard, so it can't outlive `unlock(g)` ([Borrow invalidation](MEMORY.md#3-invalidations)). `defer mutex.unlock(g)` is the usual pattern.
- **Poisoning:** a guard unlocked during unwinding marks the mutex poisoned, and later `lock` calls return `Poisoned`. The panic may have left `T` half-updated.
- **Sharing:** lend `&Mutex[T]` to scoped threads. For owned threads, a mutex goes in a channel or stays with one owner.
- **Deadlocks** aren't prevented. They hang a program but don't break memory safety.

#### Atomics: `std:atomic`

```tin
Atomic[T]                                  // T: u8, u16, usize, bool
pub fun new[T](value: T) -> Atomic[T]
pub fun load[T](a: &Atomic[T]) -> T
pub fun store[T](a: &Atomic[T], value: T)
pub fun swap[T](a: &Atomic[T], value: T) -> T
pub fun compare_swap[T](a: &Atomic[T], expected: T, new: T) -> bool
pub fun add(a: &Atomic[usize], n: usize) -> usize           // checked: E0604 on overflow
pub fun wrapping_add(a: &Atomic[usize], n: usize) -> usize
```

- **Over intrinsics** `@atomic_new`, `@atomic_load`, `@atomic_store`, `@atomic_swap`, `@atomic_cas` and `@atomic_add`, which lower to sequentially consistent LLVM IR atomics (`load atomic`, `store atomic`, `atomicrmw xchg`, `cmpxchg`, `atomicrmw add`) and on Apple arm64 to `ldar`, `stlr`, `swpal`, `casal` and `ldaddal`.
- **Sequentially consistent only.** Weaker orderings can come later as a separate parameter, once something needs them.
- **`add` is checked,** as all Tinfold arithmetic is: a compare-and-swap loop that panics with E0604 instead of wrapping. `wrapping_add` is the single-instruction form.
- **`Atomic[T]` is non-copyable** (move-only, so it can never be bitwise-copied while another thread accesses it through `&Atomic[T]`). Moving it while a `&Atomic[T]` is live is rejected by the borrow checker.
- **Layout** is `T`'s, aligned to its size.

#### Lock-free rings: `std:ring`

`std:ring` provides single-producer, single-consumer byte-record rings backed by the caller's selected arena (`<out>`), using `Atomic` indices and `@shared_bytes_mut` / `@shared_bytes_ref` / `@borrow_end` for zero-copy in-place reads and single-copy writes. `RingSender` and `RingReceiver` are move-only, close in `Drop` (including during panic unwind), and implement the sequentially consistent 3-step wakeup protocol. See [Async networking §6](NET.md#6-channels).

### 5. Runtime

Per-thread state uses C11 `_Thread_local` and LLVM `thread_local`. It includes the default arena, stack traces, panic state and hook reentrancy. The allocation ID counter, heap live bits, hook and reporter configuration use atomics. Panic rendering shares a buffer under the report lock. [LLVM backend](COMPILER.md#llvm-lowering)

- **Thread entry:** `tf_thread_start` is the routine `pthread_create` calls. Each thread gets its own `_Thread_local` state (its stack guard, `tf_tls.boundary_fp = (uintptr_t)__builtin_frame_address(0)`, zeroed `tf_main_arena`), calls the work function's code pointer through a generated LLVM ABI trampoline with a null `%env` (planned with closure parameters for `thread.spawn`: the runtime receives a callable object, the trampoline masks its header's tag bits to get the code pointer and passes the object as `%env`, and the `TfThread` block owns that `fun<heap>` copy, freeing it after the work returns or panics), closes its thread arena (`tf_thread_arena_close`), stores the result or `Panic` variant in the `TfThread` block, and returns.
- **Scoped threads:** `Scope` is an 8-byte `TfThread *` linked-list head initialized to `null` by `@thread_scope()` (no heap allocation). `tf_scope_spawn` prepends each child `TfThread` onto `*head`, `tf_scope_join` joins a child and marks it joined without freeing it, and `tf_scope_join_all` joins any still-running children and frees every `TfThread` in the list (on both normal exit and unwinding).
- <a id="stacks"></a>**Stacks:** 8 MiB by default for every thread, set with `pthread_attr_setstacksize`. `spawn_with_stack` and `spawn_in_with_stack` accept a custom `stack_bytes` (`0` uses the 8 MiB default; values below `min_stack_size()` = 256 KiB or rejected by the OS return `ThreadErr.SpawnFailed`; valid sizes are rounded up to the OS page size). On Linux the main thread uses at most 8 MiB, or less when `RLIMIT_STACK` is lower. [tinfold-stack.h](../runtime/tinfold-stack.h) protects a guard region above the lowest 64 KiB: one page on macOS and 32 KiB on Linux. A fault in the guard is `E0607` (`StackOverflow`). The handler runs on its own stack, opens the guard, and resumes in a trampoline that panics from the faulting function. `std.worker.run` catches it with full defer unwinding, and catching it closes the guard again. A second overflow before that ends the process with `E0610`. The limit is the size of the frames, not a number of calls. Any other `SIGSEGV` or `SIGBUS` stays fatal. On Linux a thread that can't install its guard exits with status 3, because running without it would break the guarantee.
- **Reporting is serialized:** a runtime lock is held while a panic is reported, so two threads' reports never interleave on stderr. The reporter slot stays process-wide; a reporter used while threads run must be safe to call from several threads. Swapping reporters per worker with `defer` is safe only on a single thread.
- **Intrinsics,** each a table row with a native lowering (Decisions §3):
  - `@thread_spawn(arg, work) -> Thread[R] ! ThreadErr`
  - `@thread_spawn_stack(arg, stack_bytes, work) -> Thread[R] ! ThreadErr`
  - `@thread_join(handle) -> R ! Panic`
  - `@thread_scope() -> Scope`
  - `@thread_spawn_in(s, arg, work) -> Scoped[R] ! ThreadErr`
  - `@thread_spawn_in_stack(s, arg, stack_bytes, work) -> Scoped[R] ! ThreadErr`
  - `@thread_join_scoped(handle) -> R ! Panic`
  - `@thread_join_all(s)`
  - `@thread_arena()` supplies the initial result destination internally
  - `@atomic_*`
  - `@chan_open`, `@chan_sender`, `@chan_receiver`, `@chan_send`, `@chan_recv`, `@chan_close`, `@chan_release`
  - `@mutex_new`, `@mutex_lock`, `@mutex_value`, `@mutex_unlock`, `@mutex_into_inner` (over `os_unfair_lock`)

  They link against `libSystem` only.

## Allocation hooks and profiling

`std:mem` exposes one process-wide observational hook. Import `std:mem` and pass a non-capturing `fun(mem.MemEvent)` to `mem.set_hook`. See the [module API](../std/mem.tin) and [memory rules](MEMORY.md).

**Planned: storage lookup for `std:inspect`.** `tf_inspect_storage(ptr)` classifies an address for [`inspect.storage`](LANGUAGE.md#inspecting-values-stdinspect). It checks, in order:
- the calling thread's stack bounds (`pthread_get_stackaddr_np` and `pthread_get_stacksize_np`);
- the image's static segments;
- the chunk lists of the lexical arenas open on this thread, then the thread arena's chunks.

Anything else is heap. The check is read-only and allocates nothing, so memory hooks never see it.

**Forced allocation failure.** With `TINFOLD_FAIL_ALLOC_AFTER=<n>` set, the heap allocation that would receive allocation ID `n` fails with `AllocErr` instead, and fires no hook, so evals can exercise out-of-memory paths. IDs are the ones memory hooks report, so a case reads the failing ID off its own log. The runtime reads the variable once at startup. It applies whenever allocation IDs exist, that is under `--mem-hooks` or `--mem-profile`, in debug and release builds. Its cost there is one predictable branch per heap allocation. [Closure eval plan](analysis/CLOSURE-EVALS.md)

### Hook semantics

- **Installed by the program:** No hook is installed by default. Each eval defines its own hook function and calls `mem.set_hook(...)`.
- **Observational:** The hook returns `void` and has no mechanism to inject an allocation failure. A trap inside a hook ordinarily propagates like any other trap. If a free hook panics during arena cleanup, the runtime reclaims the remaining chunks and skips their callbacks. During `std.env.exit`, a panic that escapes a hook is reported and ends the process with status 3.
- **Complete heap coverage:** The hook fires on every successful heap allocation and free. That includes `heap_reserve`, `heap_alloc`, and the owned buffers that `std.fs.read_file` and `std.env.arg` return implicitly, so allocations and frees balance 1:1. When a buffer grows, the free of its old block is reported after the buffer has its new one, so a hook that panics there leaves a valid buffer to drop.
- **Arena coverage:** an arena's chunks are ordinary heap blocks, so they fire `HeapAlloc` and `HeapFree` like any other. A chunk is freed at arena close, or earlier when a vector [outgrows it](MEMORY.md#1-the-rule-in-one-sentence). The arena events say what the program asked for, on top of that:

| Event | When | `id` | `bytes` |
| --- | --- | --- | --- |
| `ArenaCreate` | Arena scope entry, or a thread's first use of its thread arena | A new ID from the counter | The configured chunk size after applying the minimum |
| `ArenaAlloc` | Each `copy` or `alloc` | The arena's ID | The bytes requested |
| `ArenaReset` | Reserved event code. The lexical arena design has no public reset. | — | — |
| `ArenaDestroy` | Arena scope exit, or the thread's exit | The arena's ID | The chunk capacity reclaimed at close |

  Lexical scope entry takes an arena ID even when it never allocates a chunk. A zero-length copy emits `ArenaAlloc` with zero bytes. The main thread’s arena takes an ID on its first copy request.
- **Threads:** the hook fires on the thread that allocates, and may run on several threads at once, so a hook used while threads run must be safe for that. IDs stay unique across threads, but their order across threads isn't deterministic.
- **Allocation IDs:** Each run of a program has one global counter that starts at 1. Every successful heap allocation and every arena creation takes the next ID, whether or not a hook is installed and even when the hook is suppressed. A failed heap allocation or arena refill takes no ID and fires no `HeapAlloc` event. The main arena’s creation event belongs to opening the arena, even if the first copy later fails. `HeapFree` reports the ID of the buffer being freed.
- **Byte counts:** On `HeapAlloc`, `bytes` is `cap * sizeof(T)` for `heap_reserve[T](cap)` and `heap_alloc[T](cap)`. It is the exact data length for `read_file` and `arg`. On `HeapFree`, `bytes` is the byte size of the freed buffer.
- **Addresses:** `MemEvent.address` is a `usize`. Heap allocation and free report the same payload address for a given allocation ID. Arena chunk events report the chunk's backing address. `ArenaAlloc` reports the start of the allocated range, including the new tail bytes on in-place growth. A zero-length arena allocation reports the address it returns. Arena creation and destruction report zero. Addresses may be reused and are for observation only.
- **Re-entrancy suppression:** While a hook is running on a thread, the allocations and frees it performs on that thread don't call the hook again, but they still take IDs. Other threads' events still fire. Hooks can therefore format output with heap buffers and `std:fmt`.
- **Changing the hook from inside a hook:** A hook may call `set_hook` or `clear_hook`. The change takes effect from the next event.
- **No leak check:** The runtime does not trap or warn about unfreed buffers at exit.

### Instrumentation and runtime representation

- **Zero-cost build specialization:** Memory hooks and `--mem-profile` are controlled at build time via `-DTF_MEM_HOOKS=0|1` and `-DTF_MEM_PROFILE=0|1|2|3|4|5` passed when compiling `runtime/tinfold-rt.c` (cached per flag combination in `/tmp/tinfold-rt-*.o`).
  - When neither `--mem-hooks` nor `--mem-profile` is passed, `hook_active()` folds to `0` at C compile time: `fire_slow`, `profile_*`, `next_id`, and `tf_hook_*` are compiled out, `std.mem.set_hook` / `clear_hook` emit no code (type checking still runs), `ArenaOpen` is omitted, `ArenaClose` guards on `chunk != null`, and hook-only `UnwindCheck`s and explicit `site_idx` arguments on heap/arena ops are elided.
  - With `--mem-hooks`, the runtime publishes the callback index and event field offsets together in the atomic `tf_hook_state`. It uses the thread-local `tf_in_hook` flag and an inline `hook_active()` check before entering the cold `fire_slow()` path.

### Profilers

`--mem-profile=arena-chunks` prints a tab-separated histogram of peak backing chunk counts on stderr. Each row gives a lexical arena's declaration location, an exact peak chunk count, and the number of completed instances that reached that peak. Empty lexical arenas appear in the zero bucket. A separate `<thread arena>` row group includes thread arenas that acquired backing storage. The peak includes chunks taken from the cache. While a large vector moves to a new chunk, its old and new chunks both count. The profiler combines instances from all threads and generic specializations. The normal chunk cache stays enabled when memory hooks are off. If the profiler runs out of space for histogram entries, it reports how many samples were dropped.

`--mem-profile=copies` counts every copy of more than 8 bytes, and at exit prints a tab-separated table on stderr: total bytes, number of copies, function and source location, most bytes first. It counts the copies that the compiler emits for values, parameters and results. It also counts those that the runtime makes to grow a buffer, fill an arena allocation, or pass a value through a channel or thread. A copied parameter counts at the function that receives it. Each specialization of a generic function has its own row. The runtime's own copies for system calls, such as paths, are not counted. LLVM can remove some of the counted copies in an optimized build, so check the machine code before you change a program to avoid one. Counting starts on. `std:profile` `count_copies(false)` pauses it for every thread and `count_copies(true)` resumes it, so a program can measure one part of its work. Other builds contain no counting code and ignore the call.

`--mem-profile=trace` records heap, arena allocation, and arena lifetime events with their integer addresses. Set `TINFOLD_MEM_TRACE` to a new file before running the instrumented executable. The recorder batches writes, and `TINFOLD_MEM_TRACE_LIVE=1` also flushes partial batches every 30 ms while the process runs. A completion record distinguishes a normal exit from an interrupted capture. Trace mode uses the event-instrumented allocator path, which bypasses the small arena chunk cache. [Native memory profiler](../tools/memory-profiler/README.md)

Build flags instrument the generated binary. `--mem-profile=summary` reports counts and cumulative bytes by allocation event. `--mem-profile=verbose` also logs each event. `--cpu-profile=summary` and `--cpu-profile=folded` install `SA_SIGINFO` signal handlers on separate wall-clock (`ITIMER_REAL`) and CPU (`ITIMER_PROF`) timers that read `ucontext_t` (`__pc` and `__fp`) and perform an async-signal-safe `x29` walk to record raw PCs; at exit, the in-process DWARF 4 reader symbolizes recorded PCs into function names and locations (including inlined frames). Because profiling samples the native stack asynchronously rather than instrumenting calls, `cannot_panic` elision stays enabled under `--cpu-profile`. Summary, verbose, and CPU profiling output goes to stderr. CPU samples inside marked runtime calls include an FFI frame. A process has only one `ITIMER_REAL`, so while the profiler samples, its handler also enforces the limit that `process.die_after` set. The kernel gets the remaining time when the profile is finished or the program calls `exec`. CPU instrumentation and timers compile out when CPU profiling is disabled.
