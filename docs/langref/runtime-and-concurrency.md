<a id="runtime-and-concurrency"></a>
# Runtime, Failure, and Concurrency

See [Runtime](../RUNTIME.md) for the complete runtime, unwinding, and instrumentation specification.

<a id="panics-and-recovery"></a>
## Panics, Unwinding, and Recovery Boundaries

A panic traps, reports its diagnostic and stack trace (via an in-process DWARF 4 reader), and unwinds pending `defer` blocks and `Drop` destructors in reverse registration order up to a `worker.run` or thread entry boundary. An unrecovered panic exits the process with status **`3`**; a double panic aborts immediately.

- Expected failures (I/O, out of memory, parse errors) always use `T ! E` error codes, never panics.
- Custom panic reporting hooks live in [`std/panic.tin`](../../std/panic.tin); worker isolation lives in [`std/worker.tin`](../../std/worker.tin).

<a id="threads-and-sync"></a>
## Threads and Synchronization

Cross-thread work uses structured concurrency via `with workers g { ... }`. `thread.spawn_in` (`A: DropSafe`) and `thread.spawn_in_pending` (`&!?A`, retaining the pending owner on spawn failure) return a linear `Worker[R]` that must be consumed with `thread.join_in` (`R ! Panic`), and `with workers` guarantees all workers finish before the block exits. Attempting to send a non-sendable borrow across threads is rejected (`E0421`).

| Module | Synchronization primitive |
| --- | --- |
| [`std/thread.tin`](../../std/thread.tin) | `with workers`, `thread.spawn_in`, `thread.spawn_in_pending`, `thread.join_in`, and parallel slice helpers (`for_each`, `for_each_mut`, `map_into`, `reduce`, `try_for_each`) |
| [`std/chan.tin`](../../std/chan.tin) | Typed channels for moving values between threads |
| [`std/mutex.tin`](../../std/mutex.tin) | Mutual exclusion locks protecting shared state |
| [`std/atomic.tin`](../../std/atomic.tin) | Sequentially consistent atomic integers |

```tin run name=workers_demo
import io "std:io"
import thread "std:thread"

fun main() {
    nums: [
        usize;
        4
    ] = [10, 20, 30, 40];
    sum: &fun(&Slice[usize]) -> usize = |xs| {
        acc: usize = 0;
        for x in xs {
            acc += x;
        }
        return acc;
    };
    with workers g {
        left := thread.spawn_in[&Slice[usize], usize](&!g, nums[..2], sum)!;
        right := thread.spawn_in[&Slice[usize], usize](&!g, nums[2..], sum)!;
        total := thread.join_in(left)! + thread.join_in(right)!;
        io.printlnf("{}", [total])!;
    }
}
```

```output
100
```

<a id="secrets-and-timing"></a>
## Timing and Secrets

- **Monotonic timing:** [`std/time.tin`](../../std/time.tin) provides `Instant`, `Duration`, `time.now()`, `time.elapsed()`, and `time.measure` for benchmarks and timeouts, plus `time.unix_now()` / `time.date_of()` for UTC calendar dates.
- **Cryptographic randomness & wiping:** [`std/random.tin`](../../std/random.tin) provides `random.fill(&!bytes)`; [`std/mem.tin`](../../std/mem.tin) provides `mem.wipe(&!bytes)` (an optimizer-proof zeroing barrier).
