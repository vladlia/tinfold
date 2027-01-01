# Direct eval triggers and the compiler dependency index

Local implementation pending shadow validation · base `6e9c1b4` · scope is standalone and background verification on native macOS ARM64 and Docker Linux x64.

## Decision

A module owns its promises. A change to C runs the evals for C, cases that directly import C, and checks explicitly watching C. Stop there. If A imports B and B imports C, an eval importing only A stays out. Running a check never triggers another check. There are no recursive fingerprints, inferred downstream rebuilds, function-level impact estimates or persistent build products.

Compute the plan before compiling, starting a container or copying a checkout. With no work, publish a successful selection with zero jobs and explain why. With work, build the minimum required tools once in private scratch and destroy that scratch. The verifier retains a small record of hashes and version tags plus one compressed dependency index per distinct set of bindings. Existing Git objects supply the module hashes for free.

This is a change in verification policy. A green selection means the declared obligations passed on the selected tree. A full pass means every applicable check passed. Display the distinction on GitHub. Preserve the quick merge gate, normal developer commands and user-requested build outputs. No use of a developer's cache or an installed Tinfold binary as a hidden shortcut.

## Local native feedback

Run `scripts/local-evals.py` in a Git checkout on macOS arm64 or Linux x64. It compares staged, unstaged and nonignored untracked edits with `HEAD`. Use `--base origin/main` to include branch changes, `--plan` to list cases without building, or `--jobs 4` to limit build and runner parallelism.

The command uses the conservative two-tree selector. It can include inactive conditional imports. For likely source changes the C seed builds alongside selection. If cases match, the seed builds a stage 0 compiler, which builds the shared eval runner and compiles the selected programs in both debug and release modes. Both modes use the same compiler. Cases importing compiler modules justify the seed’s usual optimization pass. Other selections use `-O0` for fast startup. Each case has the same five-minute timeout as direct verification. All build outputs live in temporary scratch and are discarded on exit.

For small selections that import compiler modules, the local command runs debug and release concurrently with separate scratch directories. At least four jobs are needed. If other cases are selected, one worker handles them. Debug gets a third of the remaining jobs, rounded down, and release gets the rest. Larger selections with more cases than jobs retain normal suite batching.

Compatible cases such as `record_blocks` and `record_sites` share one build per mode. The runner can spend their reserved slots on compiling the shared program before it launches each case in its own process. Each case still has its own assertions, diagnostics, exit check and result record.

This is a development check. Stage 0 lacks the interpreter and some self-hosted features. Interpreter-specific fixtures can therefore fail locally. The command reports deferred jobs and leaves interpreter passes, LLD, fixed-point comparisons and verification records to the verifier. A zero-case result only describes the native selection. For example, a documentation change can still require a reference check. Use `python3 -B scripts/test_direct.py LocalEvals` for the local selection tests.

## Why change

On the reference Mac the shared store measured 3.7 GiB and the Docker cache volume 17 GiB after the December 31 runs. The Mac eval store held about 6.4 MiB of pass lists beside 1,268 MiB of grouped programs. Compiler and tool LLVM IR consumed another 1,166 MiB. A size cap alone keeps the cost of producing, transferring and validating these files.

