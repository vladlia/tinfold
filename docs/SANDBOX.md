# Sandboxed modules

**Status:** agreed design. `--sandbox` exists, with refused calls, limits, the clock and named modules. So do whitelists, `--allow` and recorded steps. Looking into one whole value doesn't yet.

A program can run a module it doesn't fully trust. The module gets no access to files, the network or other system resources unless it is granted, and its memory, time and output are limited. The [interpreter](INTERPRETER.md) enforces this: sandboxed code never becomes machine code. [TinStudy](TINSTUDY-TINFOLD-SERVER.md) is the first user.

An earlier version of this design sandboxed compiled programs, with loop checks, a watchdog and memory accounts. The interpreter can stop any program at any instruction and discard its memory, so none of that is needed. Compiled programs have no sandbox.

Syntax, flag and function names marked *placeholder* can still change. The behavior can't without a new decision.

## 1. What it protects against

The sandbox contains mistakes: infinite loops, runaway memory use, panics, and accidental use of system resources. It is a second layer of defense against hostile code.

**It doesn't replace an operating system sandbox.** A bug in the compiler or interpreter could defeat every check in this document. A public server also [confines each worker](TINSTUDY-SERVER.md#the-sandbox), and a process never serves two users.

The language already provides much of the boundary:

- There are no mutable globals, so modules can't share state through them.
- Only `std` can call system intrinsics (`E0442`).
- Compile-time evaluation has budgets and rejects disallowed operations (`E0703`, `E0704`).

## 2. Layers

