#!/usr/bin/env bash
# Gate: ESSENT-style acyclic partitioning in pyc-fuse-comb:
#  - pure MFFC coarsening (cutoff=0) matches ESSENT MFFCSpec topology
#  - full 6-stage coarsening (cutoff=20) matches ESSENT AcyclicPartSpec
#  - disjoint register cones stay separate
#  - diamond topology stays acyclic and passes pyc-check-comb-cycles
#  - wire-in-run safety is preserved under ESSENT mode
#  - invalid partition-mode is rejected
#  - pycc --fuse-comb-partition=essent compiles and matches signature mode bit-for-bit
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
CXX="${CXX:-c++}"
INPUT="${ROOT}/compiler/mlir/test/Inputs/fuse_comb_essent.mlir"
OUT="${ROOT}/.pycircuit_out/gates/fuse_comb_essent"

if [[ ! -x "${PYC_OPT}" ]]; then
  echo "fail: build pyc-opt before running this gate" >&2
  exit 1
fi

# 1. Pure MFFC (cutoff=0) + cycle check.  pyc-check-comb-cycles is a module
#    pass, so it follows the nested func.func pipeline at module level.
"${PYC_OPT}" "${INPUT}" \
  --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=essent small-part-cutoff=0}),pyc-check-comb-cycles)' | python3 -c '
import re, sys
ir = sys.stdin.read()
funcs = {m.group(1): m.group(0) for m in re.finditer(r"func\.func @(\w+)\(.*?\n  \}", ir, re.S)}
def count_combs(name):
    return funcs[name].count("pyc.comb(")
if count_combs("DisjointCones") != 2:
    n = count_combs("DisjointCones")
    raise SystemExit(f"fail(cutoff=0): DisjointCones expected 2 combs, got {n}\n" + funcs["DisjointCones"])
if count_combs("MffcAndCoarsen") != 4:
    n = count_combs("MffcAndCoarsen")
    raise SystemExit(f"fail(cutoff=0): MffcAndCoarsen expected 4 MFFCs, got {n}\n" + funcs["MffcAndCoarsen"])
'

# 2. Full ESSENT (cutoff=20) + cycle check
"${PYC_OPT}" "${INPUT}" \
  --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=essent small-part-cutoff=20}),pyc-check-comb-cycles)' | python3 -c '
import re, sys
ir = sys.stdin.read()
funcs = {m.group(1): m.group(0) for m in re.finditer(r"func\.func @(\w+)\(.*?\n  \}", ir, re.S)}
def count_combs(name):
    return funcs[name].count("pyc.comb(")
if count_combs("DisjointCones") != 2:
    n = count_combs("DisjointCones")
    raise SystemExit(f"fail(cutoff=20): DisjointCones expected 2 combs, got {n}\n" + funcs["DisjointCones"])
if count_combs("MffcAndCoarsen") != 2:
    n = count_combs("MffcAndCoarsen")
    raise SystemExit(f"fail(cutoff=20): MffcAndCoarsen expected 2 combs, got {n}\n" + funcs["MffcAndCoarsen"])
'

# 3. Diamond acyclicity check at small cutoff=2
"${PYC_OPT}" "${INPUT}" \
  --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=essent small-part-cutoff=2}),pyc-check-comb-cycles)' >/dev/null

# 4. Wire-in-run safety under ESSENT mode
"${PYC_OPT}" "${ROOT}/compiler/mlir/test/Inputs/fuse_comb_wire_in_run.mlir" \
  --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=essent small-part-cutoff=20}),pyc-check-comb-cycles)' | python3 -c '
import sys
ir = sys.stdin.read()
if ir.count("pyc.comb(") != 3:
    raise SystemExit(f"fail(essent wire-in-run): expected 3 combs\n{ir}")
'

# 5. Invalid partition-mode rejected
if "${PYC_OPT}" "${INPUT}" \
    --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=bogus}))' \
    >/dev/null 2>&1; then
  echo "fail: bogus partition-mode was accepted" >&2
  exit 1
fi

# 6. End-to-end pycc C++ emission + bit-for-bit simulation comparison vs signature mode
if [[ -x "${PYCC}" ]]; then
  rm -rf "${OUT}"
  mkdir -p "${OUT}/sig" "${OUT}/essent"
  cat >"${OUT}/dut.mlir" <<'MLIR'
