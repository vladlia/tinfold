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

Cross-thread transfer requires either a sendable owner (holding no borrowed references to another thread's frame/arena) or a checked scoped loan (`thread.spawn_in`). Attempting to send a non-sendable borrow across threads is rejected (`E0421`).

| Module | Synchronization primitive |
| --- | --- |
| [`std/thread.tin`](../../std/thread.tin) | `thread.spawn`, `thread.spawn_in` (scoped threads), `thread.join` |
| [`std/chan.tin`](../../std/chan.tin) | Typed channels for moving values between threads |
| [`std/mutex.tin`](../../std/mutex.tin) | Mutual exclusion locks protecting shared state |
| [`std/atomic.tin`](../../std/atomic.tin) | Sequentially consistent atomic integers |

<a id="secrets-and-timing"></a>
## Timing and Secrets

- **Monotonic timing:** [`std/time.tin`](../../std/time.tin) provides `Instant`, `Duration`, `time.now()`, `time.elapsed()`, and `time.measure` for benchmarks and timeouts, plus `time.unix_now()` / `time.date_of()` for UTC calendar dates.
- **Cryptographic randomness & wiping:** [`std/random.tin`](../../std/random.tin) provides `random.fill(&!bytes)`; [`std/mem.tin`](../../std/mem.tin) provides `mem.wipe(&!bytes)` (an optimizer-proof zeroing barrier).