| Layer | When | What it does |
| --- | --- | --- |
| [Module whitelist](#4-imports) | While checking | Limits which code the module can import and the editor can show |
| [Capabilities](#5-capabilities) | While running | Limits what the program can do |
| [Limits](#6-limits) | While running | Bounds instructions, memory and output |
| Process | Always | One [worker process](TINSTUDY-TINFOLD-SERVER.md#threads-and-processes) for each request, with a fixed lifetime |

## 3. Named modules

The command says which file provides a module:

```sh
tinfold run --interpret --sandbox --module solution=/tmp/x/solution.tin main.tin
```

- **The name is a canonical bare path** without `:`, `.tin`, `,` or `=`, such as `solution` or `parts/scale`. It takes priority over a file of the program, and its messages show `solution.tin`, never the real path. A link to that file leads to the named module too.
- **Any program module can import it** subject to its import list. Its own imports resolve from the program roots.
- **An error before the program is checked:** a name that isn't a plain path or a missing value (`E0919`), a name that is given twice or belongs to the main file (`E0920`), and a path that isn't a file (`E0902`). A file without read permission is an error at the import, like any other module (`E0307`).
- **`--module` can be repeated** and works for `run`, `check` and `build`, with or without the sandbox. The compiler library takes the same modules in `ImportOptions` (`compiler/src/driver/named_modules.tin`), with the same validation. There, a file can also be only in memory: `ImportOptions.overlay` has its path and text.
- **`ImportOptions.hides_program`** keeps the main file and its own modules out of messages: they show only places in named modules and the library. `entry_name` is what messages call the main file.

A checked-in harness can then import a file that it doesn't know in advance, without changing it:

```tin
import judge "tinstudy/judge"
import signature "signature"
import solution "solution"

fun main() { judge.run[signature.Input, signature.Output](solution.solution); }
```

- **`judge`** is an ordinary generic library, in `tools/tinstudy/server/harness`. It chooses how to read the input and write the answer from the function's argument and result types: unsigned integers and `&Slice[u8]` in, unsigned integers and `VecBuffer[u8]` out, also when the function can fail. **The `signature` module has the types that the Lesson asks for,** so a function with other types is an error while checking, even if `judge` could call it. The answer goes to an output of its own, descriptor 3, so it can't be mixed up with what the solution prints. `judge.run_in_place` covers functions that edit their input and has its own small `main` file.
- **The solution is its own module** and is compiled unchanged, so diagnostics and debugger positions need no adjustment.
- **The function is always `pub fun solution`.** Another module calls it, so it follows the normal visibility rule (`E0407`).

Import paths can't be computed by `comptime`, because imports load before type checking and `comptime` runs after it.

## 4. Imports

An import list says what a module can import. Everything else is an error at the import (`E0326`), including the program's own files:

```sh
tinfold run --interpret --sandbox --module solution=/tmp/x/solution.tin --imports solution=std:vec,std:num main.tin
```

- **The list belongs to one module:** a `--module` or the entry file. Modules without a list, such as the harness, can import anything. `--imports solution=` allows nothing.
- **Use canonical names.** The target before `=` must be a bare program path. List bare paths for program modules and `namespace:path` for libraries. For example, `solution=image/png,image:png` admits two distinct modules. Omit `.tin`, repeated slashes and `.` segments. A name cannot contain `,` or `=`. The old `lib:` prefix is invalid.
- **The compiler normalizes each source import before checking the list.** Both `import "std:./vec.tin"` and `@import("std:vec")` require `std:vec`. The bare path `std/vec` only admits a program module. A refused request never reaches the resolution cache or filesystem.
- **Dependencies stay private.** Listed modules can use their own dependencies, but the sandboxed module can't import those unless they are listed too. A full name such as `std.stream.write` needs a direct import, so it isn't a way around the list.
- **Imports that the compiler adds** (the core modules, and `data:flow` for a `flow`) need no entry.
- **The error is the same whether or not the module exists,** because the list is checked first.
- **A list that could be ignored stops the compile:** a missing `=` or a name in another form (`E0921`), a module that is neither the entry file nor a `--module` (`E0922`), and a second list for a module (`E0923`).

The flag works for `run`, `check` and `build`, with or without the sandbox. The compiler library takes the same lists in `ImportOptions.rules`, with the same validation.

The language server takes them in [`initializationOptions.imports`](LSP.md#initializationoptions). Completion offers only listed modules, and an unlisted import shows `E0326`. Go to definition and source lookup return nothing for a name from another module, and references leave those files out. A rename that would need to edit one is refused. Hover still shows its name and signature, because diagnostics need them, but not its documentation.

## 5. Capabilities

| Capability | Covers |
| --- | --- |
| `fs` | Files and directories |
| `net` | Sockets |
| `process` | The process number, starting processes and signals. `exec` is always refused. Asking whether Ctrl-C was pressed needs nothing. After a program that traps Ctrl-C, the calling process still has the handler, but not the signal |
| `env` | Arguments and environment variables |
| `native` | Native kernels, such as tensors |

- **A sandboxed program has none of them** unless the caller grants them with `--allow` or the library's setting, as a list: `--allow=fs,env`. A program can't grant itself anything, and the grant covers the whole program.
- **There is no environment variable for it,** unlike the limits, so that nothing in the caller's surroundings can open the sandbox. An unknown name is an error (`E0924`), and so is `--allow` without `--sandbox`.
- **The interpreter checks them at each call,** wherever the call comes from: a helper, a function value or library code. A missing one is a panic that names it.
- **`capability` in `compiler/src/tables/capabilities.tin`** names the capability of each system intrinsic. One that isn't listed counts as `native`, so a new intrinsic is refused until someone decides about it.
- **Printing, the clock, random numbers, threads and `exit` need none,** because the sandbox provides its own. `exit` ends only the current run.
- **A run with any capability can't be recorded,** because files or the network could change before it runs again.

**What works when it is allowed:** everything except `native`. The interpreter doesn't have the [kernels](INTERPRETER.md#9-order-of-work) yet, so a program that is allowed those ends with a message that says what is missing.

**`fs` opens all of the caller's files,** with the caller's rights. Allow it only for code that you would also run without the sandbox:

- On Linux, `/proc` alone gives access to the caller's environment and memory.
- A read from a pipe or device can wait forever, and the step limit doesn't end it.
- What a program writes to files doesn't count towards the output limit.

**A program only gets numbers for files that it opened itself,** from 4 on. It can't use a descriptor of the caller or of another run, and what a run leaves open is closed when it ends. A directory from `fs.temp_dir` stays until the caller's process ends.

**`env` gives a program the caller's variables,** and the arguments after its path on the command line. Runs with [several inputs](INTERPRETER.md#several-inputs) get no arguments, because those are the caller's own.

The whitelist normally reports the problem earlier: a Lesson that doesn't list `std:fs` gets an error at the import.

## 6. Limits

| Limit | At the limit |
| --- | --- |
| **Instructions** | The run ends at once |
| **Memory** | The allocation returns `AllocErr`, and the result says that the limit was hit |
| **Output** | The run ends |
| **Stack** | A panic, as usual (`E0607`) |

**Nothing in the program can catch the end of a run,** and no `defer` or destructor runs. Its memory is discarded as a whole, so nothing can leak into the next run. Limits can be set in code, with flags or through environment variables, and invalid values are rejected the same way in all three. A value set in code wins, then the flag.

| Flag | Variable | Default in the sandbox |
| --- | --- | --- |
| `--max-steps` | `TINFOLD_MAX_STEPS` | 1,000,000,000 |
| `--max-memory` | `TINFOLD_MAX_MEMORY` | 64 MiB |
| `--max-output` | `TINFOLD_MAX_OUTPUT` | 1 MiB, for standard output, standard error and the answer together |

A limit flag without `--interpret` is an error, and a compiled program ignores the variables. They also work with `--interpret` alone. Then only memory has a default, the same 64 MiB.

Each case of a Lesson is its own [run](INTERPRETER.md#several-inputs).

## 7. Repeatable runs

The debugger reruns programs instead of keeping them alive, so the same source, input and step number must give the same state. The sandbox therefore supplies everything that can vary:

| Source | In the sandbox |
| --- | --- |
| Time | A clock that starts at a fixed time and moves with the instructions. The time of day starts in 1970 |
| Random numbers | A generator with a fixed seed for each run |
| Threads | One runs at a time, and they switch after a fixed number of [counted instructions](INTERPRETER.md#counting) |
| Memory limit | Counts [blocks](INTERPRETER.md#4-memory), whose size depends only on the request |
| Addresses | Recorded as offsets |

Run and Debug use the same settings, so a case that fails in one fails the same way in the other. A program can't measure real speed in the sandbox.

## 8. Recorded debugging

No process stays alive between debugger steps.

1. **Record.** The interpreter runs one case, [writes down each step](INTERPRETER.md#7-recorded-steps) and stops at a step limit.
2. **Step.** The app moves through that block in both directions by itself.
3. **Continue.** Before the learner reaches the end, the server reruns the program to that point at full speed and records the next block.

The [server plan](TINSTUDY-TINFOLD-SERVER.md#debugger) has the block sizes, breakpoints and requests. While blocks double, all reruns together cost a small multiple of the longest one. Once a block has its maximum size, each further one costs a rerun of everything before it.

## 9. Order of work

1. **Named modules:** `--module` and the `judge` library. Done. The TinStudy server is the first to use `judge`, and its Lessons say `pub fun solution`.
2. **Whitelists** for the checker and the editor. Done: `--imports` and the language server's `imports`. The Tinfold server is the first to use them, with one list for every Lesson item.
3. **Capabilities, limits and repeatable runs,** with step 2 of the [interpreter](INTERPRETER.md#9-order-of-work). Done, except for native kernels.
4. **Recorded debugging,** with its step 3. Done: `--record` and `--inspect`.

All checks live in the Tinfold compiler, not the seed. Each needs positive, negative and exact-message evals in `evals/mainline/`, and new diagnostics need codes in the [catalog](DIAGNOSTICS.md).

### Done when

- A solution can't import an unlisted module, and can't reach a resource it wasn't granted, directly, through a helper or through a function value.
- An infinite loop, unbounded recursion, unbounded allocation, a panic, a double panic and a loop in a `defer` each fail one case, and the cases after it still run.
- Every Lesson recorded twice gives identical steps.

## 10. Left for later

- **An error while checking** for a function that needs a missing capability, with the path of calls that leads to it.
- **Different capabilities for each module** of a program.
- Splitting `fs` into reading and writing.
