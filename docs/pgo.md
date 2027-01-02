# Two-stage PGO for manifest C++ builds

`flows/tools/build_cpp_manifest.py` can build the generated C++ model with GCC's
two-stage profile-guided optimization. Without the flags below the tool emits
the same objects and executable as before.

## Usage

```bash
# 1) instrumented build
python3 flows/tools/build_cpp_manifest.py --manifest <dir>/cpp_compile_manifest.json \
  --tb <tb>.cpp --cxx g++ --out <dir>/model_gen --pgo-generate <dir>/pgo
# 2) train: run the instrumented model; a few thousand cycles are enough
<dir>/model_gen <image> <max_cycles> <case>
# 3) optimized build
python3 flows/tools/build_cpp_manifest.py --manifest <dir>/cpp_compile_manifest.json \
  --tb <tb>.cpp --cxx g++ --out <dir>/model_use --pgo-use <dir>/pgo
```

`--lto` may be added to either stage (it must match between them). Both stages
rebuild everything: PGO ignores object timestamps, so a stale object directory
cannot mix instrumented and profiled objects. Stage 3 prints
`pgo: <found>/<expected> profile files under <dir>/pgo`.

## Requirements and checks

- **GCC only.** Clang needs `-fprofile-instr-generate` plus `llvm-profdata merge`,
  which this tool does not implement; a Clang `--cxx` is rejected with a hint to
  use `--cxx g++` (the default `--cxx` is still `clang++`).
- `--pgo-generate` records `<dir>/pgo/pyc_pgo.json` with the object directory,
  compiler version, flags, include paths, LTO state and a hash of every
  translation unit. `--pgo-use` refuses to build when that identity no longer
  matches the current sources or flags; `--pgo-force` overrides.
- All objects must have profile data unless `--pgo-allow-partial` is passed; the
  build uses `-fprofile-correction -Wmissing-profile -Werror=missing-profile
  -Werror=coverage-mismatch`.
- `.gcda` paths encode the absolute object directory, so both stages must use the
  same `--obj-dir` and the same source spelling. Profiles are machine-local and
  never committed (`.gitignore` covers `*.gcda`, `*.gcno`, `*.profdata`, `pgo-data/`).

## Training size

Only the "this code is cold" signal matters, so a very short run suffices:
100 cycles of training already reaches the same throughput as 30k cycles on the
model used for the measurements, and training on one workload carries over to
another. 5k cycles is a reasonable default.
