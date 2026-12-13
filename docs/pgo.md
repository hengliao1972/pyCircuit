# Two-stage PGO for manifest C++ builds

`flows/tools/build_cpp_manifest.py` builds the generated C++ model in one pass.
This document covers its optional two-stage PGO mode: an instrumented binary
records a profile, a second build consumes it. PGO is opt-in; without the flags
the tool emits the same objects and executable as before.

## Requirements

- GCC. The flags used here (`-fprofile-generate`, `-fprofile-use`) are GCC
  syntax; Clang needs `-fprofile-instr-generate` plus `llvm-profdata merge`,
  which this tool does not implement. A `--cxx` that resolves to Clang is
  rejected with a hint to pass `--cxx g++`.
- The compiler is still chosen by `--cxx` / `CXX` (default `clang++`), so a
  PGO build normally passes `--cxx g++` explicitly.

## Usage

```bash
# 1. instrument: -fprofile-generate=<DIR> on every compile and on the link
python3 flows/tools/build_cpp_manifest.py --manifest <dir>/cpp_compile_manifest.json \
  --tb <tb>.cpp --cxx g++ --out <dir>/model_pgo_gen --pgo-generate <dir>/pgo

# 2. train: run the instrumented model on the workload you report
<dir>/model_pgo_gen <image> <max_cycles> <case>     # must reach its normal exit

# 3. optimize: -fprofile-use=<DIR> -fprofile-correction
python3 flows/tools/build_cpp_manifest.py --manifest <dir>/cpp_compile_manifest.json \
  --tb <tb>.cpp --cxx g++ --out <dir>/model_pgo_use --pgo-use <dir>/pgo

# optional: add -flto to both compile and link of either stage
... --lto --pgo-use <dir>/pgo
```

Both stages rebuild every object and relink: PGO mode ignores object/executable
timestamps, so a stale object directory can never mix instrumented and profiled
objects. The expected stderr of stage 3 is:

```
[build_cpp_manifest] pgo: 720/720 profile files under <dir>/pgo
```

`<dir>/model_pgo_use` is printed to stdout as usual.

## Profile identity

`--pgo-generate` writes `<DIR>/pyc_pgo.json` next to the `.gcda` files with the
object directory, compiler version, compile flags, include directories, a
SHA-256 over the translation-unit list (name + content) and the manifest hash.
`--pgo-use` recomputes the same record and refuses to build when a field
differs, because a profile from other sources or flags silently degrades into a
no-op:

```
PGO profile was generated for different code or flags:
  tu_sha256: profile='...' build='...'
re-train with --pgo-generate on the current sources, or pass --pgo-force
```

`--pgo-force` also covers a profile directory without `pyc_pgo.json` and a
`--pgo-use` build whose `--obj-dir` differs from the recorded one.

The record includes the LTO state: a profile generated without `--lto` is
rejected by a `--lto` build unless `--pgo-force` is given. Keep the setting
identical in both stages; the profile itself is keyed by object path, not by
LTO partitions.

## Object directory must match

GCC encodes the instrumented object's output path into each profile file name
(`<DIR>/<absolute obj path>.gcda`). Compiling stage 3 into another object
directory finds no profile at all, so the tool records the directory and reuses
it when `--obj-dir` is omitted. Before compiling it checks the profile for every
object, prints each missing translation unit and fails unless
`--pgo-allow-partial` is given; with that flag the missing objects are built
unprofiled and `-Werror=missing-profile` is dropped. Partial profiles do not
raise the identity check, so prefer re-training.

The same rule makes profiles non-portable: they cannot be reused across
machines, checkouts, or a different object directory, even with identical
sources. Copy the whole build tree, including the object directory.

Two related traps the tool avoids by construction:

- Every `-o` path is absolute, so the `.gcda` name is the plain absolute object
  path. A relative `-o obj/x.o` makes `-fprofile-use` look for a mangled name
  and miss silently.
- Sources and include directories are passed in the same absolute form in both
  stages, and the identity check hashes the translation units, so a build can
  never mix a profile with respelled paths or changed sources. GCC also hashes
  function checksums: a stale profile of changed code is reported as
  `-Wcoverage-mismatch`, which the use stage promotes to an error.

## Training load

