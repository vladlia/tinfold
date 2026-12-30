# Local language comparisons

Run Tinfold, Rust and Zig on all 18 problems and 37 inputs listed in the
[Rust vs Zig comparison](https://programming-language-benchmarks.vercel.app/rust-vs-zig).
Each language implements one local version per problem. Compare results within
a run. Upstream includes other algorithms, parallel variants, output formats
and toolchains.

## Run from the repository root

```sh
# Build selected release programs and check every workload at small sizes
python3 benchmarks/plb/run.py --preset smoke --runs 1

# Reuse those binaries for the smaller site inputs or the full input list
python3 benchmarks/plb/run.py --reuse-build
python3 benchmarks/plb/run.py --reuse-build --preset full --runs 5 --json build/plb/full.json

# Rebuild just the selected programs
python3 benchmarks/plb/run.py --case spectral-norm nsieve --langs tinfold rust

# Check both JSON suites when changing the parser or formatter
python3 benchmarks/plb/run.py --case json-serde --preset full --langs tinfold rust
python3 benchmarks/langs/runner.py --skip-http --only json_dom,json_typed,json_floats,json_strings --out-dir build/plb/json-regression
```

The last command uses the [existing library suite](../../docs/CROSS-LANG-BENCHMARKS.md)
and its additional C, Zig and Odin build dependencies.

Use 64-bit macOS or Linux with Python 3.9+, a built Tinfold compiler, Rust
with Cargo and Zig. Tested on arm64 macOS with Rust 1.99 and Zig 0.17.1.
Set `TINFOLD=/absolute/path/to/tinfold` to pin the compiler. Otherwise the
runner checks `build/stage1/tinfold`, `build/release3/tinfold` and
`build/tinfold` in this checkout, then the primary checkout for a linked
worktree, then PATH. The runner passes `--home` pointing to this checkout
so an external compiler still uses the library under test. Omit `--reuse-build` after changing sources or compilers.
It skips freshness checks and reports binary sizes without compiler metadata.

- Rust uses locked Cargo dependencies for `json-serde` and `secp256k1`.
  The first build may need access to crates.io.
- The first JSON run fetches [sample and canada](https://github.com/hanabi1224/Programming-Language-Benchmarks/tree/ad18b203dd1769724f4eea94fc3ac1e99f6593e0/bench/algorithm/json-serde)
  into `build/plb/fixtures/`. For offline use place `sample.json` and
  `canada.json` there. [Fixture preparation](fixtures.py) verifies SHA-256
  before use. FASTA inputs are generated locally with the first selected
  language and verified before launching any readers.
- `http-server` needs permission to bind to 127.0.0.1 on an ephemeral port.
  It starts and stops its own server and clients in each process.

## Workload contracts

Quick uses the first listed input. Full runs every listed input. Smoke uses
the small cases in [cases.py](cases.py), which also holds the fixed answers.
The same algorithms and output contracts apply across languages except where
indicated. See the [spectral-norm investigation](spectral.md) for the
controlled overflow-check experiment.

| Workload | Site inputs | Local implementation and checked result |
| --- | --- | --- |
| helloworld | QwQ | Print the greeting with the argument |
| nsieve | 10, 12 | Byte sieve below 10000 × 2ⁿ, then halve twice. Three prime counts |
| spectral-norm | 2000, 4000, 8000 | Ten pairs of implicit AᵀA products, norm in billionths |
| fannkuch-redux | 10, 11 | Prefix rotations and reversals, alternating checksum and maximum flips |
| coro-prime-sieve | 1000, 4000 | Explicit cooperative scheduling, one inbox per filter, one step per tick. Print the first n primes. Measures these state transitions without an async runtime |
| mandelbrot | 1000, 5000 | Scalar 50-step escape test, FNV-1a of the packed bitmap |
| nbody | 500000, 5000000 | Five bodies, initial and final energies in billionths. Tinfold unrolls the ten body pairs and uses native f64 square roots |
| binarytrees | 15, 18 | All three use one u32 right index per preorder node and an implicit adjacent left child. Count each left chain in a loop and recurse on the right for stretch, per-depth and long-lived trees |
| merkletrees | 15, 17 | Same compact layout in all three. Fill u32 hashes in reverse preorder, verify the stretch and long-lived trees, and report hash sums |
| lru | 100 500000, 1000 1000000, 1000 3000000 | Hash map and circular list. Hit and miss counts |
| edigits | 100000, 250001 | Paired factorial series in fixed point, decimal digits including the leading digit |
| pidigits | 4000, 8000 | Machin formula in fixed point. All three combine independent divisions in one traversal |
| fasta | 250000, 2500000 | Emit the complete three records including headers and line breaks |
| knucleotide | 250000, 2500000 | Rolling two-bit keys for seven lengths in record THREE. Raw monomer and dimer counts in ACTG order followed by five query counts |
| regex-redux | 250000, 2500000 | Shift-And for alternatives and byte classes, specialized replacements. Check counts and lengths |
| json-serde | sample 5000, canada 15 | Parse once and again for each array element. FNV-1a of the single serialization and the array. Preserve key order. All three release the first DOM and serialization before building the batch. Tinfold uses 64 KiB arena chunks |
| http-server | 500, 3000 | Four persistent loopback HTTP/1.1 connections with fixed-format JSON POSTs. Sum echoed values |
| secp256k1 | 500, 2000 | Repeated point multiplication and affine normalization with the published test scalar. Verify both coordinates. Rust uses k256, Zig uses std.crypto, Tinfold uses std/crypto/modulus with formulas specific to this public vector |

The Tinfold curve benchmark is variable-time and only handles the fixed public
benchmark vector. Keep it out of production cryptographic code.

### Tinfold implementation differences

These comparisons include implementation choices. The Rust and Zig programs
use the original loops for the following workloads.

- **binarytrees and merkletrees** pass the node buffer by reference during
  construction and fill the last two levels together. Counting still reads
  each leaf marker, but a right leaf needs no recursive call. Temporary binary
  trees release their single heap buffer after counting. Each temporary Merkle
  tree has its own arena. Repeated trees share a chunk between the node and
  hash arrays. The stretch tree uses separate chunks to limit retention.
  Reverse preorder keeps the last hash as the next parent's left child
  and still writes every hash.
- **coro-prime-sieve** visits every active stage from downstream to upstream
  each tick. The 4,000-prime limit allows 16-bit inboxes. Each stage stores
  a 32-bit reciprocal for its exact divisibility test, so the compiler can
  vectorize the loop. The references use integer remainder.
- **edigits** pipelines four successive factorial pairs in one pass over
  base-10⁹ limbs. Each division keeps its own remainder and passes its
  quotient directly to the next division. This preserves the same integer
  truncations as four separate passes. Stored limbs fit in 32 bits, while
  products, carries and accumulation use 64 bits.

## Reading results

Builds run sequentially with Tinfold `--release`, Rust `-O` or Cargo
`--release`, and Zig `-OReleaseFast`. For each input the runner checks one
warmup per binary, then three measured launches by default. The starting
language rotates each round. Each process must exit successfully and match
the expected stdout including newlines, directly or by SHA-256. Compilation,
fixture preparation and verification are outside the elapsed interval.

The table shows median wall time including startup and output, population
standard deviation, peak process memory, and median
time divided by the fastest median for that input. Lower ratios are faster.
Keep the machine idle and increase `--runs` if the spread is large.

The runner replaces `build/plb/results.json` after a successful run unless
`--json` selects another file. It records host platform, build commands,
compiler versions or Tinfold executable hash for new builds, binary sizes,
answers and each timed sample's wall time, user/system CPU time and peak RSS.

On macOS, the checked warmup runs under `/usr/bin/time -l` to capture
peak physical footprint separately from the timed launches. Linux uses
maximum RSS over the timed launches. The report records `memory_metric`
and rejects comparisons between different metrics. Use `--maxrss` on
macOS for older RSS baselines. A zero RSS reading for a short-lived Linux
process means the measurement is unavailable. The report shows `n/a` and
skips only that memory comparison.

## Check for regressions

Save a baseline before changing the code. Rebuild with the same host and
toolchains, then pass the earlier report to the runner.

```sh
python3 benchmarks/plb/run.py --preset full --json build/plb/baseline.json
python3 benchmarks/plb/run.py --preset full --baseline build/plb/baseline.json \
  --langs tinfold --case json-serde binarytrees merkletrees nbody \
  --max-runs 9 --fail-on-regression
```

A full baseline can cover a smaller selection. Every selected case, input
and language must have exactly one matching row with the same answer and
positive time and executable size. The runner checks this before building. Use a
different path for the new report to preserve the baseline.

A regression must exceed **both** limits in the corresponding row. Binary
size is checked once per selected program and language, even when several
inputs share that binary.

| Metric | Relative limit | Minimum increase |
| --- | --- | --- |
| Median wall time | `--time-pct 10` | 1 ms |
| Peak memory | `--memory-pct 5` | 256 KiB |
| Executable size | `--binary-pct 2` | 4 KiB |

The runner prints regressions and saves all deltas in `comparison.changes`.
Positive percentages indicate increases. `--fail-on-regression` exits with
status 1 after writing the report if any threshold pair was exceeded.
The default only reports regressions.

`--max-runs` lets noisy inputs take more rounds. After at least `--runs`
rounds (at least two to assess spread), stop when all languages reach
`--target-cv-pct` (default 5) or the cap. Each round includes every selected
language. The JSON stores actual samples and `cv_pct`, the population
standard deviation divided by the mean as a percentage. Check high-spread
rows again on an idle machine before drawing conclusions.

Run the harness tests with `python3 benchmarks/plb/test_regression.py`.

For a three-language run, render the full table in descending order of
Tinfold time relative to Rust. Runs with a baseline include previous Tinfold
measurements, time and memory deltas, and all regression flags.

```sh
python3 benchmarks/plb/report.py build/plb/results.json > build/plb/results.md
```
