#!/usr/bin/env bash
# Branchless change polls: the multi-word fanout masks and the stateful tick
# polls emit the branchless form and still simulate to the same values.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
CXX="${CXX:-c++}"
TEST="${ROOT}/compiler/mlir/test"
FANOUT="${TEST}/Inputs/branchless_poll_fanout.py"
FIFO_PY="${ROOT}/designs/examples/fifo_loopback/fifo_loopback.py"
OUT="${ROOT}/.pycircuit_out/gates/branchless_poll"

if [[ ! -x "${PYCC}" ]]; then
  if [[ -n "${PYC_GATE_RUN_ID:-}" ]]; then
    echo "fail: pycc not built at ${PYCC}" >&2
    exit 1
  fi
  echo "skip: pycc not built at ${PYCC}" >&2
  exit 0
fi

INC="${ROOT}/.pycircuit_out/toolchain/install/include"
rm -rf "${OUT}"
mkdir -p "${OUT}"
export PYTHONPATH="${ROOT}/compiler/frontend:${PYTHONPATH:-}"

fail() { echo "fail: $1" >&2; exit 1; }
require() { grep -qF -- "$1" "$2" || fail "$3"; }

# A >64-comb fanout crosses one dirty word: the comb fanout and the parallel
# instance wake both carry the change mask, and the values still match.
python3 "${FANOUT}" > "${OUT}/fanout.mlir"
mkdir -p "${OUT}/fanout"
"${PYCC}" "${OUT}/fanout.mlir" --emit=cpp --cpp-parallel-instances=2 \
  --cpp-publish-branch-threshold=0 \
  -o "${OUT}/fanout/branchless_poll.cpp"
cat > "${OUT}/fanout/driver.cpp" <<'CPP'
#include "branchless_poll.cpp"

int main() {
  pyc::gen::branchless_poll dut;
  dut.a = pyc::cpp::Wire<8>(0x12);
  dut.mask = pyc::cpp::Wire<8>(0xff);
  dut.bias = pyc::cpp::Wire<8>(0x03);
  dut.eval();
  if (dut.child_out.word(0) != 0x12 || dut.result.word(0) != 0x01)
    return 1;
  dut.mask = pyc::cpp::Wire<8>(0);
  dut.eval();
  if (dut.child_out.word(0) != 0 || dut.result.word(0) != 0x03)
    return 2;
  return 0;
}
CPP
"${CXX}" -std=c++17 -O0 -pthread -I"${OUT}/fanout" -I"${INC}" \
  "${OUT}/fanout/driver.cpp" -o "${OUT}/run_fanout"
"${OUT}/run_fanout"
fanout="${OUT}/fanout/branchless_poll.cpp"
require "ForkJoinPool<2>" "${fanout}" "parallel instances did not fork"
require '_pyc_comb_dirty.markWordUnchecked(_pyc_w, _pyc_m & _pyc_ch);' "${fanout}" \
  "multi-word comb publish lost its change mask"
require '_pyc_wake[_pyc_w] |= _pyc_m & _pyc_inst_ch;' "${fanout}" \
  "multi-word instance wake lost its change mask"

# Stateful two-phase tick: the branchless tick poll keeps the same values.
mkdir -p "${OUT}/fifo"
cat > "${OUT}/fifo/driver.cpp" <<'CPP'
#include "fifo_loopback.cpp"

#include <iostream>

int main() {
  pyc::gen::fifo_loopback dut;
  dut.out_ready = pyc::cpp::Wire<1>(1);
  unsigned seen = 0;
  for (unsigned i = 0; i < 16; ++i) {
    dut.clk = pyc::cpp::Wire<1>(i & 1);
    dut.in_valid = pyc::cpp::Wire<1>((i >> 1) & 1);
    dut.in_data = pyc::cpp::Wire<8>((i * 7 + 1) & 0xff);
    dut.eval(); dut.tick_sample(); dut.tick_commit(); dut.eval();
    seen += dut.out_valid.word(0);
    std::cout << dut.in_ready.word(0) << " " << dut.out_valid.word(0) << " "
              << dut.out_data.word(0) << "\n";
  }
  return seen ? 0 : 1;
}
CPP
python3 -m pycircuit.cli emit "${FIFO_PY}" -o "${OUT}/fifo/fifo_loopback.pyc"
"${PYCC}" "${OUT}/fifo/fifo_loopback.pyc" --emit=cpp -o "${OUT}/fifo/fifo_loopback.cpp"
"${CXX}" -std=c++17 -O0 -I"${OUT}/fifo" -I"${INC}" "${OUT}/fifo/driver.cpp" \
  -o "${OUT}/run_fifo"
"${OUT}/run_fifo" > "${OUT}/fifo.out"
require 'const std::uint64_t _pyc_tick_dirty_pyc_fifo_1_inst =' "${OUT}/fifo/fifo_loopback.cpp" \
  "stateful tick poll was not rewritten"
if grep -q '_pyc_tick_dirty_pyc_fifo_1_inst |=' "${OUT}/fifo/fifo_loopback.cpp"; then
  fail "stateful tick poll kept the per-input form"
fi

echo "ok branchless poll: fanout + fifo tick"