module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @EssentDut} {
  func.func @EssentDut(%clk : !pyc.clock, %rst : !pyc.reset,
                       %in0 : i8, %in3 : i8, %in6 : i8) -> (i8, i8, i8)
      attributes {arg_names = ["clk", "rst", "in0", "in3", "in6"],
                  pyc.base = "EssentDut", pyc.inline = "false", pyc.kind = "module",
                  pyc.params = "{}", pyc.struct.collections = "[]",
                  pyc.struct.metrics = "{\22ast_node_count\22:0,\22collection_count\22:0,\22collection_instance_count\22:0,\22estimated_inline_cost\22:0,\22hardware_call_count\22:0,\22instance_count\22:0,\22loop_count\22:0,\22module_call_count\22:0,\22module_family_collection_count\22:0,\22repeat_pressure\22:0,\22repeated_body_clusters\22:[],\22source_loc\22:0,\22state_alloc_count\22:0,\22state_call_count\22:0}",
                  pyc.value_param_types = [], pyc.value_params = [],
                  result_names = ["o2", "o5", "o7"]} {
    %t = pyc.constant 1 : i1
    %c0 = pyc.constant 0 : i8
    %r0 = pyc.reg %clk, %rst, %t, %in0, %c0 : i8
    %r3 = pyc.reg %clk, %rst, %t, %in3, %c0 : i8
    %r6 = pyc.reg %clk, %rst, %t, %in6, %c0 : i8
    %n0 = pyc.not %r0 : i8
    %n1 = pyc.add %n0, %r0 : i8, i8 -> i8
    %n3 = pyc.not %r3 : i8
    %n4 = pyc.xor %n3, %r3 : i8, i8 -> i8
    %n2 = pyc.xor %n1, %n4 : i8, i8 -> i8
    %n5 = pyc.add %n4, %r3 : i8, i8 -> i8
    %n6 = pyc.not %r6 : i8
    %n7 = pyc.xor %n6, %in0 : i8, i8 -> i8
    return %n2, %n5, %n7 : i8, i8, i8
  }
}
MLIR
  "${PYCC}" "${OUT}/dut.mlir" --emit=cpp --fuse-comb-partition=signature \
    --logic-depth=256 --build-profile=dev-fast --inline-policy=off --hierarchy-policy=strict \
    -o "${OUT}/sig/EssentDut.cpp"
  "${PYCC}" "${OUT}/dut.mlir" --emit=cpp --fuse-comb-partition=essent --fuse-comb-cutoff=20 \
    --logic-depth=256 --build-profile=dev-fast --inline-policy=off --hierarchy-policy=strict \
    -o "${OUT}/essent/EssentDut.cpp"

  cat >"${OUT}/driver.cpp" <<'CPP'
#include "EssentDut.cpp"
#include <cstdio>

int main() {
  pyc::gen::EssentDut dut;
  dut.clk = pyc::cpp::Wire<1>(0);
  dut.rst = pyc::cpp::Wire<1>(1);
  dut.in0 = pyc::cpp::Wire<8>(0);
  dut.in3 = pyc::cpp::Wire<8>(0);
  dut.in6 = pyc::cpp::Wire<8>(0);
  dut.eval();
  for (int cyc = 0; cyc < 64; ++cyc) {
    dut.rst = pyc::cpp::Wire<1>(cyc < 2 ? 1 : 0);
    dut.in0 = pyc::cpp::Wire<8>((cyc * 37 + 11) & 0xff);
    dut.in3 = pyc::cpp::Wire<8>((cyc * 73 + 29) & 0xff);
    dut.in6 = pyc::cpp::Wire<8>((cyc * 19 + 5) & 0xff);
    dut.clk = pyc::cpp::Wire<1>(0);
    dut.eval();
    dut.clk = pyc::cpp::Wire<1>(1);
    dut.eval();
    dut.tick_sample();
    dut.tick_commit();
    dut.eval();
    std::printf("%d %llu %llu %llu\n", cyc,
                static_cast<unsigned long long>(dut.o2.word(0)),
                static_cast<unsigned long long>(dut.o5.word(0)),
                static_cast<unsigned long long>(dut.o7.word(0)));
  }
  return 0;
}
CPP
  "${CXX}" -std=c++17 -O0 -I"${OUT}/sig" -I"${ROOT}/.pycircuit_out/toolchain/install/include" \
    "${OUT}/driver.cpp" -o "${OUT}/run_sig"
  "${CXX}" -std=c++17 -O0 -I"${OUT}/essent" -I"${ROOT}/.pycircuit_out/toolchain/install/include" \
    "${OUT}/driver.cpp" -o "${OUT}/run_essent"
  "${OUT}/run_sig" >"${OUT}/sig.trace"
  "${OUT}/run_essent" >"${OUT}/essent.trace"
  diff -u "${OUT}/sig.trace" "${OUT}/essent.trace"
fi

echo "fuse_comb_essent_smoke: PASS"
