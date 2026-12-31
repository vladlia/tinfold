# Tinfold

The Tinfold language, its self-hosting compiler and its runtime.

## Modules

**Program namespace**:
The root namespace for a Tinfold program’s modules. The entry module can name it, and it defaults to `user`.

**Library namespace**:
The registered name before the colon in a library import. For example, `image:png` selects the `image` library. The standard library’s namespace is `std`. Bare paths stay within the importing unit.

**Parent alias**:
A fully qualified name published by a module in its immediate parent namespace. A parent alias refers to the same module or declaration as its target.

**Root alias**:
A name published by the standard library at the outermost namespace root. It refers to the same module or declaration as its target.

## Functions

**Plain function**:
A function value that captures nothing: a named function or a closure literal without captures.
_Avoid_: Function pointer, non-capturing closure

**Escaping closure**:
A closure that owns its environment on the heap and lives as long as its holder keeps it, bounded only by the borrows it captured.
_Avoid_: Program-scope closure, global closure, heap closure

**Non-escaping closure**:
A closure borrowed from its creating function's frame, valid until that frame ends or its literal is evaluated again. Its captured copies may borrow that function's locals.
_Avoid_: Stack closure, scoped closure, local closure

## Memory

**Borrow**:
A value that points into memory something else owns: `&Slice[T]`, `&!Slice[T]`, `&T`, `&!T` or `&!VecBuffer[T]`, or a value holding one.
_Avoid_: Reference (for the concept), pointer

**Region**:
Memory a borrow may point into. The checker identifies it by its root and depth. [Borrow checking](docs/MEMORY.md#borrow-checking)
_Avoid_: Lifetime, scope

**Storage tag**:
The part of a type that identifies the storage a value depends on. A container's backing storage and the storage its elements borrow can have different tags.

**Invalidation**:
An operation that can end a borrow’s validity, such as freeing, growing, popping, moving an owner, or closing an arena.
_Avoid_: Mutation, conflict

**Local stack**:
A function's frame: its locals and parameters, freed when their scope ends. [Memory kinds](docs/MEMORY.md)
_Avoid_: Stack allocation, alloca

**Global heap**:
The process-wide heap for individually reclaimed allocations. Each program-owned allocation has one owner that can transfer its cleanup obligation.
_Avoid_: Free store, malloc heap

**Drop**:
The destruction of an owned value, including any cleanup it owes for its owned contents and backing storage.
_Avoid_: Release (for value destruction)

**Free**:
The return of an individual heap allocation to its allocator.

**Local arena**:
Storage reclaimed in bulk when its arena scope exits.
_Avoid_: Pool, region allocator

**Arena scope**:
A lexical block that creates a local arena and makes it the current allocation scope.

**Allocation scope**:
The default destination for fresh allocations in a block or call. A call can select one with `f(args)<scope>`. An `<out>` result names the destination selected on entry.

**Result arena**:
The arena that backs a result tagged `<out>` when the selected call scope is an arena.

**Thread arena**:
Each thread’s initial allocation scope. The runtime reclaims it in bulk when the thread exits.
_Avoid_: Thread-local heap, tcache

## Concurrency

**Thread**:
An OS thread running a function, started with `std:thread`. Its entry is a recovery boundary. [Threads](docs/RUNTIME.md#threads-and-synchronization)
_Avoid_: Worker, task

**Scoped thread**:
A thread joined before its scope ends, which may therefore borrow its parent's memory.
_Avoid_: Child task

**Sendable**:
A value that may move to another thread. Its storage, contents and cleanup obligations must all be eligible for transfer.
_Avoid_: Send, thread-safe

**Lend**:
To pass a borrow to a scoped thread. While lent, the memory is read-only to everyone (`&`) or reserved to the borrower (`&!`).
_Avoid_: Share (for `&!`)

## Failure

**Panic**:
The event of a program performing an illegal operation, such as an out-of-bounds index, an integer overflow or a division by zero. A panic is a bug, never an expected outcome.
_Avoid_: Crash, fault, exception

**Trap**:
The procedure that runs when a panic happens: it reports the panic, unwinds, and hands control to a recovery boundary or ends the process.
_Avoid_: Panic handler, signal handler

**Error**:
An expected failure returned as a value (`T ! E`), such as running out of memory or an I/O failure, which the caller handles. An error is never a panic.
_Avoid_: Exception, failure

**Unwinding**:
Leaving every frame between a panic and its recovery boundary, running each frame's pending defers and automatic destructors in reverse registration order.
_Avoid_: Stack cleanup

**Recovery boundary**:
A worker boundary or spawned thread entry where unwinding stops and the panic becomes an error value.
_Avoid_: Catch, recover point, try block

**Worker**:
A function run under a recovery boundary, in the same thread as the code that started it.
_Avoid_: Task, job, thread

**Double panic**:
A panic that happens while unwinding is already under way. It ends the process at once.
_Avoid_: Double fault, nested panic

**Panic reporter**:
The function that tells the outside world about a panic, such as writing to stderr, showing a dialog or logging. There's one per process, and the default writes the diagnostic to stderr.
_Avoid_: Panic handler, crash reporter

**Panic site**:
The source location of the expression that panicked.
_Avoid_: Crash location
