# Async networking

**Status:** `std/ring` and `std/net/loop` (event loop, sockets, timers, process watch, `Stop`, channels, handover, `serve` and `serve_on`) are implemented, and [`std/http`](HTTP.md) runs on them. The echo benchmark isn't implemented yet.

An event loop for `std`: nonblocking sockets, timers, child processes and lock-free channels between threads. [HTTP](HTTP.md) and the [TinStudy server in Tinfold](TINSTUDY-TINFOLD-SERVER.md) build on it.

**Priorities:** speed, a small memory footprint and little code, in that order. API names are *placeholders*. The behavior isn't.

## 1. Rules

1. **The main thread only accepts connections** and hands them to network threads, which do all the communication. Each thread has one loop in its own arena, and loops share nothing.
2. **The program asks for events** and matches on them. There are no callbacks, fibers or `async` functions.
3. **The loop owns the bytes.** It lends received bytes until the next `wait`, and copies what it can't send at once.
4. **A slow client never affects another one.** Each connection has its own buffers with fixed limits. There is no shared pool that one client could use up, and nothing waits for a client.
5. **Memory is reserved once and never grows.** The heap isn't used.

Not included: TLS, DNS, IPv6, UDP and Windows. The blocking functions in `std/net` stay for simple programs.

## 2. What other languages do