[Run 53034414166](https://github.com/vladlia/home/actions/runs/53034414166) spent 274 s in macOS self-host verification, then about 38 s on the language server. The Linux self-host check took 1,474 s, including 744 s release and 501 s interpreter evals. Both eval suites passed. The subsequent Linux object-cache contract failed independently. A successful eval list alone cannot represent verification.

Today [selfhost](../scripts/selfhost.sh) builds before selection and restores per-suite, per-mode results. [reuse.tin](../tools/runner/reuse.tin) hashes the compiler, runner, runtime and reachable imports. [Docker](../scripts/docker-linux-x64.sh) preserves both a shared volume and the work volume's build tree. Disabling just one cache misses the others.

The private home repo's `tinfold/scripts/verify_main.py` invokes both full gates. Its manual `verify.py` and `gate_plan.py` already select some jobs but traverse dependencies and still reference old `lib/std` and `lib/runtime` paths. Keep the new policy and fixtures in this repo, with one thin orchestration change in home.

## What triggers a check

A module is a repository-relative source path with its extension. Identify a case by suite and relative expectation path. Identify standalone jobs by stable names from a closed registry. Evaluate these rules on **both trees** and take the union of surviving checks.

| Changed input | Selected work |
| --- | --- |
| Case source or expectation | That case, including every expectation sharing the source via `file=` |
| Direct import of the case entry | That case, once even if it matches several rules |
| Explicit owner or watch | The named cases or standalone jobs |
| Added, deleted, renamed or shadowed input | Cases matching either resolution, and a coverage check for additions and removals |
| Changed suite eligibility, roots or manifest | Recompute placement and direct bindings. Select cases with changed bindings, applicability or invocation |
| Only classified prose | No compiler or container. Executable documentation and generated reference inputs have their own jobs |
| Local eval command or top-level Python test module under `scripts/test_*.py` | Planner and local-command tests. A planner-only job needs no compiler build |
| `scripts/direct_jobs.py` | Planner tests and the shared runner checks |
| New Python or shell script under `scripts/` without a check | Stop planning and name the script so its author can register a check in `evals/owners.tsv` |
| Unknown classification, unsupported resolution or lost baseline | Explain the cause and run the smallest provably complete suite, otherwise a full verification |

Both the dependency index and two-tree replay use the same script rules. The verifier prints the reason for each full run. Selection, baseline and dependency collection changes still require a full pass. If a job change alters what counts as verified, bump `SCHEMA` in `scripts/direct_verify.py` to invalidate earlier records.

Put new shared runner checks in `RunnerChecks` in [shared_runner.py](../benchmarks/incremental/shared_runner.py). The verifier runs that class as a unit. Run all planner and local tests with `python3 -B -m unittest discover -s scripts -p 'test_*.py'`.

Content changes to helpers imported by a directly imported module stop at that helper's own checks. Compiler, runner and runtime sources follow the same ownership rule. Do not inject the compiler binary digest or all implicit standard imports into every trigger. Give implicit behavior, import resolution, diagnostics, bootstrap, fixed-point comparisons and platform integration dedicated checks.

A compiler source edit can require a fixed-point job under the compiler's standing contract without automatically selecting every eval. Unchanged dependencies still participate in compiling a selected program from source.

### Authoring

Keep the common case free of annotations. Direct imports come from the actual entry, including `file=`. Use repeatable, single-path metadata in [expectations](../tools/runner/expect.tin). Example for [record_blocks](../evals/mainline/interpreter/record_blocks.tin), which opens a second program by name.

```text
watch=evals/mainline/support/record_program.tin
```

Keep `watch=` beside the case as the only new expectation key. It adds a trigger for an input invisible to imports and leaves guest arguments alone. Use one reviewed ownership table for all suites and standalone jobs, e.g. `evals/owners.tsv`. Each row contains a literal path, a role (owner or job input) and one or more tab-separated IDs. Identity comes from the expectation path even for a shared `file=`. Example rows follow.

```text
compiler/src/interp/recording.tin	owner	evals/mainline/interpreter/record_blocks.expect
compiler/src/tables/native_probe.tin	owner	job:linux_object_cache
docker/linux-x64-clang.sh	input	job:linux_object_cache
```

An owner declares whose contract is tested and implies a trigger. Map black-box diagnostic, negative and compiler behavior cases explicitly. A direct consumer alone does not satisfy ownership. Allow multiple owners only for an explicitly shared contract. Validate against positive, negative and exact diagnostic requirements in project rules.

The executor recognizes only built-in job IDs. For example, the Linux program-cache test owns the driver-probe contract in `compiler/src/tables/native_probe.tin` and watches `docker/linux-x64-clang.sh` and `scripts/object-cache.py`. A grouped memory-hook regression belongs in the runner's own tests with a two-entry dispatcher and exact allocation IDs. Avoid relying on broad incidental fixture coverage.

Use path keys rooted at the repo. Reject absolute paths, backslashes, empty components, traversal, symlinks escaping the tree, missing files, malformed IDs and conflicting declarations. No globs, recursive directory expansion, shell commands or negative watches. Only checked-in source inputs qualify. Resolve aliases before deduplication. A standalone job also tracks its own test source.

Changes to mappings run newly assigned and formerly assigned surviving cases. Treat deletion of an owner, case or watch as a reviewed coverage delta.

Every changed production module requires an owner even when it has no imports. Lint all modules before migration and all changed or newly uncovered modules thereafter. A missing required owner fails with the path and suggested declaration, before any fallback. Full verification cannot repair missing ownership. A removed module must also retire its mapping. Run its surviving former owners. Cases and support inputs are tracked as test inputs, with explicit watches for hidden reads.

Handle corpus checks as built-in obligations. Format and lint changed sources. Map changed library roots to their library checks, catalog and diagnostic edits to coverage, and reference inputs to langref. Run an indivisible check once even if many files trigger it.

The fixed-point job has explicit compiler and seed input classifications, including stage3 for compiler edits. Do not run [needs-stage3.py](../scripts/needs-stage3.py)'s recursive closure as the direct selector. Report high fan-out at plan time. For instance, 1,217 eval source files directly import `std:io` at the base. These triggers are intentional. Remove unnecessary imports instead of capping results.

### Direct binding and fixture semantics

The freshly built compiler emits active explicit imports after parsing the entry and before adding implicit modules. It uses the compiler’s module roots, namespace authorization and lookup rules. The worker never loads a destination module for indexing. An ordinary `import _ "std:io"` creates an edge just like a named import. A module in an inactive feature branch creates none.

[The batch worker](../compiler/src/driver/batch_check.tin) reserves requests beginning with `NUL deps NUL` followed by the entry path. A successful payload starts with `TFD1` and contains NUL-terminated fields. An import has tag `I`, its spelling and its physical destination, empty when unresolved. A feature has tag `0` or `1` and the queried name. Ordinary check frames retain their diagnostic format. The collector converts absolute paths to repository paths before returning data to the host.

The [collector](../scripts/direct_collect.py) groups requests by suite, home and import settings. The index records true and false feature answers. Editing `compiler/src/tables.tin` schedules a new query pass over affected entries after bootstrapping. Changed answers add those cases and comparison peers to the required modes. A rejected syntax or manifest fixture may have no report. Use the conservative token scanner and explicit watches for that fixture. A missing report on a successful fixture fails collection.

The [reverse index](../scripts/direct_index.py) assigns each expectation an ordinal, stores the ordinary adjacent source implicitly and maps other paths to ordinal lists. It includes watches, shared files, comparison peers, mode eligibility and missing candidates. A module edit reads its rows directly. An entry or expectation edit refreshes its bindings in scratch. Structural changes such as additions, deletions, renames, symlink moves, ownership or manifest edits use the conservative two-tree planner and rebuild the index when checks run. Explicit `--base` replays use the same conservative planner without publishing state.

Parse expectations with the runner's line and heredoc rules. A `watch=` inside expected stdout is data. Add shared conformance fixtures for the host planner and the Tinfold parser.

When either side of a `same_as` comparison changes, select the referring case. [runner.tin](../tools/runner/runner.tin) already invokes the other side. Only select that case separately for its own triggers. Validate fixtures, capability skips, interpreter gaps and mode applicability before execution. Schedule selected cases in every applicable existing mode and target. A skipped case never discharges an obligation on a different target. Respect isolation and grouping. Never pad a small group with unrelated cases. Preserve execution of all selected runtime tests.

Mirror [engine](../tools/runner/engine.tin) applicability and [suite](../tools/runner/suite.tin) gap rules before launch. Omit empty interpreter invocations, which currently exit 2. Verify host decisions against runner conformance tests. Use `--only` for small exact lists and an equivalent list-file input for large lists.

Use `--observations` to account for IDs and platform skips. Fail on missing, duplicated or unexpected IDs. Take the verdict from the runner exit status. Its raw observation writer can label an expected interpreter gap as a failure or an expected signal as a signal. Cover both with tests.

## One contract for both platforms

Expose a single repo-local host planner and executor. Proposed entry points are `python3 scripts/verify-direct.py plan|run --target macos-arm64|linux-x64|both`, with an optional pinned commit and `--full`. Default to both on this Mac. Provide the same options through the Python API. Plan is read-only. Run requires a committed clean tree or an explicit immutable revision. Never silently omit local edits.

Standalone runs and the private Actions controller invoke the same implementation. Isolate trusted main state from local experiments. Keep target records and locks scoped to the caller's state namespace.

| Contract | Native macOS | Docker Linux x64 |
| --- | --- | --- |
| Plan inputs | Git trees, host toolchain and SDK identity, capabilities | Same Git trees, pinned image identity, wrapper and capability configuration |
| Execution | Fresh source tree in a job temp directory on the Mac | Same tracked snapshot in an anonymous work volume at `/work/tinfold` under the image's unprivileged user |
| Checks | Applicable suites and modes, native self-host, language-server functions and completion audit when selected | Same selection semantics, plus applicable ELF, object-cache, Linux language-server and LLD debug/release checks |
| Retained output | Mac hash record | Linux hash record on the orchestrating host, zero state in the container |

Compute both plans on the host. Keep paths portable and suite-relative in the plan. Never resolve Linux imports using host filesystem case folding or host SDK paths. Require matching snapshot content, case and executable modes. Reject case collisions and unsafe links.

Include the image's platform-specific ID and effective emulation and tool settings in Linux identity. A local image inspection can require Docker's daemon. No container is started for an empty plan with known identity. An absent or changed image requires qualification on Linux. A missing required engine fails that target. Do not substitute the host. Revalidate detected capabilities in the job before accepting results.

Supply one externally provisioned immutable Linux toolchain image, pinned by digest like the Mac SDK. It contains no project build outputs. The verifier must never build or tag images, write Docker build cache or retain image variants. Changes to image inputs require provisioning a matching image with recorded input identity before qualification. The current Dockerfile-only tag misses wrapper changes.

Use a versioned request with tree, target, policy digest and a sorted list of job, suite, mode and exact case IDs. Issue the same request locally or through a read-only input mount to the Linux entry point. Both return matching identity and exact completed, skipped and failed IDs before scratch removal.

Run the normal [Linux qualification](../scripts/qualify-linux-x64.sh) extras as first-class jobs. A selected invocation of selfhost alone would omit them. Never restore the LLD or LSP caches. Preserve the existing target-neutral LLVM IR comparisons whenever required, using same-job data or comparing digests across targets.

A single-target run commits only that target's successful record. In a combined invocation publish the requested records together only after both plans succeed. An unchanged target may have an empty plan. A missing Linux baseline cannot borrow Mac evidence. Serialize through the existing single verifier. Keep host scheduling independent of which platform has work. Preserve the Actions cancellation protocol and replace its SHA-only shortcut with planner-aware validation so changing the image at the same commit is observed.

## State and algorithm

### Why Git hashes

Git already stores the path, mode and content digest of each committed module. Saving the tree ID lets the planner compare two snapshots without copying a file index or hashing 4,295 Tinfold sources again. The root ID is a bookmark, never an eval key. Blob identity detects byte changes even with identical timestamps. Rewriting a file to its original bytes costs nothing. Compare paths as well, since a move can change lookup with identical bytes. An import of B keeps the same trigger when only C changes inside B’s dependency graph.

Store the matching commit ID as a fetch hint for shallow clones. Fetch that commit once if needed and verify its tree before using it. A bare tree ID may be unavailable from the remote. Git is an input store, not a dependency of the guest program. The host resolves everything for a Docker snapshot with no `.git`. Uncommitted work remains in the developer fast loop.

### Publication protocol

Use one small, atomically replaced record under the verifier state directory, outside the checkout. One entry per target contains the last verified tree ID, object format, policy version and platform fingerprint. Include immutable image or host toolchain identity, SDK, target capabilities and relevant options. Keep the last full verification tree distinct. Checksum and validate the record. Store no sources, per-run history, dependency closures, binaries, objects, generated runners, LLVM IR, debug bundles or archives there.

1. Pin the candidate commit and resolve its Git tree. Serialize with the existing verifier lock. Use a full checkout or fetch the previous tree when available. If unavailable, forget incremental state for that target. Never infer success from the previous commit or from a failed or superseded job.
2. Compare tree IDs, then use a single raw, NUL-delimited Git tree diff with rename detection disabled. Git blob IDs are the module content hashes. Include path and mode changes. A rename is a removal and addition. Ignore timestamps. Use the union of changes since the recorded tree, even across skipped commits. An exact revert creates no work if the effective tree matches.
3. Classify the delta and consult the target’s index. The small record stores the SHA-256 of the compressed bytes. Identical indexes share a file. Write updated files before replacing the record and prune unreferenced versions under the lock. A missing or damaged index forces qualification. Never persist a plan or raw reports.
4. Validate ownership and run the selected jobs. Require exact case and mode accounting, exit status, completion reports and fixed-point evidence where required. Empty plans need a positive classification. Invalid declarations fail. Environment drift, schema changes, untrusted planning inputs or damaged state force a clean baseline. Changes to the selection engine itself require its tests and a full baseline.
5. On success verify the candidate, environment and cancellation state again. Write a temporary record, sync and atomically rename under the lock. Publish only after all required targets and cleanup succeed. Failure, timeout, missing evidence or cancellation leaves the old baseline intact. Reject an older late completion. Distinguish selected provenance from full gate provenance. Keep explicit full and fresh invocations available.

An unchanged tree needs only a small record. The source repository already contains the old and new path-to-blob mappings. If fetching history proves too expensive, evaluate one bounded snapshot of path IDs and hashes against this design before adding another storage format.

## Running without stored builds

Use a disposable tree at the pinned revision for each nonempty platform plan. Put all outputs, temp directories, tool homes, test caches and linker work under that job. For Docker create a disposable work volume or container filesystem, with no persistent build mount or shared cache. Remove it on success, failure and signals. Sweep only abandoned verifier-owned scratch under the lock at startup after crashes. Audit native tools for writes outside scratch. Never upload generated artifacts or restore old build directories. Keep ordinary CI logs and small timing summaries.

Bypass compiler reuse for verification with `--cache-mode=off`, disable shared cache and eval reuse, and enforce the same semantics in programmatic settings. A test explicitly exercising cache behavior may create a private throwaway cache entirely within its own run. Assert it is gone afterward. Necessary intermediates live only until their last consumer finishes. Full verification still compares the actual generated IR before cleanup.

Add a repo-local execution path. The current `--selected` rejects `--fresh` and invokes `scripts/run-selected.py`, available only in the private home repo here. Docker cannot forward this as a gate option. Factor shared build steps, then dispatch explicit jobs through the new request inside each scratch tree.

Move the selection branch ahead of [the seed chain](../scripts/selfhost.sh). Pure scripts run directly. A seed-only job builds just the C seed. For a native case build the seed, required compiler stages and eval runner once per platform, then pass the exact plan via a file or stdin.

Preserve debug and release compiler semantics and interpreter checks. Keep the stage1/release2 and applicable stage3 comparisons as independent obligations. Avoid a second build for tool tests. Batch compatible cases and use bounded workers. Share no output across machines or runs.

The speed limit is real. Even one native case pays for bootstrapping from source. A prebuilt compiler, warm daemon or persistent Docker build tree would violate this design. Measure startup separately. If it dominates, optimize the stage construction or the seed path while preserving the compiler under test. Never report a planning time as end-to-end latency.

## Rollout and evidence

1. Add the read-only planner, metadata and ownership lint. Inventory every module, direct trigger, watch and uncovered contract. Keep current verification authoritative during this migration. Start with a review of the failures in [PR 15](https://github.com/vladlia/tinfold/pull/15) and [PR 16](https://github.com/vladlia/tinfold/pull/16). Require focused owners that reproduce each failure.
2. Print the proposed plan alongside existing runs. Compare selected failures to observed failures. For a missed defect, give the responsible module a minimal reproducer or declare a specific integration watch. Never expand the import graph automatically. Replay additions, deletions, reverts, concurrent updates, corrupt records, toolchain changes, hidden file reads and cancellations.
3. Exercise scratch-only execution on both platforms. Measure empty, prose, one expectation, one leaf, a shared module, compiler, runtime and forced full edits. Record median and p95 wall time, planning time, bootstrap time, cases selected and executed, peak RSS, peak scratch and retained bytes. Compare identical revisions on the same idle host. Keep raw samples out of Git.
4. Switch the existing single post-merge workflow once ownership is complete and differential selection tests pass. Never run overlapping full verifiers. Retire verifier artifact publishing, mounts and restores. Inventory old shared directories and volumes separately. Removal needs an explicit cleanup operation scoped to verifier-owned data. The spec authorizes no deletion.

Proposed targets on this checkout are under 100 ms p95 for an unchanged local plan, under 500 ms p95 for a one-module local plan, at most 4 KiB of baseline hashes per platform plus the compressed dependency index and zero retained build bytes. Count external workflow scheduling separately. A change to C in an A → B → C fixture must select exactly C's owned tests, direct importers and explicit watchers, with zero transitive-only cases. A one-case edit must schedule no unrelated cases. Publish actual end-to-end results before setting latency commitments.

Require identical normalized selection on both backends for portable fixtures. Test Mac-only and Linux-only changes, Linux image drift with a warm Mac baseline, independent standalone baselines, one missing platform, a killed container, an interrupted native command, and failure after the first target succeeds. Inspect the host build directories, Docker mounts, volume list and state records before and after every test, including a forced full pass. No verifier-produced artifacts may survive either path.

## Measurements

The initial snapshot with 3,339 expectations produced byte-identical 39,944-byte indexes on macOS arm64 and Docker Linux x64. Tracking the runner’s fixture-specific standard library overlays increased the Mac index to 40,104 bytes. Ten cases recorded 15 feature answers. 157 expected failures required conservative fallback. Generating all reports with the compiler already built took 2.70 s on Mac and 2.13 s on Linux in one targeted run each.

Warm planning includes baseline and index validation, Git comparison, ownership and selection. Each cell gives median / p95 milliseconds over 31 runs in disposable repositories. Platform probes, Python startup, compilation and test execution are excluded. The Linux column measures the planner inside the x64 container. The normal controller plans both targets on Mac.

| Edit | macOS arm64 | Docker Linux x64 |
| --- | ---: | ---: |
| Unchanged | 7.6 / 8.4 | 24.9 / 25.6 |
| Geometry module | 22.5 / 23.3 | 82.1 / 82.3 |
| Conditional import eval | 22.9 / 25.0 | 83.0 / 84.5 |
| Its expectation | 29.7 / 30.5 | 109.6 / 112.1 |
| Shared I/O module | 25.3 / 26.4 | 86.7 / 89.1 |
| Feature table, before query recheck | 22.9 / 23.9 | 82.2 / 84.5 |

The conservative two-tree scan for the geometry edit took median 525 ms on Mac and 626 ms inside Docker over five runs. Planning that edit for both targets with live SDK and Docker probes took 110 ms median and 114 ms p95 on Mac over 11 runs.

A separate edit changed the bootstrap fixture’s feature condition so it loaded the opposite backend. Only that eval ran, in debug, release and interpreter modes. Including fresh tool builds, the Mac took 31 s and Linux took 41 s. Both updated one case. Editing the inactive backend then selected zero cases, and editing the active backend selected one. The combined state held one 39,943-byte index, a 695-byte record and an empty lock.

## Limits and decisions

Module ownership makes omissions visible. It cannot prove a suite is comprehensive. An unrecorded cross-module behavior can escape a selected pass. Keep direct triggers as the policy and require focused contract tests for discovered holes. Decide whether to retain a scheduled full audit in addition to explicit full checks, and whether to widen the proposed compiler and seed fixed-point triggers. These are owner decisions before enabling the policy. No trigger proposal changes the current full verifier until that decision.
