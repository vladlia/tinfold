# HTTP client

**Status:** [phases 1 to 3](#phases) and redirects + `download_to_file` are done: both forms (`get`/`send` and event-driven `start`/`take`/`next`), over plain HTTP and TLS 1.3 `https`, with async DNS resolution and redirects. `stream` and IPv6 remain in phase 4.

`std:http/client` makes HTTP/1.1 requests, over plain connections or [TLS](TLS.md). It runs on the same [event loop](NET.md) as the [HTTP server](HTTP.md) and shares its code for reading and writing messages.

**Priorities:** a small program, speed and a small memory footprint, with everything that a client of a web API needs.

## Recommendation

1. **Two forms, one implementation.** `get` and `send` wait for the reply, for command-line programs. `start` and events never wait, for servers.
2. **The reply goes where the caller wants it:** into its arena, like `json.parse`.
3. **Connections stay open and are used again.** This saves far more time than anything else could.
4. **All memory is reserved once,** with fixed limits. `open` puts it into the caller's arena, and nothing is allocated afterwards.
5. **TLS and names of servers become part of it** (phases 2 and 3). The program only passes an address.

## API

### Waiting for the reply

```tin
import http "std:http/client"
import json "std:json"

with arena job {
    reply := http.get(b"http://127.0.0.1:9099/users/7")?;
    doc := json.parse(&reply.body)?;
    // both are gone at the end of the arena
}
```

```tin
request := http.request(http.Method.Post, b"http://127.0.0.1:9099/users");
request.headers = [http.Header { name = b"Content-Type", value = b"application/json" }];
request.body = body;
request.timeout_ms = 5000;
reply := http.send(&request)?;
```

`reply` has `status`, `body` and `head`. `http.header(&reply.head, b"ETag")` finds a header. `send_with` takes a `Config` too.

A status such as 404 is a reply, not an error. `ClientErr` means that there is no complete reply:

| Error | Meaning |
| --- | --- |
| `BadAddress`, `BadRequest` | The address, a header or the time limit isn't allowed |
| `Unsupported`, `UnknownName` | Unsupported scheme/redirect policy, or DNS lookup failed |
| `TlsCertificate`, `TlsHandshake` | Server certificate check or TLS 1.3 handshake failed |
| `TooManyRedirects` | Redirect limit (`Config.redirects`) exceeded |
| `TooLarge` | The request or the reply is over its limit |
| `Full` | Too many requests, or no free timer in the loop |
| `Connect`, `Closed`, `TimedOut` | No connection, an early end, or no reply in time |
| `Damaged` | The reply breaks the rules of HTTP |
| `Stopped` | `send` got Ctrl-C or a signal to end |
| `InvalidConfig`, `OutOfMemory` | The client can't be opened |

### With events

One client belongs to one loop. Here it is inside a server, whose [own connections](HTTP.md) arrive as `Own`:

```tin
c := http.open(http.default_config())?;
defer http.close(c, &!loop);

call := http.start(&!c, &!loop, &request)?;      // copies what it needs, and returns at once

// for each event of the loop:
if http.take(&!c, &!loop, event) {               // false: the event isn't the client's
    for true {
        done := http.next(&!c, &!loop) or { break; };
        match done {
            http.Event.Done(id) -> { use(http.reply(&c, id)!); }
            http.Event.Failed(f) -> { report(f.call, f.err); }
        }
    }
}
```

| Function | Meaning |
| --- | --- |
| `start` | Sends a request, or lets it wait for a connection. `Full` if too many wait |
| `take` | Gives the client an event of the loop |
| `next` | Which request is finished. Call it until it returns `none`: only then is the last reply's connection free |
| `reply` | Status, head and body, lent until the next `take`, `next` or `cancel` |
| `cancel` | Forgets a request. Its connection is closed if it was in use |

| Event | Meaning |
| --- | --- |
| `Done` | The whole reply is there |
| `Failed` | There is none, and why |
| `Head`, `Piece` | Phase 4, only with `stream = true`: status and headers first, then the body in pieces, so its size has no limit |

**No callbacks and no `async`,** like the rest of `std:net/loop`. A call is a slot number and a generation, so an old one never reaches another request.

**The loop needs room:** a connection for each of the client's, and a timer for each request.

**The compiler catches mistakes:** using a reply after `next` (`E0419`), keeping one longer than its arena (`E0419`), and forgetting to close the client (`E0415`).

## Settings

| Field | Default | Meaning |
| --- | --- | --- |
| `connections` | 4 | Open at once, to all servers. At most 1,024, like `waiting` |
| `waiting` | 16 | Requests that wait for a connection |
| `max_request` | 64 KiB | Head and body of a request |
| `max_head` | 16 KiB | Head of a reply |
| `max_reply` | 1 MiB | Body of a reply, without `stream` |
| `connect_ms` | 10,000 | Name, connection and TLS together |
| `timeout_ms` | 30,000 | The whole request, including waiting. Each request can have its own |
| `idle_ms` | 60,000 | How long an unused connection stays open |
| `redirects` | 0 | Phase 4. How many to follow |

Time limits go up to a day. These are fields of `Config`. They have no environment variables, because a program chooses them for its own purpose. A program that lets its user choose adds a flag, a variable and a field, as [TinStudy's settings](TINSTUDY-TINFOLD-SERVER.md) do.

## How it works

```mermaid
flowchart LR
    P["Program"] -->|start| C["client"]
    C -->|"name"| R["system's resolver, own thread"]
    C <-->|bytes| T["std:tls, only for https"]
    T <--> L["std:net/loop"]
    C <-->|"plain http"| L
    C --> W["message, std:http/chunks"]
```

**1. The address.** A new `std:url` splits it into scheme, server, port, path and query, and encodes text for queries and forms. `url.encode` and `url.add_field` do the latter. It refuses a name and password inside an address, spaces and control characters. Header values can't contain line breaks, so data can't add a header.

`url.decode(&!out, text)` appends percent-decoded bytes and preserves literal `+`. Use `url.decode_query_value` for form fields where a literal `+` means space. Both restore the original buffer length on invalid escapes or allocation failure. For fixed storage, `url.decode_into(&!dst[..], text)` returns the number of bytes written and allocates nothing. A destination as long as the input always fits. On `InvalidEncoding` or `BufferTooSmall` the destination can contain a partial result.

**2. The server's name** (phase 2). `getaddrinfo` from the system's library knows about `/etc/hosts`, company networks and local names, so we don't write our own. But it blocks, for many seconds if the network is down. So the C runtime calls it on its own thread, which writes up to 8 addresses into a pipe, and the loop [adopts](NET.md#3-api) the pipe. The thread shares no memory with the program, and a cancelled lookup simply finds its pipe closed. At most 2 run at a time.

**3. The connection.** The client tries the addresses in order (phase 2). Only IPv4 at first, like the loop.

**4. The request** goes out in as few writes as possible.

**5. The reply.** `std:http/client/message` parses its head, and `std:http/chunks` unpacks a body in chunks where it lies. Google's servers use chunks: both services that we tried did. The server could use the same code to accept such requests, which it refuses today with 501.

**6. Afterwards** the connection waits for the next request to the same scheme, server and port. If a new server needs a place, the one that was unused the longest closes.

### Rules

- **A damaged reply closes the connection:** two lengths that differ, a length together with chunks, a missing end, or more bytes than announced.
- **One automatic retry,** only if a *reused* connection closed before any byte of the reply, and only for `GET`, `HEAD` and `OPTIONS`. A write may have worked, so the program decides.
- **Redirects** (phase 4) aren't followed unless asked. Then `Authorization` never goes to another server, and `https` never leads to `http`.
- **Nothing secret in errors.** They name the kind of failure, not the address or headers.
- **No copy of a request stays.** A request may hold a password or credentials, so the client wipes it with `mem.wipe` as soon as its call ends: by the reply, by failing or timing out, or by `cancel`. It also wipes the request memory before growing it, since growing may move it and leave the old block as it was; a redirect's resolved address and the scratch copy of its request, whether the redirect worked or not; and, when the client closes, the requests of calls that haven't ended. It never touches memory that no request used. TLS encrypts its copy in place. A wipe costs about 7 µs per MiB, about a third of the copy the client makes when it writes the request.
- **One slow server delays no other.** Each connection has its own buffers and time limits, and the loop gives each at most 16 KiB per turn.

### Not included

| Left out | Why |
| --- | --- |
| HTTP/2 and HTTP/3 | Much more code. The servers we need all speak HTTP/1.1 |
| Compression | The client asks for none, with `Accept-Encoding: identity`. It would need a decompressor with its own limits |
| Cookies, proxies | No use yet |
| WebSockets | A protocol of its own |

## Size and memory

Call `client.buffer_bytes(&cfg, has_tls)` before opening each event-driven pool. Pass false for `open` and true for `open_https` or `open_with_roots`. Invalid configurations and arithmetic overflow return `ClientErr.InvalidConfig`. The result bounds the client value and its configured buffer payloads in bytes. It excludes growable one-shot clients.

- Each active or waiting call reserves a call slot, a host slot and a page-rounded request buffer.
- Each connection reserves a lane, a second host slot and a page-rounded buffer for `max_head + max_reply + 24576` bytes of reply and parser space.
- TLS adds a core, steady record storage and page-rounded handshake scratch per connection. Enabling redirects adds one URL buffer and one request scratch buffer per pool.

Use checked arithmetic when multiplying by thread counts and adding other pools. The estimate does not bound process RSS. Account separately for allocator rounding and bookkeeping, arena slack, trust roots and loading them, network loops, socket buffers, resolver and OS allocations, stacks and caller-owned requests, copies and parsed data. These external costs have no bound derived from the client configuration. Budget them separately before accepting a memory ceiling.

Keep redirects at zero for writes that must never be forwarded. A timeout, cancellation or lost connection can leave the result of a write unknown. The application decides how to reconcile it.

| | Expected | Basis |
| --- | --- | --- |
| Program with plain HTTP | 242 KB, 204 KB without symbols. The loop alone has 154 KB | Measured with `--release-small`, including the loop |
| Program with `https` | About 300 KB | *Estimate*, see [TLS](TLS.md#parts). The same small test in C had 498 KB with Mbed TLS and 4.0 MB with OpenSSL |
| Client without connections | Less than 64 KiB | *Goal* |
| Open connection | About 20 KiB, 1 KiB without TLS | *Goal* |
| Reply | Its own size | Copied once from the loop's buffer, and once more into the caller's arena by `get` and `send` |

Reserved memory isn't used memory: a reply buffer of 1 MiB takes only what a reply fills, and gives it back afterwards.

**Speed on this machine,** with the server in the same program or on the same computer: 5,000 requests one after another took 0.08 s, with 1.7 MB of memory for both sides. A reply of 200 MB took 0.14 s, with or without chunks. In both tests the program itself used 0.01 s, and the rest is the operating system.

**Speed, in our test against Google:** finding the name took 3 to 23 ms, connecting 15 to 26 ms, the handshake 27 to 40 ms, and the request 43 to 60 ms. A second request on the same connection needs only the last.

## Tests

In `evals/mainline/http/client_*` and `diag_client_*`, with a server in the same program and never over the network. Names and the comparison with `curl` and Go are still open:

- **Replies** with a length, in chunks, until the end of the connection, without a body (204, 304, `HEAD`), after a 100, and cut at every byte.
- **Hostile servers:** an endless head, an endless body, a wrong length, damaged chunks, one byte at a time, and silence. Each ends at its limit, while another request finishes in normal time.
- **Connections:** used again, closed by the server between requests, all in use, and a full queue.
- **Inside a server:** an answer that needs a question to another server first.
- **Cancelling** while waiting, connecting and running. During a lookup with phase 2.
- **Memory:** no allocation after `open`, over 5,000 requests.
- **Names:** `localhost`, an unknown name, and an address that isn't one.
- **`diag_*`** for the three mistakes above, which need the exact messages.
- **Speed:** requests per second on this machine next to `curl` and Go, added to the [HTTP test](HTTP-BENCHMARK.md).

## Phases

| Phase | What | Useful by itself |
| --- | --- | --- |
| 1, done | `std:url`, reading replies and chunks, both forms, connections that stay open. Plain HTTP | Local servers, tests, Firebase's emulator |
| 2, done | Async IPv4 names through the system resolver (`@sys_resolve_start`) | Any `http` server |
| 3, done | `https` via `std:tls` (`open_https`, `open_with_roots`, `send_with_roots`, `download_to_file`) | Web APIs and file downloads |
| 4, partial | Redirects (done), `stream`, IPv6 | Large streaming downloads |

## Open decisions

| Decision | Recommendation |
| --- | --- |
| Ask the system for names, or write our own? | The system. Our own would miss company networks and `/etc/hosts` |
| Follow redirects by default? | No. Web APIs don't need it, and it can lead somewhere unexpected |
