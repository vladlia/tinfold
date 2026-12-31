# Interpreter

`tinfold run --interpret` executes checked MIR directly, without LLVM, clang or a linker. The interpreter supports floating point, threads, stack capture, cleanup, panic reports, SIMD and tensors. The [eval runner](#how-it-is-checked) compares it with compiled programs. Native build output and binary debug information remain specific to compiled programs.

The [sandbox](#6-sandbox) has its own clock, limits and grants. A library caller can run [several inputs](#several-inputs) against the same checked MIR.

## 1. Why

Measured with a Lesson solution on an Apple M-series Mac:

| | Compiled | [Compile-time evaluator](COMPTIME.md) |
| --- | --- | --- |
| Check and build | about 80 ms, of which 14 ms are Tinfold's | |
| First start of a new program | about 160 ms, because macOS scans it | |
| Check and run 6 to 10 cases | | **2 to 3 ms, 4 MB** |

The second column ran all 7 Lesson solutions with their 60 cases as compile-time constants. It also caught a wrong answer in each.

That evaluator can't become the interpreter. It rejects input and output, function values and threads by design, stops after a million instructions, and takes about 16 ns per instruction.

## 2. Shape

```text
source ─► check ─► MIR ─► interpreter
                    │
                    └─► LLVM ─► compiled program (unchanged)
```

- **Checked MIR is the source.** It already contains cleanup, `defer`, traps and source positions, so no language rule is implemented twice.
- **The interpreter reads the same MIR cells as the compiler.** It needs no second instruction stream.
- **Library code** such as `std:vec` runs in the interpreter like any other code.
- **It is part of the compiler,** in `compiler/src/interp/`, and other Tinfold programs can use it as a library.
- **Every flag also exists as a field** of the library's settings, with the same defaults and checks.

The result is that of a debug build, with overflow and bounds checks. `--release`, `--debugger`, `--no-overflow-checks`, `--prove-checks=remove`, `--prove-checks=audit`, the profilers and `--mem-hooks` can't be combined with `--interpret` (`E0901`).

## 3. Direct MIR execution

The program counter indexes the checked program’s [40-byte MIR cells](../compiler/src/mir.tin). The [loop](../compiler/src/interp/loop.tin) reads the opcode and frame offsets directly. Each frame holds the return PC, caller’s base and size, and the result offset. Arguments come from the program’s call and parameter tables.

| Field | Bytes | Meaning |
| --- | ---: | --- |
| `imm` | 8 | Literal, relative jump target or operation-specific data |
| `dst_off`, `dst_width` | 4 each | Destination byte offset and value width. A comparison uses the operand width and writes one byte. |
| `lhs_off`, `rhs_off` | 4 each | Operand byte offsets or operation-specific data |
| `callee` | 4 | Function or builtin index, numeric kind or flags |
| `args_start`, `args_len` | 4 each | Range of arguments or operation-specific metadata |
| `op`, `bin_op` | 1 each | [MIR operation](../compiler/src/mir/ops.tin) and [operator](../compiler/src/ops.tin) |

The last two bytes are padding. For example, `Binary Mul` with `callee = 2`, width 8 and offsets 0, 8 and 16 reads two `f64` values at 0 and 8 and writes their product at 16. A `BranchFalse` reads one byte at `lhs_off` and jumps to the function’s first instruction plus `imm` if that byte is zero.

- Setup caches absolute jump destinations and parsed float literals in one shared word per MIR cell. The other cells need no cached data.
- The loop handles common adjacent operations together, including a comparison and its branch, arithmetic and a copy, or a slice access and a jump. It preserves every write, step charge and jump limit. Recordings still stop separately. Successful operations can skip a following cleanup marker.
- Arithmetic uses the operand width and the processor’s floating-point operations. Allocation, I/O, synchronization and panic handling can return to the outer driver, which has access to the whole machine.
- A panic or recorded step already has its MIR position. Cleanup follows the target of the next `UnwindCheck`.
- Panic traces start at the failing instruction and follow saved call sites to the current worker or `main`. Panic reporters and `std.stack.capture` share function names and source locations. As in the [native runtime](RUNTIME.md#5-stack-traces-stdstack), panic text shows the first 16 and last 4 frames of long traces. The reporter receives up to 256 frames, retaining the last 4 on overflow. MIR retains source locations even when a native executable lacks debug information. The recursion depth at stack overflow depends on each engine’s frame sizes.

## 4. Memory

**A program's memory is a set of buffers** of 64-bit words: constants, static data, the callable objects of plain functions, one stack for each thread, and blocks for the heap and arenas. They are ordinary Tinfold buffers.

- **A pointer is a buffer number and a byte offset,** 32 bits each. So a buffer holds at most 4 GiB, and each block above 16 KiB has its own.
- **Every access is a checked index.** The interpreter needs no unsafe loads and no intrinsic for them. A wrong pointer ends the run and can't reach anything else.
- **The interpreter's own data has no buffer number:** MIR, return addresses, cleanup state, the list of an arena's blocks, and the state of channels and locks. A program holds a number for each of those, which is checked. So no write can change what runs next.
- **Values can cross a word.** A `?u32` may start at any multiple of 4, and a struct of two bytes at an odd offset. The loop handles values inside one word directly and copies split values in parts.
- **Native code** gets the real address of a range after its buffer number, offset and length are checked. A model file mapped by the tensor library is one more buffer, which can't be written.
- **A use after free** is found only for large blocks, whose buffer is emptied, and only until a new block gets the buffer's number. Numbers are reused, or a long run would need an ever larger table. Tinfold's own checks prevent the others, as in compiled programs.
- **Each thread's stack** is a buffer of its own. It starts small and grows up to the size that it has in a compiled program. A call that doesn't fit is `E0607`. Except for the main thread's, stacks count towards `--max-memory`.
- **Blocks have no header.** Up to 16 KiB, a block has a power of two as its size, and all blocks of a 64 KiB buffer have the same one. So the buffer's number gives the size. Which blocks are free or belong to an arena is the interpreter's own data.
- **`--max-memory`** limits the program's bytes in use, counted in whole blocks. A large block that a vector in an arena outgrows is freed at once, as in a [compiled program](MEMORY.md#1-the-rule-in-one-sentence), but from 16 KiB. Going over the limit gives `AllocErr`. The program's memory in use and the interpreter's own data count towards the [limit of the whole process](TINSTUDY-TINFOLD-SERVER.md#processes), if there is one.

## 5. Full parity

| Area | How |
| --- | --- |
| Arithmetic, control flow, slices, optionals, errors | One or more instructions for each MIR operation |
| Closures and function values | A function value is a function number, checked at each call |
| Panics, recovery and `Drop` | The interpreter walks its own call stack and runs the cleanup blocks in MIR |
| Heap and arenas | Its own allocator over the buffers, with the same growth and alignment rules |
| Files, network, processes, clock and environment | The runtime function that a compiled program calls, after checking each address and length |
| Threads and atomics | All on [one system thread](#threads), in turns. Another thread runs only between instructions, so every operation is atomic |
| Channels and locks | The interpreter's own, with the same behavior. Values are in the program's buffers |
| SIMD | One instruction for each vector operation, computed lane by lane |
| Tensors and LLM code | The existing native kernels, loaded as a library when a program first needs them |

`process.limit_memory` sets a separate budget for future guest allocations. Releasing storage allocated before the call gives no credit. Under this budget, unbounded arenas also use chunks, so their headers and growth count the same way as in the runtime. The interpreter's own stacks still count toward `--max-memory` as described above.

**System calls** use the functions of `std` that a compiled program would call. Each has a small adapter that copies its arguments out of the program's memory and its result back. Native pointers, such as an open directory, stay with the interpreter. The program gets a number for them.

### Threads

**One Tinfold thread runs at a time,** both in the sandbox and outside. They switch after about 10,000 [counted instructions](#counting), and when one has to wait. This makes a run repeatable, and the memory needs no locks.

- **An operation that has to wait changes nothing.** The thread does it again when its reason is gone: a thread ended, a channel has a value or room, or a lock is free.
- **If all threads wait for each other,** the program ends with `E0619`. A compiled program would never end.
- **`accept`, reads, polls, event loops and process watchers** let the other threads go on. If nobody can run, the interpreter looks again every millisecond. In the sandbox, that time counts as steps, also with a single thread, so a limit still ends the program.
- **A read waits until there is something to read,** as in a compiled program that traps Ctrl-C. Without that, a compiled program gets an error at once from a descriptor that can't be read, such as the writing end of a pipe.
- **These calls stop all threads until they are done:** waiting for a child process, connecting, and writing to a full socket or pipe. So a program that writes more to its own other thread than a socket's buffer holds never ends.
- **Only one thread at a time reports a panic.** Others that panic wait for the program's reporter.
- **Threads don't make a program faster here.** One system thread for each Tinfold thread could, but would need a table of buffers that several threads can change. Nothing needs that yet.
- **`exit` ends the current run,** not the interpreter's process. Without `--sandbox` there is only one run, so the process ends with that status. `exec` replaces the process there, and the sandbox always refuses it.

Files, arguments and environment variables don't need that intrinsic: `interp/files.tin` and `interp/environment.tin` call the same `std` functions as any program.

**What isn't identical:**

- The path of the running program, `fs.canonical_path` of an empty path, is the interpreter's. When `process.start` launches that path, the command-line interpreter replays its invocation through the source argument before passing the new guest arguments.
- The [event loop and process adapters](../compiler/src/interp/host_io.tin) use host descriptors only outside the sandbox. Granting a capability in a sandbox does not expose those raw descriptors.
- Speed and memory use.
- How deep a recursion goes before `E0607`, because frames have other sizes.
- The numbers that an address prints as, and the order in which threads run. Neither is fixed for compiled programs either.

### How it is checked

`--engine interpret` makes the [eval runner](../eval-runner/src/main.tin) run the existing cases in the interpreter, with shared expectations for program output, exit status and errors. The runner gives these comparisons a 1 GiB guest memory ceiling for programs such as multi-worker HTTP servers. Explicit `--interpret` invocations keep their own limits, including the 64 MiB default.

- **Engine-specific diagnostics** use `compile_stderr_contains=` and `interpret_stderr_contains=` for differences such as LLVM phase logs and stack traces after debug information is removed. The runner checks shared `stderr_contains=` lines and the selected engine’s lines in file order. Both engines still execute the same source.
- **`interpreter-gaps.txt`** in each suite lists the cases that don't pass yet, each with a reason. The gate fails if a listed case passes or an unlisted one fails, so the list only shrinks.
- **Cases that nothing would run are left out:** those that the compiler rejects, and those that test the build or need an option that `--interpret` doesn't accept, such as `--mem-hooks`.
- **Parity is reached** when that list only has cases about the differences above or about native output, such as debug information.
- **A new MIR operation or system call** fails to compile until the interpreter handles it, because its `match` must be complete.

## 6. Sandbox

`--sandbox` turns the interpreter into the boundary described in [Sandboxed modules](SANDBOX.md). The program can compute, print and use memory. Everything else is refused.

| | Behavior |
| --- | --- |
| **Files, network, processes, environment, native kernels** | A call panics, unless `--allow` names its [capability](SANDBOX.md#5-capabilities) |
| **Input** | Standard input, with bytes that the caller supplies. The command reads its own standard input to the end before the first read, and `poll_stdin` always says that there is some |
| **Answer** | What the program writes to descriptor 3, separate from its output. The command passes it on to its own descriptor 3 |
| **Output** | Kept in memory up to a limit, which includes the answer. The command prints it when the run ends |
| **Instructions** | `--max-steps`, counted in [MIR instructions](#counting). At the limit the program ends at once, without cleanup. Its memory is discarded |
| **Memory** | `--max-memory`, as above |
| **Clock** | Starts at a fixed time and moves with the instructions, 1 ms for every 100,000. Sleeping moves it ahead |
| **Random numbers** | From a fixed seed, so the same in each run |
| **Threads** | As [outside the sandbox](#threads) |
| **Addresses** | Always the same, because they are buffer numbers and offsets |

**Without `--allow`, the same source, input and settings always give the same run,** including one with threads. That is what makes [recorded steps](#7-recorded-steps) possible.

### Counting

The step limit, clock and thread switches count MIR instructions. The interpreter checks the total at each taken jump and call. Instructions that do nothing when they run, such as unwind checks, don't count.

**Bulk work counts too:** one step for each 8 bytes that an instruction allocates, copies or clears, if there are more than 8, and 8 for each byte of a panic report. Otherwise a short loop over large blocks would hardly come closer to the limit.

A limit or switch takes effect at a jump or call, so a run can exceed its limit by the code up to there, but always ends at the same place. So combining instructions or recording steps never changes a run, and counting costs little.

A time limit in seconds still exists as a backstop. It depends on the machine, so whoever sets it should make the step limit the one that is normally reached.

**It isn't an operating system sandbox.** A mistake in the interpreter or compiler could break it, although no learner code ever becomes machine code. A process never serves two users. The TinStudy server also [confines its workers](TINSTUDY-TINFOLD-SERVER.md#confinement).

### Several inputs

One checked program can run several times in one process, each time with its own input. **Each run starts with empty buffers** and shares the checked program and its read-only setup data. A run that reaches a limit doesn't affect the next one.

`run_batch` in `compiler/src/driver/compile.tin` does this for a library caller. It takes a `Batch` of inputs, needs the sandbox (`E0901`) and returns 0 when all of them ran. Each gives an `Outcome`:

| Field | Meaning |
| --- | --- |
| `end` | `main` returned, or the program exited, panicked, reached the step or output limit, or needs something that the interpreter lacks |
| `status` | The exit status that the command would have |
| `output`, `errors`, `answer` | What it wrote to descriptors 1 to 3. Messages of the interpreter are at the end of `errors` |
| `steps`, `memory` | Steps, and the most bytes in use at one time |
| `refused` | An allocation failed |

**Another input costs about 40 µs** for a small program on the Mac above, and 10,000 of them need 3 MB more than one. `Batch.until` is a limit for all inputs together: none starts after that time on `process.clock_us`, except the first. Compile errors go to `Batch.problems`, not to standard error.

**At its limit of 64 MiB,** a program makes the process use 70 to 98 MB, about 12 MB of which is for checking it. Many blocks of about 100 bytes need the most.

This replaces starting a process or thread for each case.

## 7. Recorded steps

With `--record=<module>`, the interpreter writes down what the program does, in the order that the [debugger](DEBUGGER.md) shows it: enter, parameters, before and after a computation, and return. It covers one file, normally the learner's. That is either an imported module, by its name, or the entry file, by its path without `.tin`.

| Setting | Meaning |
| --- | --- |
| `--from=<n>` | Skip to this step. The first is 0 |
| `--count=<n>` | Record at most this many steps. Without it, 2,000 |
| `--until=<line>,<line>` | After `--from`, skip to where one of these lines starts. That is its first step, so a recording that continues from a line doesn't stop on it again |
| `--expect=<state>` | The state that the previous block ended with |
| `--inspect=<variable>` | Skip to the same step, and show only this variable, with its type and whole value. `1:<variable>` is one of the running function number 1, where 0 is the outermost |

A step is a computation that is about to run. This is a loop round in `main`:

```text
9 20:23 +
  done = 2
10 20:9 total
  done = 2
  total = 2
  part is gone
```

And this is `--from=10 --inspect=spot`:

```text
  spot is Point
  spot = Point { x = -3, y = 0.1 }
end after 10 steps
```

- **`tinfold run` prints the steps as text,** in place of what the program prints, which becomes part of the recording. A caller of `run_batch` gets them as `Event` values in `Batch.events`, with the text of the values in `Batch.written`.
- **The whole input is read before the program starts,** because the state depends on it. From a terminal, a recording waits for the end of the input.
- **Skipping runs at nearly full speed.** Functions of the recorded file have extra instructions that report steps. While skipping, those only count.
- **What the program writes** is part of the block during which it writes it. The first block also has what came before its first step.
- **A block starts with a snapshot** of the visible variables of every running function in the file. Each step then has only its position, its result and the variables it changed, including those of waiting functions, which a callee can change through a borrow.
- **A variable is visible from its first value to the end of its scope.** It also ends when its value moves. The checker emits no move, so the recorder takes reading all of a variable that owns something as one.
- **Values are written as in the source:** `-3`, `'é'`, `b"ab"`, `Point { x = 1 }`, `[1, 2]`, `&5`, `none`, `Err(Large)`. The checker describes each type in a small table (`check/shapes`), which `interp/values` follows through the program's memory. It reads only blocks in use. A view of a freed one is `(freed)`. A value without a readable form, such as a function, has only its width.
- **A step shows about the first 120 bytes of a value,** and at most 4 levels of nesting. A change further in doesn't show. `--inspect` writes all of it, up to `--max-output` and 64 levels.
- **A result has a type** when it is a whole variable, temporary, field or element. Otherwise it is an unsigned number.
- **A block ends with a hash of the state at that step:** the source, input, number of instructions, call stack, visible variables and where the other threads are. The next request passes it on with the step number, and the interpreter computes it again when it gets there. It doesn't depend on where earlier blocks started. A mismatch is an error (`E0617`), because the steps would belong to different runs.
- **A block can end before `--count`.** In a deep recursion, each step can compare the variables of every waiting call, so a block also has a limit on those. It always ends at the same step.
- **Threads share one sequence of steps.** An event says when the steps of another thread start, and how many functions of the file it is in.
- **The exit status is 0 for a complete block.** When the program ends first, it is the program's.
- **It works only with `--sandbox` and without `--allow`,** because other runs can't be repeated. There are no environment variables for these settings, because they are about one run.

## 8. Compile-time code

Last, the interpreter replaces the [compile-time evaluator](COMPTIME.md), so there is only one. Its strict mode keeps today's rules: the same rejected operations, limits, error codes and results. The evaluator is deleted once all `comptime`, `lexemes` and `ast` evals pass with the new one.

## 9. Order of work

Each step is one or more pull requests, and works without the next ones.

1. **Prototype:** done, and it reaches the speed target. See the [results](#prototype-results).
2. **Core language, printing and the sandbox:** done.
3. **Recorded steps:** done.
4. **Threads, channels and system calls:** done.
5. **SIMD and tensors.**
6. **Compile-time code.**

The TinStudy server needs steps 1 to 3.

### Prototype results

These historical measurements used the earlier bytecode prototype on the Mac above. Every output and exit status was compared with the compiled program.

| | Result | Target |
| --- | --- | --- |
| Whole programs: recursion, sieve, sort, bits, structs, text | 1.5 to 2.5 ns per bytecode instruction | 4 ns |
| A loop round of `t = t + i % 3` | 7.5 ns | 50 ns |
| All cases of a Lesson with [`judge`](SANDBOX.md#3-named-modules), from process start to end | **4 to 5 ms** | 10 ms |
| Memory for that | 6 MB | 16 MiB |

- **The same programs take 2.5 to 6 times as long as a debug build,** without the build.
- **Running a Lesson's cases takes under 0.1 ms.** Nearly all of the rest is checking. `judge` reads the input and writes the answer without `std:fmt` and `std:io`: a `main` that imported them took 12 to 13 ms and 13 MB.
- The [mainline gap list](../evals/mainline/interpreter-gaps.txt), bootstrap and ML have no listed gaps.
- **Floats round as in a compiled program,** because the processor computes them in the same width. The compile-time evaluator still has its own software floats, which round differently.
- **Folding temporaries matters.** A constant or copy that is read once becomes an operand of the instruction that reads it. This was specific to the bytecode prototype.
- **Memory doesn't grow with the length of a run.** A loop that frees what it allocates, prints, or recovers from panics peaks at about 9 MB after 1,000 rounds and after 100,000. Nearly all of that is for checking `std:fmt` and `std:io`: the interpreter adds about 0.1 MB, and an empty program needs 2 MB.
- **Panics cost nothing until one happens.** Cleanup blocks run only when the interpreter unwinds the stack.
- **The stack starts small and grows** up to the 8 MiB of a compiled program. The report and cleanup of its own [overflow](RUNTIME.md#stacks) have another 1 MiB, which is given back when the panic is caught.
- **Counting costs nothing measurable:** the same programs take as long with it as before.
- **Recording:** skipping a million rounds of that loop takes 17 ms, and recording 50,000 steps takes 6 ms. Programs that aren't recorded are as fast as before.
- **The seed doesn't compile it.** [The compiler that the seed builds](COMPILER.md#c11-seed) has no interpreter, so `interp/` can use all of Tinfold.

## 10. Done when

- The list of gaps is as short as [section 5](#how-it-is-checked) says.
- The sandbox evals pass: infinite loops, unbounded recursion and memory, panics in cleanup, a deadlock, and each refused capability end only their own run.
- Invalid MIR operands in a test build are caught by the bounds checks, without a crash.
- Every Lesson runs twice with identical steps, also when recorded in blocks of different sizes.
- Checking and running all cases of a Lesson takes at most 10 ms on the Mac above, with at most 16 MiB.
- A loop round of `t = t + i % 3` takes at most 50 ns. Today's evaluator needs 190 ns.
- Compiled programs don't change: the LLVM IR stays the same.

## 11. Risks

| Risk | Response |
| --- | --- |
| Compiled and interpreted programs behave differently | The existing evals run in both |
| The gate becomes slower | Interpreted cases need no `clang`. They run beside the compiled ones, which take longer |

**Left for later:** native code at run time, debugging programs outside the sandbox.
