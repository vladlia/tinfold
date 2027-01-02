# Tinfold Documentation

A snapshot of the Tinfold language, compiler, runtime, standard library, and tooling.

[Glossary](../GLOSSARY.md) · [Language Reference chapters](langref/) · [Runnable examples](../examples/)

## Language

- [Language](LANGUAGE.md) — syntax, types, visibility, traits, and collection contracts.
- [Iteration](ITERATION.md) — preloaded `Iterable`/`RefIterable`, container iterators, and `for`-loop lowering.
- [Memory and ownership](MEMORY.md) — arenas, `Drop`, storage proofs, and borrow checking.
- [Strings and characters](STRINGS.md) — `char`, `&str` UTF-8 views, `String<s>`, and text-borrow rules.
- [Unified enums](ENUMS.md) — declarations, matching, ownership, representation, and reflection.
- [Comptime and const generics](COMPTIME.md) — `comptime` evaluation, static data, const generics, and `std:meta`.
- [Data constraints](CONSTRAINTS.md) — pair and quantified slice constraints.
- [Relational dataflow](FLOW.md) — `type Name flow`, recursive rules, stratification, queries, and deltas.
- [SIMD](SIMD.md) — vector operations, packed weights, and target tiers.
- [Tensors](TENSOR.md) — `tensor` comprehensions, views, layouts, and lowering.
- [Tensor execution](TENSOR-EXECUTION.md) — CPU/GPU dispatch, packing, and fusion regions.
- [Decoder tensor kernels](TENSOR-DECODER.md) — packed GEMV, short GEMM, BF16 loading, and grouped attention.
- [Assembly](ASSEMBLY.md) — `asm` blocks for standard-library target machine code.

## Compiler & Runtime

- [Runtime](RUNTIME.md) — panics, recovery, threads, synchronization, and instrumentation.
- [Compiler](COMPILER.md) — C11 seed, native pipeline, LLVM lowering, and self-hosting fixed point.
- [Interpreter](INTERPRETER.md) — `tinfold run --interpret`: direct execution of checked MIR and sandboxing.
- [Diagnostics](DIAGNOSTICS.md) — diagnostic codes, spans, rendering, and exit status.
- [Check proofs](PROOFS.md) — static proof rules used by `--prove-checks`.
- [Sandboxed modules](SANDBOX.md) — module whitelists, capabilities, and execution limits.
- [Linux x86_64 target](LINUX-X64.md) — native `linux-x64` support, target selection, and Docker verification.
- [Source libraries & `TINFOLD_HOME`](LIBRARIES.md) — `tinfold.json`, `tinfold.lock`, `tinfold lib`, and testing.
- [Repository layout and namespace-prefixed imports](REPO-LAYOUT-AND-IMPORTS.md) — syntax and toolchain migration design.
- [Design decisions](DECISIONS.md) — standing contracts and core engineering goals.

## Standard & First-Party Libraries

- [Math (`std:math`)](MATH.md) — numeric traits, checked arithmetic, and generic math operations.
- [JSON, bytes, and SHA-2](JSON.md) — streaming `std:json`, `std:bytes`, `std:sha256`, and `std:sha512`.
- [Structured logging (`std:log` & `web:log`)](LOGGING.md) — zero-alloc-fast-path JSON-lines logger, panic reporter, and canonical HTTP request logging.
- [Gzip and DEFLATE](GZIP.md) — pure-Tinfold `std:crc32`, `std:deflate`, and `std:gzip`.
- [Async networking](NET.md) — event loop, nonblocking sockets, timers, and channels.
- [HTTP/1.1 (`std:http`)](HTTP.md) — wire parser/serializer, router, workers, and panic isolation.
- [Web framework (`libs/web`)](WEB.md) — typed state, route groups, auth, rate limiting, CORS, and headers over `std:http`.
- [Blocking web workers (`web:blocking`)](BLOCKING-WEB-WORKERS.md) — fixed-slot blocking worker pool and structured background services without `async/await`.
- [HTTP client (`std:http/client`)](HTTP-CLIENT.md) — event-loop and blocking outbound HTTP/HTTPS requests.
- [TLS (`std:tls` & `std:crypto`)](TLS.md) — signatures, X.509 certificates, and TLS 1.3.
- [Firebase (`libs/firebase`)](FIREBASE.md) — user sign-in and token verification.

## Tooling & Style

- [Direct evals](DIRECT-EVALS.md) — compiler-reported dependencies, feature queries and incremental verifier state.

- [Language server (`tinfold-lsp`)](LSP.md) — IDE integration and Zed extension.
- [Coding guidelines](CODING-GUIDELINES.md) — idioms, arenas, hot loops, and code structure.
- [TinCode](TINCODE.md) — native macOS code editor for Tinfold projects.
- [Memory profiler](../tools/memory-profiler/README.md) — allocation trace viewer on macOS.
