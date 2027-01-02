# HTTP/1.1 (`std:http`)

`std:http` is an HTTP/1.1 server and wire protocol library. It runs on the [event loop](NET.md): a few network threads serve any number of clients, and **a slow or idle client never holds up another one**.

## 1. Design principles

- **Ergonomic API & panic isolation (Go):** Route registration puts the handler last ([Decisions](DECISIONS.md#7-smaller-conventions)) so trailing closures read naturally (`http.get(&!r, "/") |req, res| { ... }?`). Each request runs inside a `std.worker.run` recovery boundary; a panicking handler unwinds cleanly, emits `500 Internal Server Error`, and leaves its network thread and all other clients alone.
- **Zero-copy slices, typed enums & linear ownership (Rust):** Parsed request metadata (`target`, `path`, `query`, `headers`, `body`, `params`) are zero-copy `&Slice[u8]` views into the bytes as they were received. `Method`, `Status`, `Version`, and `HttpErr` are typed enums/errors. `Router` and `Server` are linear owners whose destructors release stored closures and the listening socket.
- **Bounded limits & zero-alloc fast path (Zig):** Every wire limit (`max_header_bytes`, `max_body_bytes`, `max_keepalive_requests`, `MAX_HEADERS`, `MAX_PARAMS`) is explicit and enforced before allocating. A thread reuses its buffers, so a request that arrives whole causes **no heap or arena allocation** in the server.
- **Arena-per-request, flat structs & data tables (Odin):** Each request dispatches inside a lexical `with arena req { ... }` block so dynamic handler scratch allocations are reclaimed in bulk in O(1). Wire types are flat value structs, and status reasons, method names, and MIME mappings live in static data tables.

## 2. Module layout

| File in `std/` | Role |
| --- | --- |
| `http.tin` | The public API |
| `http/proto.tin`, `http/status.tin` | Parsing and writing messages. No sockets, threads or closures |
| `http/pattern.tin`, `http/router.tin` | Routes, hooks and the call of a handler. Never sees a socket |
| `http/reply.tin` | Builds a reply from its head, headers and body |
| `http/request.tin` | Checks and handles one request at the start of some bytes |
| `http/conns.tin` | What a thread knows about its clients: phases, time limits, tickets |
| `http/input.tin` | Unfinished input, and the places for whole requests |
| `http/room.tin` | Which clients give way when others wait for a slot or a place |
| `http/engine.tin` | Turns events of the loop into requests and replies |

Callers that only need server routing import `std:http`. Callers that name `Method`/`Status`/`Version` enum variants directly (or use the wire parser/serializer standalone) also import `std:http/proto`:

```tin
import http "std:http"
import proto "std:http/proto"
```

## 3. Wire protocol: `std:http/proto`

`std:http/proto` is pure library code over `&Slice[u8]` and `&!VecBuffer[u8]`. Parsing performs **zero allocations**.

### 3.1 Constants and errors

```tin
pub const MAX_HEADERS: usize = 64;

pub type ProtoErr error {
    Incomplete;                  // Need more bytes before "\r\n\r\n" is complete
    MalformedRequestLine;        // Invalid request line syntax -> 400
    UnknownMethod;               // Method token not in Method -> 501
    UnsupportedVersion;          // Version other than HTTP/1.0 or HTTP/1.1 -> 505
    MalformedHeader;             // Bad header name, missing ':', or CL+TE conflict -> 400
    TooManyHeaders;              // More headers than headers_out.len -> 431
    HeadersTooLarge;             // Header block exceeds max_header_bytes -> 431
    InvalidContentLength;        // Non-numeric, overflowing, or conflicting Content-Length -> 400
    UnsupportedTransferEncoding; // Transfer-Encoding present (e.g. chunked) -> 501
    MissingHost;                 // HTTP/1.1 request without Host header -> 400
    OutOfMemory;                 // Serialization buffer growth failed
}
```

### 3.2 Types

```tin
pub type Method enum[u8] {
    Get = 0;
    Head = 1;
    Post = 2;
    Put = 3;
    Patch = 4;
    Delete = 5;
    Options = 6;
}

pub type Version enum[u8] {
    Http10 = 0;
    Http11 = 1;
}

pub type Status enum[u16] {
    Ok = 200;
    Created = 201;
    Accepted = 202;
    NoContent = 204;
    MovedPermanently = 301;
    Found = 302;
    NotModified = 304;
    TemporaryRedirect = 307;
    PermanentRedirect = 308;
    BadRequest = 400;
    Unauthorized = 401;
    Forbidden = 403;
    NotFound = 404;
    MethodNotAllowed = 405;
    RequestTimeout = 408;
    Conflict = 409;
    PayloadTooLarge = 413;
    UriTooLong = 414;
    UnprocessableEntity = 422;
    TooManyRequests = 429;
    HeaderFieldsTooLarge = 431;
    InternalServerError = 500;
    NotImplemented = 501;
    BadGateway = 502;
    ServiceUnavailable = 503;
}

pub type Header struct {
    name: &Slice[u8];
    value: &Slice[u8];
}

pub type RequestHead struct {
    method: Method;
    version: Version;
    target: &Slice[u8];     // Raw request-target, e.g. "/users/42?active=1"
    path: &Slice[u8];       // Sub-slice of target before '?'
    query: &Slice[u8];      // Sub-slice of target after '?' ("" if absent)
    header_count: usize;    // Entries populated in caller's headers_out[0..header_count]
    body_offset: usize;     // Byte offset in raw immediately after "\r\n\r\n"
    content_length: usize;  // Parsed Content-Length (0 if absent)
    keep_alive: bool;       // Effective keep-alive per RFC 9112 §9.3
}
```

### 3.3 Functions

```tin
// Case-insensitive ASCII comparison (zero allocations).
pub fun eq_ignore_ascii_case(a: &Slice[u8], b: &Slice[u8]) -> bool

// Static lookup tables.
pub fun parse_method(token: &Slice[u8]) -> ?Method
pub fun method_name(m: Method) -> &<static>Slice[u8]
pub fun status_code(s: Status) -> u16
pub fun status_reason(s: Status) -> &<static>Slice[u8]
pub fun version_bytes(v: Version) -> &<static>Slice[u8]

// Case-insensitive header lookup over a parsed header slice.
pub fun find_header(headers: &Slice[Header], name: &Slice[u8]) -> ?&Slice[u8]

// Zero-copy HTTP/1.1 request-head parser.
// Populates headers_out[0..head.header_count] with views into `raw`.
// Note: fixed-size arrays `[Header; N]` do not coerce to `&!Slice[Header]` today;
// pass a pre-allocated reusable `VecBuffer[Header]` as `&!headers_buf`.
pub fun parse_request_head(
    raw: &Slice[u8],
    max_header_bytes: usize,
    headers_out: &!Slice[Header],
) -> RequestHead ! ProtoErr

// Writes status line, Content-Length (omitted for 204 No Content), Connection,
// structured headers (rejecting Content-Length, Transfer-Encoding, and non-tchar names),
// and CRLF terminator.
pub fun write_response_head(
    out: &!VecBuffer[u8],
    version: Version,
    status: Status,
    headers: &Slice[Header],
    content_length: usize,
    keep_alive: bool,
) -> void ! ProtoErr

// Convenience: writes response head followed by `body` into `out`.
pub fun write_response(
    out: &!VecBuffer[u8],
    version: Version,
    status: Status,
    headers: &Slice[Header],
    body: &Slice[u8],
    keep_alive: bool,
) -> void ! ProtoErr
```

### 3.4 Parsing rules

1. **Header framing:** Scan `raw` for `\r\n\r\n`. If not found and `raw.len > max_header_bytes`, return `ProtoErr.HeadersTooLarge`; otherwise return `ProtoErr.Incomplete`. If found with `body_offset > max_header_bytes`, return `ProtoErr.HeadersTooLarge`.
2. **Request line:** `METHOD SP TARGET SP VERSION CRLF`.
   - Reject missing spaces, empty target, or CTL bytes (`< 0x20` or `0x7f`) with `ProtoErr.MalformedRequestLine`.
   - Split `target` at the first `'?'` into `path` and `query`.
   - Map `METHOD` via `parse_method`; unknown tokens return `ProtoErr.UnknownMethod`.
   - Accept `"HTTP/1.1"` (`Version.Http11`) and `"HTTP/1.0"` (`Version.Http10`); any other version returns `ProtoErr.UnsupportedVersion`.
3. **Header lines:** Each line splits at the first `':'`.
   - Header names must be non-empty RFC 9110 `tchar` tokens (no whitespace before `':'`). Obsolete line folding (`obs-fold`) is rejected with `ProtoErr.MalformedHeader`.
   - Header values have leading and trailing OWS (`' '`, `'\t'`) trimmed.
   - Exceeding `headers_out.len` returns `ProtoErr.TooManyHeaders`.
4. **Framing and smuggling rules (RFC 9112 §3.2, §6.3):**
   - `Version.Http11` requires **exactly one** `Host` header: missing `Host` returns `ProtoErr.MissingHost` (`400`), and duplicate `Host` headers return `ProtoErr.MalformedHeader` (`400`).
   - If both `Transfer-Encoding` and `Content-Length` appear, return `ProtoErr.MalformedHeader` (`400 Bad Request`).
   - If `Transfer-Encoding` appears alone, return `ProtoErr.UnsupportedTransferEncoding` (`501 Not Implemented`) in v1.
   - Duplicate `Content-Length` headers or invalid/overflowing values return `ProtoErr.InvalidContentLength` (`400 Bad Request`).
5. **Keep-alive:** Defaults to `true` for `Version.Http11` and `false` for `Version.Http10`. Any `Connection` header token matching `close` (case-insensitive) sets `keep_alive = false`; for `Version.Http10`, a `keep-alive` token (without `close`) sets `keep_alive = true`.

## 4. Server & router: `std:http`

### 4.1 Re-exports and `HttpErr`

```tin
pub type Method = wire.Method;
pub type Status = wire.Status;
pub type Version = wire.Version;
pub type Header = wire.Header;

pub type HttpErr error {
    // Lifecycle & I/O
    BindFailed;
    AcceptFailed;
    ReadFailed;
    WriteFailed;
    ThreadSpawnFailed;
    OutOfMemory;

    // Route registration
    InvalidPattern;
    DuplicateRoute;

    // Request / handler outcomes
    BadRequest;
    HeadersTooLarge;
    PayloadTooLarge;
    MethodNotAllowed;
    NotFound;
    UnsupportedVersion;
    NotImplemented;
    InternalError;
}
```

### 4.2 Request

```tin
pub const MAX_PARAMS: usize = 16;

pub type Param struct {
    name: &Slice[u8];   // Pattern parameter name (without ':'), or "*" for wildcard
    value: &Slice[u8];  // Zero-copy slice into request path
}

pub type Request struct {
    method: Method;
    version: Version;
    target: &Slice[u8];
    path: &Slice[u8];
    query: &Slice[u8];
    headers: &Slice[Header];
    body: &Slice[u8];
    params: &Slice[Param];
    keep_alive: bool;
}

// Zero-copy accessors (zero allocations).
pub fun req_header(req: &Request, name: &Slice[u8]) -> ?&Slice[u8]
pub fun req_param(req: &Request, name: &Slice[u8]) -> ?&Slice[u8]
pub fun req_query_param(req: &Request, key: &Slice[u8]) -> ?&Slice[u8]
```

`req_query_param` scans `req.query` (`k1=v1&k2=v2`) on the fly and returns the raw (un-decoded) value slice for the first matching key, or `none`.

### 4.3 Response

`Response` collects headers and body bytes in the thread's reply buffers. Because `Response` stores **no borrowed `&Slice[u8]` fields**, handlers may pass static strings, request slices, local buffers, or arena slices to any `res_*` function without borrow-lifetime friction.

```tin
pub const MAX_RESPONSE_HEADERS: usize = 64;

pub type Response struct {
    status: Status;
    out: &!Reply;                 // the thread's reply buffers
    later: ?usize;                // set by `res_later`
    header_count: usize;
    has_content_type: bool;
    has_connection: bool;
    close_requested: bool;
}
// Internal fields are public for sibling `std/http/*` submodules; callers should
// interact through `res_*` functions rather than mutating internal fields directly.

// Status & headers
pub fun res_status(res: &!Response, status: Status)
pub fun res_header(res: &!Response, name: &Slice[u8], value: &Slice[u8]) -> void ! HttpErr

// Body writers (append or set)
pub fun res_body(res: &!Response) -> &!VecBuffer[u8]
pub fun res_write(res: &!Response, data: &Slice[u8]) -> void ! HttpErr
pub fun res_text(res: &!Response, text: &Slice[u8]) -> void ! HttpErr
pub fun res_json(res: &!Response, json: &Slice[u8]) -> void ! HttpErr
pub fun res_bytes(res: &!Response, content_type: &Slice[u8], data: &Slice[u8]) -> void ! HttpErr

// The program answers later (section 7)
pub fun res_later(res: &!Response, tag: usize)
```

Behavior:
- `res_header` rejects empty or non-`tchar` `name`, `\r`/`\n`/NUL bytes in `value`, and reserved framing headers (`Content-Length`, `Transfer-Encoding`) with `HttpErr.BadRequest`, and rejects exceeding `MAX_RESPONSE_HEADERS` with `HttpErr.HeadersTooLarge`. It appends `name + ": " + value + "\r\n"` to the reply's headers, tracks `has_content_type` and `has_connection`, and scans comma-separated `Connection` tokens for `close` (a handler setting `Connection: keep-alive` never suppresses a server-forced `Connection: close`).
- `res_text` sets `Content-Type: text/plain; charset=utf-8` (if not already set) and writes `text` to the body.
- `res_json` sets `Content-Type: application/json; charset=utf-8` (if not already set) and writes `json` to the body.
- `res_bytes` sets `Content-Type` to `content_type` (if not already set) and writes `data` to the body.
- `res_body` returns `&!VecBuffer[u8]` so callers can format directly into the response buffer with `std.fmt.format` without an intermediate copy.
- Nothing is written to the TCP socket until the handler returns normally; if the handler panics or returns an `HttpErr`, the server discards the partial `Response` buffers and emits a clean error response. For `204 No Content`, `304 Not Modified`, and `HEAD` requests, no body bytes are transmitted on the wire (`204` also omits `Content-Length`).

### 4.4 Handlers and Router

Handlers take `(&Request, &!Response)` and return `void ! HttpErr`. Registration functions accept `&fun(...)` as their **last** parameter and copy the closure to the heap via `std.closure.heap` (mapping `AllocErr` to `HttpErr.OutOfMemory`).

```tin
pub type BeforeHook = fun<heap>(&Request, &!Response) -> bool ! HttpErr;
pub type AfterHook = fun<heap>(&Request, &!Response) -> void ! HttpErr;

pub type Router struct {
    priv routes: VecBuffer[Route];
    priv not_found: VecBuffer[fun<heap>(&Request, &!Response) -> void ! HttpErr];
    priv before: VecBuffer[BeforeHook];
    priv after: VecBuffer[AfterHook];
}

pub fun router_new() -> Router

pub fun route(
    r: &!Router,
    method: Method,
    pattern: &Slice[u8],
    handler: &fun(&Request, &!Response) -> void ! HttpErr,
) -> void ! HttpErr

pub fun get(r: &!Router, pattern: &Slice[u8], handler: &fun(&Request, &!Response) -> void ! HttpErr) -> void ! HttpErr
pub fun head(r: &!Router, pattern: &Slice[u8], handler: &fun(&Request, &!Response) -> void ! HttpErr) -> void ! HttpErr
pub fun post(r: &!Router, pattern: &Slice[u8], handler: &fun(&Request, &!Response) -> void ! HttpErr) -> void ! HttpErr
pub fun put(r: &!Router, pattern: &Slice[u8], handler: &fun(&Request, &!Response) -> void ! HttpErr) -> void ! HttpErr
pub fun patch(r: &!Router, pattern: &Slice[u8], handler: &fun(&Request, &!Response) -> void ! HttpErr) -> void ! HttpErr
pub fun delete(r: &!Router, pattern: &Slice[u8], handler: &fun(&Request, &!Response) -> void ! HttpErr) -> void ! HttpErr
pub fun options(r: &!Router, pattern: &Slice[u8], handler: &fun(&Request, &!Response) -> void ! HttpErr) -> void ! HttpErr

pub fun set_not_found(
    r: &!Router,
    handler: &fun(&Request, &!Response) -> void ! HttpErr,
) -> void ! HttpErr

pub fun use_before(
    r: &!Router,
    hook: &fun(&Request, &!Response) -> bool ! HttpErr,
) -> void ! HttpErr

pub fun use_before_boxed(
    r: &!Router,
    boxed: fun<heap>(&Request, &!Response) -> bool ! HttpErr,
) -> void ! HttpErr

pub fun use_after(
    r: &!Router,
    hook: &fun(&Request, &!Response) -> void ! HttpErr,
) -> void ! HttpErr

pub fun use_finish(r: &!Router, hook: &fun(&FinishInfo) -> void) -> void ! HttpErr
pub fun use_finish_boxed(r: &!Router, boxed: fun<heap>(&FinishInfo) -> void) -> void ! HttpErr
```

`Router` is linear and implements automatic cleanup via synthesized `Drop` (freeing its heap route table, owned pattern segments, middleware hook lists, and stored `fun<heap>` closures).

#### Middleware (`use_before` and `use_after`)

`Router` supports zero-allocation request/response middleware hooks copied to the heap at registration via `std.closure.heap` (trailing-closure friendly: `http.use_before(&!r) |req, res| { ... }?`):

0. **`use_first`:** Checks a request before its body has arrived. It returns a status to refuse the request, which closes the connection, or `none`. It runs each time that more of the request arrives, so it may run once or several times, and must only decide. `body` is empty until all of it is there, which `Content-Length` tells apart from a request without one. Access rules belong here, because a refused client can't make the server keep a body.
   **`use_light`** marks a path whose requests never wait for a [place](#52-slots-and-places), such as a health check. A body gets a 413 at once. The reply must fit into the send buffer and can't come later, otherwise it becomes a 500.
0. **`use_owner` and `limit_owner` (shares):** `use_owner` sets a function that says who owns a request, such as a person, as a `u64`. 0 means nobody. It runs once per request, after the head has passed the limits and `use_first`, and before the request waits for a place or its body is read, so its request has no body. A request is **in progress** from then until its whole answer has gone out or the client is gone. That covers a request waiting for a place, one whose body is being read, one answered later, and a reply its client reads slowly, which keeps its place. A connection's own earlier reply doesn't count against its next request, so pipelined and keep-alive requests aren't refused for it. `limit_owner(&!r, most)` lets one owner have at most `most` requests in progress. More get `429 Too Many Requests` with `Retry-After: 2`, as a request that waited too long gets 503, and their connection closes. 0, the default, means any number. When a [place](#52-slots-and-places) comes free, it goes to a waiting request whose owner holds the fewest places, and among those to the one that has waited longest. Waiting requests don't count there, so an owner with many waiting requests and none running isn't passed over by a stream of owners with one each. Requests of owner 0 count as one owner for places, and are never refused for the limit, so a program that gives every request owner 0 behaves as one without `use_owner`. `http.owner(&h, ticket)` returns a later request's owner. Counts are kept per network thread, as places are, so with `workers = N` one owner can have up to `N × most` requests in progress across the server. Each client keeps its request's owner, so the counts come from a scan of the thread's clients, and nothing else has to be kept in step when a client leaves. The limit takes one scan per head, counting clients of the owner that are in progress or hold a place, and the order one scan per waiting candidate with an owner when a place comes free. Without `use_owner`, nothing runs and nothing is reserved, and the order is by waiting time alone.
1. **`use_before` (`BeforeHook`):** Runs in registration order before route dispatch.
   - Returning `true` continues to the next `before` hook and then to route dispatch (matched route, `405`, or `not_found`).
   - Returning `false` short-circuits remaining `before` hooks and route dispatch (e.g. after writing `401 Unauthorized` to `res`); `after` hooks still run before `res` is flushed so logging and metrics observe short-circuited responses.
2. **`use_after` (`AfterHook`):** Runs in registration order after route dispatch (or after a `before` short-circuit), before `res` is serialized and flushed to the socket.
3. **Errors & panic isolation:** Both `before` and `after` hooks execute inside the per-request lexical arena (`with arena req`) and inside the `std.worker.run` panic-isolation boundary, performing **no per-request heap or arena allocations**. If any hook or route handler returns an `HttpErr` or panics, remaining hooks are skipped, the partial `Response` is discarded, and the server emits a clean error (`500 Internal Server Error` + `Connection: close` on panic).

#### Observing immediate replies

Register `http.use_finish(&!r, observe)?` (or `http.use_finish_boxed` for capturing closures) with a function taking `&http.FinishInfo`. Each observer runs once after the router builds an immediate reply, before socket writes. It receives the method, the path without the query, the raw `query`, the matched `route` pattern (empty for `405`/`404`/`Screened`), parsed request `headers` (borrowed only during the call), numeric `status`, intended wire `response_body_bytes`, monotonic `duration_us` from the final dispatch attempt through reply construction, `kind`, `err`, `panic_code`/`panic_site` (when `kind == Panicked`), and two private per-request `Reply` slots (`req_id`, opaque `app_note`) set via `res_set_request_id`/`res_set_app_note` and read via `res_request_id`. Both private slots are preserved across `res_reset` and `mem.wipe`-cleared at the start of every new request. Middleware adding optional response headers can pre-check `http.res_can_fit_header(res, name, value)` (which enforces `MAX_RESPONSE_HEADERS`, framing headroom, and `use_light` body budget). `duration_us` excludes time waiting for a body or a place, observer work and socket writes. For a failed chunked body the timer starts when the decoder reports the failure.

| `FinishKind` | When it occurs |
| --- | --- |
| `Completed` | Normal dispatch, including explicit error statuses, default 404/405 and a before hook returning false |
| `HandlerErr` | A hook or handler returned the `HttpErr` in `err` |
| `Panicked` | Panic recovery replaced the response with a 500 |
| `ReplyBuildErr` | The server could not assemble the reply and substituted a 500 |
| `Screened` | A screening hook refused the request, the owner limit was reached, a light request violated its limits, or a screened chunked body was malformed or oversized |

Each observer has its own panic boundary. Observers run in registration order, including after an earlier observer panics. Direct replies keep their fast path. Without observers the router reads no additional clocks. Requests rejected before routing and deferred answers from `res_later` have no finish event.

#### Serving files from a directory

Use `std.http.static.serve_file_under(res, root, rel_path, cache_control, max_bytes)` only with a **trusted, immutable, symlink-free asset tree**. The regular-file check follows links, so a symlink can escape the root. Pass a decoded relative path. `is_safe_http_rel` rejects empty or absolute paths, NUL, backslash and dot or dot-dot segments. The caller decides how to handle raw percent signs and path length.

An unsafe path, missing file or directory returns `false` with the response untouched, so the handler can try another name. A hit sets status 200, uses `mime_for`, adds nonempty cache control and reads the body in bounded chunks. Oversized files return `HttpErr.PayloadTooLarge`.

#### Routing rules

1. **Pattern syntax** (validated at registration; invalid patterns return `HttpErr.InvalidPattern`):
   - Must start with `'/'`. Root is `"/"` (0 segments).
   - Non-root patterns must not contain empty segments (`"//"` or trailing `'/'`).
   - `:name` matches one non-empty path segment; `name` must be non-empty and must not contain `'/'` or `'*'`. At most `MAX_PARAMS` (16) parameters per route.
   - `*` matches the remainder of the path (zero or more segments) and must be the **final** segment (e.g. `"/static/*"` or `"/*"`). Its captured value (without leading `'/'`) is exposed as `req_param(req, "*")`.
   - Duplicate `(method, pattern)` registration returns `HttpErr.DuplicateRoute`.
2. **Match precedence** (deterministic, zero allocations):
   - **Tier 1 — Exact:** routes with only literal segments.
   - **Tier 2 — Parameterized:** routes with `:param` segments and no `*` (first registered wins).
   - **Tier 3 — Wildcard:** routes ending in `*` (longest literal prefix wins; registration order breaks ties).
3. **`HEAD` fallback:** If a `HEAD` request matches no explicit `HEAD` route, the router dispatches to a matching `GET` route. The server emits the full headers including `Content-Length` and omits the body bytes on the wire.
4. **`405 Method Not Allowed`:** If the path matches one or more routes for other methods, the server responds with `405 Method Not Allowed` and an `Allow` header listing every registered method for that path (including `HEAD` whenever `GET` is registered).
5. **`404 Not Found`:** If no route matches the path for any method, the server invokes `not_found` (if registered) or emits a default `404 Not Found` response.

### 4.5 Server configuration and lifecycle

```tin
pub type ServerConfig struct {
    host: &Slice[u8];              // IPv4 address string, default "127.0.0.1"
    port: usize;                   // 0 = OS ephemeral port, default 8080
    workers: usize;                // Network threads, default 4 (at least 1)
    connections: usize;            // Clients per network thread, default 256
    requests: usize;               // Requests per network thread (section 5.2), default 0 = `connections`
    wait_ms: usize;                // How long a request may wait for its place, default 10000
    max_header_bytes: usize;       // Default 8192
    max_body_bytes: usize;         // Default 1 MiB
    max_reply_bytes: usize;        // Body of a reply, default 1 MiB. A larger one becomes a 500
    max_keepalive_requests: usize; // Per connection, default 1000 (1 = close after each)
    read_buf_bytes: usize;         // Receive buffer of a thread, default 65536
    write_buf_bytes: usize;        // Send buffer of a client, default 8192. A reply's head must fit
    idle_ms: usize;                // Without a request, default 10000
    head_ms: usize;                // For a whole head, default 10000
    stall_ms: usize;               // Body or reply without progress, default 30000
    transfer_ms: usize;            // Body or reply in total, default 60000
    own_connections: usize;        // Extra connections for the program (section 7), default 0
    max_requests: usize;           // 0 = no limit; N > 0 = end after N clients
}

pub type Server struct {
    listener: TcpListener;
    config: ServerConfig;
    bound_port: usize;
}
// Internal fields are public for sibling `std/http/*` submodules; callers should
// use `bind`, `local_port`, `serve`, and `close`.

pub fun default_config() -> ServerConfig
pub fun bind(config: ServerConfig) -> Server ! HttpErr
pub fun local_port(s: &Server) -> usize
pub fun close(s: Server)
pub fun serve(s: Server, router: &Router) -> void ! HttpErr
pub fun listen_and_serve(config: ServerConfig, router: &Router) -> void ! HttpErr
```

- `Server` implements `Drop` so its `TcpListener` is always closed if `bind` succeeds and `serve`/`close` is not reached.
- `bind` opens the listener via `net.listen(config.host, config.port)` and queries `net.local_port(&listener)`, enabling tests to pass `port = 0` and read `http.local_port(&srv)` before serving.
- `serve` consumes `Server`. The main thread only accepts clients and hands each one to the network thread that has the fewest ([Network threads](NET.md#8-network-threads)).
- **When every slot is taken,** some clients [give way](#52-slots-and-places).
- **Shutdown:** `serve` returns after `SIGINT` or `SIGTERM`. It stops accepting, closes clients that have no complete request, and gives replies that are on their way 5 s to finish. See `examples/http/http_stats_server.tin`.

### 4.6 Static assets in memory

Import `std:http/static`. Build one manifest before listening and share it by immutable reference. Drop it after the last handler finishes.

| Call | Contract |
| --- | --- |
| `load_manifest(files, per_asset, total)` | Takes a slice of existing `Asset` declarations. Reads each file and any declared gzip sidecar once, copies the metadata and returns an owning `Manifest`. Use trusted regular files that remain unchanged during startup. |
| `borrow_manifest(items, per_asset, total)` | Takes a slice of `Embedded` records with `url_path`, `plain`, optional `gzip`, `content_type`, `etag` and `cache_control`. Keep both records and bytes alive and immutable for the entire serving lifetime. |
| `serve_manifest(&manifest, req, res, max_bytes)` | Exact lookup of `req.path` without disk I/O. Returns false on a miss and leaves the response untouched. Route GET and HEAD explicitly. The caller sets CSP and decides which routes are public. |

Both startup limits count payload bytes, including gzip alongside plain. Budget the manifest index, metadata and allocator overhead separately. Duplicate paths fail with `DuplicateRoute`, unreadable files with `ReadFailed`, and excess payload with `PayloadTooLarge`. An empty file is valid. A missing declared sidecar fails startup. Each path must start with a slash.

Use an empty content type for `mime_for(url_path)` and empty cache control to omit the header. Supply a quoted build ETag covering both representations, at most 256 bytes (251 with gzip), or leave it empty. Change it whenever either representation changes. Gzip adds `-gzip` inside the quotes. All static manifest responses vary on Accept-Encoding, including plain-only assets. Explicit weights take precedence over wildcards. Excluding every available encoding returns 406. Conditional hits return 304 without a body or Content-Length. On a full reply the selected bytes must fit both `max_bytes` and the remaining response body limit. HEAD uses the same staging space so the reply writer can send the correct length without sending a body. Only `serve_asset_ranged` advertises byte ranges on plain file replies.

See the [parity fixture](../evals/mainline/http/static_manifest.tin) for both constructors and wire framing.

## 5. Connections, keep-alive, and panic isolation

### 5.1 One client

A client is always in one phase, and each phase has its time limit:

```text
        ┌──────────────────────────────────────────────┐
        ▼                                              │ all sent, connection kept
Idle ─► Head ─► Body ─► handler ─► sent at once ───────┤
                           │   └─► Replying ───────────┤
                           └─────► Waiting (later) ────┘
```

| Phase | Waits for | Limit |
| --- | --- | --- |
| Idle | The first byte of a request | `idle_ms`, or `head_ms` before the first request |
| Head | The rest of the head | `head_ms` in total, so sending a byte now and then doesn't help |
| Queued | A place for its request | `wait_ms`, then a 503 with `Retry-After` |
| Body, Replying | The body, or the client taking the reply | `stall_ms` without progress and `transfer_ms` in total |
| Waiting | The program's answer | None. The program decides |

- **Only some requests are Queued,** between Head and Body: those that need a [place](#52-slots-and-places) when none is free.
- **A request that arrives whole** is parsed and handled in the thread's receive buffer. If only a part is there, the client's own input buffer collects the rest. Requests that arrive together are answered in order.
- **Limits come first.** Too large a head gives 431 and too large a body 413, before the body is read. `Expect: 100-continue` gets its `100 Continue` only after these checks, and any other `Expect` a 400.
- **Head and body go out in one system call** if they fit into the send buffer. A longer body is sent from where the handler wrote it, without a copy. If the client doesn't take all of it, the body moves to that client, and the thread goes on with others. The server doesn't read more from this client until everything is sent.
- **A handler blocks its thread** and all clients of that thread while it runs. Slow work belongs into a process or another thread, with [an answer later](#7-answering-later).

### 5.2 Slots and places

A client takes a **slot**, which is cheap: a send buffer, and room for one head. A request that has to be kept takes a **place** as well, which has room for the largest body. `connections` and `requests` set how many of each a thread has.

- **These need a place:** a request whose body hasn't arrived yet, one that is [answered later](#7-answering-later), and a reply that its client takes slowly. A request that arrives whole and is answered at once needs none.
- **Without a free place,** a request waits in the order that they came. The server reads only what fits into the client's room, so that it still notices when the client leaves. After `wait_ms` it gets a 503.
- **A client's next request waits behind the others,** even if they were sent together. A client that has then sent more than fits into its room is closed.
- **A place is free again** once the reply has been sent or the client has gone.

**Clients that hold up others get less time.** As long as somebody waits, these limits replace the longer ones:

| Client | Limit |
| --- | --- |
| Idle | None. The one that has been idle the longest is closed for a client that waits for a slot |
| Just connected | 250 ms for its first byte |
| Head | 1 s in total |
| Body | 1 s without progress. This one also applies when a request waits for a place |

Of several that are too late, the one whose request began first is closed. So clients that stop in the middle of a request can delay another one by about a second, not by `head_ms` or `stall_ms`. One that keeps sending a body slowly, or takes its reply slowly, can hold a place for up to `transfer_ms`.

### 5.3 Panic isolation (`std.worker.run`)

Today's `std.worker.run` takes a plain (non-capturing) function `work: fun(A) -> R`. `std:http` dispatches stored closures through a small argument struct and top-level trampoline:

```tin
type DispatchArg struct {
    handler: &fun(&Request, &!Response) -> void ! HttpErr;
    req: &Request;
    res: &!Response;
}

fun invoke_handler(arg: DispatchArg) -> ?HttpErr {
    arg.handler(arg.req, arg.res) or (err) {
        return err;
    };
    return none;
}
```

At dispatch time inside `with arena request`:

```tin
site := PanicSite { file = b"", line = 0, column = 0 };
handler_err := worker.run(
    DispatchArg { handler = route_handler, req = &req, res = &!res },
    &!site,
    invoke_handler,
) or (_p) {
    return fail(out, shape); // a 500, then the connection closes
};
```

- When a handler panics, `worker.run` unwinds the handler's frames and runs its defers/destructors before returning `Panic`.
- Because `Response` is buffered until `worker.run` succeeds, no partial response is ever written to the socket; the client receives a complete `500 Internal Server Error` with `Connection: close`.
- `std:http` does **not** replace the process-wide `std:panic` reporter; applications may install their own thread-safe reporter via `panic.set_reporter`.

## 6. Memory, arena, and concurrency contract

| Phase | Heap allocations | Notes |
| --- | --- | --- |
| Route or hook registration | One closure each, and one segment list per route | Freed when `Router` drops |
| Start of a network thread | The three reply buffers | All tables, the receive buffer and the clients' buffers are in the thread's arena |
| Request that arrives whole, with a handler that allocates nothing | **0** | An empty `with arena request` takes no memory either |
| Handler with temporary data | **0** | Freed together when the request ends |
| Reply that its client takes slowly | The thread gets a new body buffer | The old one stays with the client until it is sent |

**Input buffers are reserved, not used.** Each client has room for the largest head and each place for the largest request, but the system provides a page only when it is written, and gets it back once the request is handled. Process viewers therefore show a large virtual size.

**Reply buffers are the only ones on the heap.** Their size isn't known before the handler ends, and with slow clients they are freed in any order. A growing buffer in the thread's arena would leave every old block behind until the server stops.

**Concurrency contract:**
- `http.serve` lends `&Router` as a shared read-only borrow to all network threads ([Scoped threads](RUNTIME.md#3-scoped-threads)).
- Route closures may capture copyable values, read-only `&T`, `&Mutex[T]`, `&Atomic[T]`, `&Sender[T]`, or `&Receiver[T]`.
- Route closures must **not** capture `&!T` for state that threads share; use `std.mutex.Mutex[T]` or `std.atomic.Atomic[T]` instead.

## 7. Answering later

A handler that can't answer yet calls `http.res_later(res, tag)` and returns. The program then gets the event `Later` with this tag and a **ticket**, and answers whenever it is ready. For that, it runs the thread's loop itself:

```tin
fun program(seat: net.Seat[http.Site[App]]) -> usize {
    site := http.site[App](&seat);
    h := http.join[App](seat) or { return 1; };
    defer http.close_thread(h);
    for !http.is_done(&h) {
        http.wait(&!h) or { return 1; };
        for true {
            event := http.next(&!h, site.router) or { break; };
            // match event: Later, Gone, Own or Stop
        }
    }
    return 0;
}

http.serve_with[App](srv, &router, &app, program)?;
```

| Event | Meaning |
| --- | --- |
| `Later` | A handler called `res_later`. Has the ticket and the tag |
| `Gone` | This client doesn't wait anymore, so work for it can stop |
| `Own` | An event of the program's own connections, timers, channels or processes, which it adds through `own_loop` |
| `Stop` | The server is stopping. Requests that wait still need an answer |

| Function | Meaning |
| --- | --- |
| `later_body(&h, ticket)` | The request's body, until the next `wait`, `next` or `answer` |
| `wipe_body(&!h, ticket)` | Overwrites the body, such as a password, once the program has used it. False if the client has gone. The server wipes each request's bytes anyway once they're read, dropped or moved, so no copy stays after the answer |
| `later_reply(&!h, ticket)` | The buffer for the reply's body. The program may fill it in pieces |
| `answer(&!h, ticket, status, content_type)` | Sends the reply. `false` if the client has gone or was answered already |
| `answer_with(&!h, ticket, status, headers)` | The same, with any headers |
| `later_head(&h, ticket, &!space)` | The request's path and headers. The headers go to `space`, which `header_space()` makes |
| `pass_body(&!h, ticket, conn, at)` | Sends the body from byte `at` to an own connection without a copy, as much as fits now. Returns the next position. `Room` says when to go on |
| `add_received(&!h, ticket, received, skip)` | Adds what an own connection received to the reply |
| `input_bytes(size)` | The memory that is reserved to read this many bytes, for a program that calculates its use |
| `waited_ms(&h, ticket)` | How long the request waited for its place, so that a program can count it in its own limit |
| `is_sending(&h, ticket)` | Whether the client still hasn't taken the whole reply |

- **An old ticket never reaches another client or request,** because it has the network thread's loop, the connection's generation and the request's number.
- **The client's next request waits** until this one is answered.
- **A client that keeps sending while it waits** is closed once its input buffer is full.
- **A client that ends its sending side counts as gone.** Otherwise a server couldn't notice a cancelled request.
- **A request can become a process:** `net.start` starts one in the thread's loop, `pass_body` gives it the request, and `add_received` collects its output. [Example](../evals/mainline/http/http_pass_on.tin)
- **`own_connections`** reserves slots for the program, so clients can't take them.
- **With plain `serve`,** nobody would answer, so such a request gets a 500.

Using `later_body` after the server went on is an error (`E0419`), and so is a thread function that doesn't close its `Http` (`E0415`).

## 8. Complete usage example

```tin
import atomic "std:atomic"
import fmt "std:fmt"
import http "std:http"
import proto "std:http/proto"

fun main() {
    hits := atomic.new[usize](0);
    hits_ref := &hits;

    r := http.router_new();

    http.get(&!r, b"/health") |_req, res| {
        http.res_text(res, b"ok")?;
    }!;

    http.get(&!r, b"/users/:id") |req, res| {
        n := atomic.add(hits_ref, 1);
        id := http.req_param(req, b"id") or {
            return http.HttpErr.BadRequest;
        };
        http.res_header(res, b"Content-Type", b"application/json; charset=utf-8")?;
        fmt.format(http.res_body(res), b"{{\"id\":\"{}\",\"hits\":{}}}", [id, n]) or {
            return http.HttpErr.InternalError;
        };
    }!;

    cfg := http.default_config();
    cfg.port = 8080;
    http.listen_and_serve(cfg, &r)!;
}
```

## 9. Future work

Not part of this version:

- **`std:net`:** IPv6 and DNS.
- **`std:http`:**
  - `Transfer-Encoding: chunked` request body decoding and opt-in streaming response writer.
  - Route prefix groups.
  - Percent-decoding (`%XX`) and `application/x-www-form-urlencoded` parsing helpers.
  - HTTP/1.1 client (`std:http/client`).
  - TLS (HTTPS) once a TLS library or binding is available.