| | What we take | What we leave |
| --- | --- | --- |
| **Rust** (Mio, Tokio) | A thin layer over epoll and kqueue. Each socket is registered once, edge-triggered | Futures, which need a compiler transformation, and a scheduler that moves tasks between threads |
| **Go** (netpoller) | Try the system call first. Reject events for a reused descriptor. Combine wakeups with an atomic flag | Goroutines, which need growable stacks and a scheduler in the runtime |
| **Zig** 0.16 (`std.Io`) | Passing the loop explicitly | Fibers. `Io.Evented` is experimental and [has no networking yet](https://ziglang.org/download/0.16.0/release-notes.html) |
| **Odin** ([`core:nbio`](https://pkg.odin-lang.org/core/nbio/)) | One loop per thread with everything allocated up front | Callbacks, and buffers that the caller must keep alive |

## 3. API

This echo server uses a single thread. [Network threads](#8-network-threads) shows the usual setup.

```tin
import net "std/net/loop"

l := net.open(net.Config { connections = 1024, receive = 65536, send = 65536 })?;
defer net.close(l);
net.listen(&!l, b"127.0.0.1", 8787)?;
for true {
    net.wait(&!l)?;
    for true {
        event := net.next(&!l) or { break; };
        match event {
            Event.Received(r) -> { net.send(&!l, r.conn, net.received(&l, r)) or { net.abort(&!l, r.conn); }; }
            Event.Ended(c) -> { net.finish(&!l, c); }
            Event.Stop -> { return; }
            _ -> {}
        }
    }
}
```

No arena is needed here, because the loop's memory lives as long as the thread. A handler that makes temporary data wraps its own work in `with arena request { ... }`, so nothing builds up from one event to the next.

| Function | Meaning |
| --- | --- |
| `listen`, `connect`, `connect_unix` | Add a listener or connection |
| `adopt` | Take over a stream that the program owns, such as a pipe or one end of a socket pair, for reading, writing or both |
| `accept_for` | Listen, but report each new connection as `Accepted` instead of serving it |
| `hand_over` | Send an accepted connection to another thread's loop |
| `wait`, `next`, `received` | Collect events, take the next one, and view its bytes |
| `wipe_received` | Overwrite a `Received` event's bytes, such as a password, once they're taken. The HTTP server does this for every piece it reads |
| `poll` | Like `wait`, but never blocks. For a program that still has work of its own |
| `send` | Send now, and queue a copy of what the kernel doesn't take. `Full` means to try again after `Room`, and `TooLarge` that they don't fit into the send buffer at all. Both send nothing, not even a part |
| `send_some` | Send what the kernel takes now, without a copy, and return how much that was. `Room` follows if something is left. For data that stays in place, such as a long reply |
| `id` | A number that no other open loop has |
| `is_client` | Whether a connection came from `serve`, and not from the program |
| `unsent` | How many bytes of a connection the kernel hasn't taken yet |
| `pause`, `resume` | Stop and start reading from one connection |
| `finish`, `abort` | Close after sending what is queued, or at once |
| `set_deadline` | One deadline per connection. Setting it again replaces it |
| `start_timer`, `stop_timer` | Timers that don't belong to a connection |
| `watch` | Report when a [child process](TINSTUDY-TINFOLD-SERVER.md#processes) ends |

| Event | Meaning |
| --- | --- |
| `Opened`, `Closed` | The first and last event of a connection. `Closed` has the reason |
| `Received` | Bytes arrived |
| `Room` | The send buffer had bytes in it and is empty now, or `send_some` can go on |
| `Crowded` | A client waits for a slot. Closing a connection lets it in |
| `Ended` | The other side finished sending. Replies can still be sent |
| `Expired` | A deadline or timer passed |
| `Message` | A [channel](#6-channels) has news |
| `Exited` | A child process ended. `start` starts one and watches it, `watch` takes one that runs already |
| `Stop` | `SIGINT` or `SIGTERM` arrived, or `serve` is ending |

**Handles** are a slot number and a generation. Closing a connection raises the generation, so an old handle returns `Closed` and never reaches the next connection in that slot. The kernel carries the same number, which rejects late events.

**`wait` starts a new turn only after `next` has returned `none`.** Called earlier, it returns at once and changes nothing, so an event never points at overwritten bytes. `received` rejects an event from an older turn.

**The borrow checker accepts this shape today.** A prototype with one loop in the thread arena compiles, because none of its tables can grow: `send` only writes in place. `wait` clears the received bytes with the builtin that ends borrows, so using old bytes after it is an error (`E0419`). An in-place overwrite alone would not be caught.

## 4. A turn

`wait` does this in order:

1. Send queued bytes of connections that are writable again, with one system call each.
2. Ask the kernel for events. It blocks only if there is no event to deliver, including those from step 1, no connection can make progress, no timer has expired and no channel has news.
3. Read from ready connections, then add timers, channel news and exits.

**Readiness.** The kernel reports a change once, so the loop marks the connection as readable or writable until a system call returns `WouldBlock`. After that, it doesn't try again before the kernel's next event. A connection that stopped early keeps its mark and gets another turn.

A mark alone doesn't keep the loop awake. It counts only if there is something to do: to read, if reading isn't paused, or to send queued bytes. `pause` never stops sending. A listener that ran out of descriptors rests until a connection closes, or for one second. The end of a stream clears the read mark for good and gives exactly one `Ended`, and sending goes on.

**Reading.** All connections share one receive buffer of `receive` bytes, and each may read at most 16 KiB per turn. A busy client can't hold up the others, and an idle one has no read buffer. If the buffer fills up, the next turn starts with the connections that had to wait.

**Sending.** `send` first checks that all the bytes would fit into the connection's buffer. If nothing is queued, it then writes to the socket at once. Most replies are therefore never copied and never touch the send buffer. Only the rest goes into the connection's own buffer of `send` bytes. If that is full, only that connection gets `Full`, and the program decides whether to wait for `Room` or to close it. A program with several small pieces joins them first, to save system calls.

**Deadlines** change far more often than they expire, so extending one only writes a field. A 4-ary heap in a fixed array holds the wakeup times. When one comes up, the loop checks the field and puts it back if the deadline moved. A timer never fires early.

## 5. Memory

| Memory | Size |
| --- | --- |
| Slots, timers and events | At most 256 bytes per connection |
| Receive buffer | `receive`, once per loop |
| Send buffers | `send` per connection |

**Reserved memory isn't used memory.** The system provides a page when it is first written. In a test on macOS, reserving 64 MiB added 32 KiB. Three rules keep the used part small:

- A new connection gets the lowest free slot, so high slots are never touched.
- A send buffer is touched only by a connection whose client is slower than its replies.
- When a buffer that used 64 KiB or more is empty, or its connection closes, its pages go back to the system.

Buffers must therefore be reserved without being filled with zeros, which needs a `std/vec` function for raw bytes.

## 6. Channels

`std/ring` is a lock-free queue of byte records in shared arena memory, with one sender and one receiver. Because `Sender` and `Receiver` are reserved built-in type names for `std/chan`, `std/ring` names its ends `RingSender` and `RingReceiver`.

```tin
pub type RingErr error { TooLarge; Closed; }
pub type Wakeup struct { sleeping: &Atomic[bool]; wakes: ?&Atomic[usize]; wake: ?fun(usize); token: usize; }
pub type Ends struct { sender: ?RingSender; receiver: ?RingReceiver; }

pub fun open(capacity: usize) -> Ends ! AllocErr
pub fun take_sender(ends: &!Ends) -> ?RingSender
pub fun take_receiver(ends: &!Ends) -> ?RingReceiver
pub fun reserve(to: &!RingSender, len: usize) -> ?&!Slice[u8] ! RingErr  // none if it doesn't fit now
pub fun commit(to: &!RingSender)
pub fun receive(from: &!RingReceiver) -> ?&Slice[u8]                      // valid until release
pub fun release(from: &!RingReceiver)
pub fun close_sender(to: &!RingSender)
pub fun close_receiver(from: &!RingReceiver)
pub fun set_sender_wakeup(to: &!RingSender, w: Wakeup)
pub fun set_receiver_wakeup(from: &!RingReceiver, w: Wakeup)
pub fun can_reserve(to: &RingSender, len: usize) -> bool
pub fun has_message(from: &RingReceiver) -> bool
pub fun is_sender_closed(from: &RingReceiver) -> bool
pub fun is_receiver_closed(to: &RingSender) -> bool
pub fun max_record_len(to: &RingSender) -> usize
pub fun capacity(to: &RingSender) -> usize
```

- **`open` is the only way to get the ends,** and they can't be copied (`RingSender` and `RingReceiver` have `priv` fields and implement `Drop`). So there is never a second sender. Each end moves into its thread via `take_sender` / `take_receiver`. The memory stays in the arena of the thread that starts the others and outlives them; calling `ring.open(cap)<heap>` is rejected (`E0438`).
- **Data is copied once,** from the sender into the ring. The receiver reads it in place. `commit` and `release` end all borrows of the record (`@borrow_end`), because the other thread may overwrite it at once (`E0419`). Records use 8-byte-aligned contiguous framing with a wrap sentinel and `max_record_len = (cap / 2) - 8`, so any valid record fits in one shot even after small records advance `head`/`tail` past the midpoint.
- **Nothing blocks.** Each end belongs to its thread's loop, which reports `Message` when there is something to receive, when a `reserve` that failed would now fit, or when the other end closed.
- **A record that can never fit** returns `RingErr.TooLarge`, so nobody waits for space that can't come. A closed receiver returns `RingErr.Closed`.
- **Closing** happens in `Drop` (and explicitly via idempotent `close_sender` / `close_receiver`), so a panic closes a thread's ends too. The receiver still gets what was sent before.
- **The thread that starts the others** must close its ends before it joins them, or they would wait for each other. It does so when its own loop ends, when a thread fails to start, and in a `defer` for panics. The rings, `sleeping` flags and wakeup handles outlive the threads.
- **Several senders** use one ring each.

**Wakeups.** A loop has one `sleeping` flag (`&Atomic[bool]`) and one wakeup handle (`Wakeup` with an optional `wakes: &Atomic[usize]` counter and optional `wake: fun(usize)` + `token: usize` for the event loop's descriptor). Sending, releasing space and closing all follow the same steps:

| Making a change | Going to sleep |
| --- | --- |
| 1. Publish it | 1. Set `sleeping` to true |
| 2. Swap the other loop's `sleeping` to false | 2. Read the state of all rings again, and check failed `reserve`s |
| 3. If it was true, wake that loop | 3. If anything is new, set `sleeping` to false and don't block |

The steps are sequentially consistent, so either the sleeper sees the change or the other side sees the flag. While a loop is busy, channels cost no system calls.

**Why not `std/chan`?** It takes a lock, blocks its thread and allocates on the heap. In a C test on Apple silicon, a ring took about 20 ns per message and a locked queue about 25 ns. The real gain is that a thread waits for everything in one place.

### What the compiler needs (implemented)

- **`std/ring` shared-memory primitives and borrow rules:** `@arena_alloc_bytes`, `@shared_bytes_mut`, `@shared_bytes_ref`, and `@borrow_end` let `RingSender` and `RingReceiver` mutate shared arena bytes through `Atomic`-style concurrency, end record borrows on `commit`/`release` (`E0419`), remain non-copyable (`E0411`) and non-sendable to owned threads (`E0421`), and move into scoped threads while enforcing that the ring's arena outlives the scope (`E0423`). Scoped write checking skips read-only held borrows, and `mem.replace` / `take_sender` pointee extraction drops the container's local slot while keeping the arena origin.
- **A stack size for new threads:** `std/thread.spawn_with_stack` and `std/thread.spawn_in_with_stack` (over `@thread_spawn_stack` and `@thread_spawn_in_stack`) accept a `usize` byte size (`0` = default 8 MiB, minimum `std/thread.min_stack_size()` = 256 KiB, rounded up to the OS page size; smaller or invalid sizes return `ThreadErr.SpawnFailed`).
- **`with arena name(size, limit)`:** caps total bytes allocated from a lexical arena to `limit` bytes (evaluated once as `usize` on entry); any allocation or in-place growth over the limit returns `AllocErr`, while zero-byte allocations succeed and earlier allocations stay intact.

The multi-worker prototype (`evals/mainline/concurrency/ring_worker_prototype.tin`) passes: a runtime-chosen worker count started recursively like `std/http` (using a stack-linked `MainNode` per recursive frame so main's ends need no heap allocation and never alias a vector parameter), two rings per worker in a bounded arena, 256 KiB worker stacks, bidirectional traffic, and a panic in one worker that closes its ends via `Drop`.

## 7. System layer

The loop is Tinfold code. The C runtime adds one small function per system call, and each becomes an intrinsic in the [builtin table](DECISIONS.md#6-names-live-in-data-tables) with a [capability](SANDBOX.md#5-capabilities): `net` for sockets, `process` for `watch`, `adopt` and `Stop`.

| Operation | macOS | Linux |
| --- | --- | --- |
| Wait | `kqueue`, `EV_CLEAR` | `epoll`, `EPOLLET` |
| Wake from another thread | `EVFILT_USER` | `eventfd` |
| Watch a child | `EVFILT_PROC` | `pidfd_open` |

- **Events have one format,** a token and flags in two 64-bit words, so the LLVM IR is the same on both systems.
- **Descriptors** close on `exec`. Only those that a loop owns are nonblocking. The other end of a pipe or socket pair stays as it was.
- **`SIGPIPE`** never arrives: sockets turn it off, and a process with a loop ignores it. A child process gets the default back.
- **A child that has already ended** can't be registered on macOS (`ESRCH`), so the loop reports `Exited` at once.
- **`pidfd_open`** works in Docker. If a system lacks it, only `watch` fails.

**`io_uring` isn't part of this.** In [one comparison](https://blog.victorbona.dev/blog/io-uring-vs-epoll-measured), epoll reached 64% to 88% of its throughput. But macOS doesn't have it, [Docker blocks it](https://github.com/moby/moby/pull/46762) by default, and [gVisor](https://gvisor.dev/docs/user_guide/compatibility/), which App Platform uses, turns it off. The API would allow it later, because the loop owns all buffers.

## 8. Network threads

```text
                         ┌─ ring ─► network thread 1 ◄──► its clients
clients ──► main thread ─┼─ ring ─► network thread 2 ◄──► its clients
            accepts only └─ ring ─► network thread N ◄──► its clients
```

- **The main thread** accepts a connection and gives it to the network thread with the fewest. It never reads or writes a client's bytes.
- **A network thread** owns the connection until it closes: reading, sending, timers and the program's handlers. Only then does it tell the main thread, which keeps the counts. It also does so if it couldn't take the connection.
- **The cost** is one small message per connection, not per request.
- **When all network threads are full,** the main thread stops accepting until one reports a free slot. New clients wait in the system's queue. It also asks the network threads for room, with the event `Crowded`. HTTP then closes the client that has been idle the longest. All full threads are asked at once, because one alone may have no idle client. So each may close one, and the next clients take the extra slots.
- **An accepted socket always has one owner.** The main thread keeps it if `hand_over` fails, and the network thread owns it once it takes it. In between, it belongs to the handover queue, which the main thread owns. After joining the network threads, it closes every socket still in a queue.

The number of network threads is set when the program starts, and one is enough for a small machine. Data that all of them read and none changes, such as a file cache, is loaded first and lent to them.

**The caller provides the number of threads and a thread function.** `serve` does the rest: it starts the threads, accepts, hands over, and joins everything at the end.

```tin
fun serve_clients(seat: net.Seat[App]) -> usize {
    l := net.join(seat) or { return 1; };      // this thread's loop
    defer net.close(l);
    for true {
        net.wait(&!l) or { return 1; };
        // events of many connections, as in section 3, where Stop returns
    }
}

net.serve(net.Config { port = 8787, threads = 4, connections = 1024 }, &app, serve_clients)?;
```

- **`serve_on`** does the same with a listener that the program already has. It also sets how many of a loop's connections are for clients, and can end after a number of clients.
- **The function runs once per thread,** not once per connection. New connections arrive as `Opened` events.
- **It returns when it gets `Stop`.** `serve` ends all threads this way: after a signal, if accepting fails, or if any thread fails to start or returns early. It closes the handover queues, which each loop reports as `Stop`, and then joins the threads.
- **`app`** is the data that all threads may read. What a thread changes, it creates itself.
- **The function opens the loop itself,** because the borrow checker doesn't let a loop be passed to a function it doesn't know (`E0420`). A prototype of this form compiles.
- **HTTP hides all this.** Its callers give a number of threads and a handler per route. `accept_for` and `hand_over` are for programs whose main thread has more to do.

## 9. Done when

**The [HTTP performance test](HTTP-BENCHMARK.md)** measures connections, thread counts and memory. **A second benchmark** is an echo server and client in Tinfold, with 1, 64 and 1,024 connections and messages of 64 bytes and 16 KiB. It counts throughput, latency, CPU time, system calls and memory. Go and Tokio run the same test for comparison.

- At least 90% of the throughput of a C program that makes the same system calls.
- No allocation after `open`.
- Throughput with four network threads is at least three times that of one, on a machine with enough cores.
- 1,000 idle connections use less than 1 MiB, also after each has got a short reply and has filled its send buffer once, and change a busy one's median latency by less than 5%.
- 100 clients that read their replies slowly or never change it by less than 5% too.

**Evals** in `evals/mainline/net/` and `evals/mainline/concurrency/`, on both systems:

- Partial writes, a full send buffer, a send that can never fit, a paused and resumed reader, no descriptors left, a half-closed peer and a reset. No connection is lost or left open when threads stop during a handover, and `serve` returns if one thread fails.
- A late event never reaches the next connection in its slot. A `wait` with undelivered events changes nothing.
- Deadlines that move both ways.
- Rings that are full, empty, wrapped, closed from each end and closed by a panic, a large record after small ones, and a stress test for lost wakeups.
- Negative and `diag_*` evals for bytes kept past `wait`, `commit` or `release`, a copied ring end, and a loop that isn't closed.

**Order,** one pull request each: the compiler changes and prototype, the loop with sockets and the benchmark, timers and `Stop`, channels, network threads.