`libgcov` writes counters at process exit, so the training process must end
through its normal exit path (a halt, or the `max_cycles` verdict). A run killed
by a timeout or a signal leaves no or partial `.gcda`, and
`-fprofile-correction` cannot invent the missing counts. Empty the profile
directory before a new training run; a non-empty directory is refused unless
`--pgo-force` is given, so old counters never merge into a new profile.

A reproducible recipe on the fir2pyc rocket model (719 translation units):

| step | command |
|------|---------|
| train | `model_pgo_gen median.img 5000 median` |
| image | `median.img`, 40960 bytes, sha256 `ce785836…b48b2` |
| budget | `PYC_CASE_BUDGET_MS=600000` (not reached; the run ends at 5000 cycles) |
| gcda | 720 files (719 model objects + driver) |

5k cycles is the default recipe: the curve is already flat at 1k, and 5k leaves a
5x margin while the instrumented run takes a few seconds. Neither the amount nor
the bench of the training run is critical: profiles trained on 1k, 20k and 30k
cycles of `median` all land within a few percent, and a profile trained on
`qsort` speeds up `median` the same way, because the hot code is shared.

The first 30k cycles of `median` cover the hot core, and the resulting profile
also speeds up other benches (qsort) because they execute the same code. Train
on the workload the numbers will be reported for; a profile trained on a
different design variant or on a different `-D`/`-std` configuration is
rejected by the identity check.

`-fprofile-correction` only tolerates inconsistent counters (for example
merged or multi-threaded runs); it does not detect a stale profile and does not
fix version mismatches. For a multi-threaded training run add
`--pgo-parallel-train`, which compiles the instrumented build with
`-fprofile-update=atomic`.

## What to expect

Reference numbers from one x86-64 host (GCC 11.5.0, rocket TestHarness bench
model, 719 TUs, `-O3 -DNDEBUG`, profile trained on the first 30k cycles of
`median`; interleaved A/B on a pinned core, simulated cycles and verdicts
identical in every pair):

| build | median | qsort |
|-------|--------|-------|
| none | 1,445 cycles/s | 1,440 cycles/s |
| `--lto` | 1,633 cycles/s | 1,633 cycles/s |
| PGO | 5,547 cycles/s | 5,530 cycles/s |
| `--lto` + PGO | 6,211 cycles/s | 6,218 cycles/s |

All four rows are 20k-cycle windows; the full runs agree: default
1,445 / 1,441 and PGO 5,532 / 5,530 cycles/s for `median` (72,274 cycles) and
`qsort` (183,820 cycles), i.e. 3.83x and 3.84x. `qsort` was never part of the
training set, so the 30k-cycle `median` profile generalizes to other benches
that execute the same core.

LTO and PGO stack: LTO alone is 1.13x, PGO alone is 3.84x, both together are
4.30x / 4.32x. Adding `--lto` to an already profiled build still buys +12%
(median) and +13% (qsort).

Build cost on the same host (24 jobs): instrumented build 142 s, training 35 s,
profiled build 94 s, roughly 4.5 minutes end to end. `-flto` raises the link
cost: the link serializes all translation units, about 3 minutes for 719 TUs
with `-flto=8` (pass a wrapper with `-flto=N` if plain `-flto` is too slow).

Self-check after a `--pgo-use` build: the summary line must read
`pgo: N/N profile files`, and the compile log must not contain
`profile count data file not found`; `-Werror=missing-profile` and
`-Werror=coverage-mismatch` already turn both cases into build failures.

## Reporting discipline

- Report PGO numbers with the training load (bench, cycle budget, image hash),
  the compiler and version, and the flags of both stages.
- A/B the profiled and unprofiled binaries interleaved and repeat at least
  twice; layout noise is about ±3%, so smaller differences are not
  distinguishable.
- Never report throughput from a `-fprofile-generate` binary; it is
  instrumented and several times slower.

## Artifacts

PGO builds are local measurement builds, not release artifacts: profiles and
instrumented objects are machine- and path-specific and must not be committed.
`.gitignore` ignores `*.gcda`, `*.gcno`, `*.profraw`, `*.profdata` and
`pgo-data/`.

## Limits

- Only `cpp_compile_manifest.json`-driven builds are covered. The rocket bench
  case of the baseline library (`pyCircuitBaseline`) builds its model with
  `flows/scripts/build_rocket_driver.sh`, a direct `g++` loop, and does not
  receive these flags yet.
- `--pgo-generate` and `--pgo-use` are mutually exclusive and a build cannot
  mix the two stages.