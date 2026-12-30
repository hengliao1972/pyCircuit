#!/usr/bin/env bash
# Conditional-branch comb result publishes: --cpp-publish-branch-threshold picks
# the branch form for multi-mark results and simulation still matches.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
CXX="${CXX:-c++}"
TEST="${ROOT}/compiler/mlir/test"
FANOUT="${TEST}/Inputs/branchless_poll_fanout.py"
STATE_PY="${TEST}/Inputs/comb_dirty_state.py"
STATE_DRIVER="${TEST}/Inputs/comb_dirty_state_driver.cpp"
OUT="${ROOT}/.pycircuit_out/gates/publish_branch"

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
reject() { ! grep -qF -- "$1" "$2" || fail "$3"; }

# A >64-comb fanout crosses one dirty word: the default threshold selects the
# branch form for the multi-word mark table while single-mark stays ternary.
python3 "${FANOUT}" > "${OUT}/fanout.mlir"
mkdir -p "${OUT}/fanout"
"${PYCC}" "${OUT}/fanout.mlir" --emit=cpp --cpp-parallel-instances=2 \
  -o "${OUT}/fanout/fanout.cpp"
cat > "${OUT}/fanout/driver.cpp" <<'CPP'
#include "fanout.cpp"

int main() {
  pyc::gen::branchless_poll dut;
  dut.a = pyc::cpp::Wire<8>(0x12);
  dut.mask = pyc::cpp::Wire<8>(0xff);
  dut.bias = pyc::cpp::Wire<8>(0x03);
  dut.step();
  if (dut.child_out.word(0) != 0x12 || dut.result.word(0) != 0x01)
    return 1;
  dut.mask = pyc::cpp::Wire<8>(0);
  dut.step();
  if (dut.child_out.word(0) != 0 || dut.result.word(0) != 0x03)
    return 2;
  dut.step();
  if (dut.child_out.word(0) != 0 || dut.result.word(0) != 0x03)
    return 3;
  return 0;
}
CPP
"${CXX}" -std=c++17 -O0 -pthread -I"${OUT}/fanout" -I"${INC}" \
  "${OUT}/fanout/driver.cpp" -o "${OUT}/run_fanout"
"${OUT}/run_fanout"
fanout="${OUT}/fanout/fanout.cpp"
require 'if (PYC_UNLIKELY(pyc_comb_6 != pyc_xor_75)) {' "${fanout}" \
  "multi-word fanout publish did not take the branch form"
require '_pyc_comb_dirty.markWordUnchecked(_pyc_w, _pyc_m);' "${fanout}" \
  "branch form still masks the fanout mark"
reject '_pyc_comb_dirty.markWordUnchecked(_pyc_w, _pyc_m & _pyc_ch);' "${fanout}" \
  "threshold model kept the branchless fanout mark"
"${PYCC}" "${OUT}/fanout.mlir" --emit=cpp --cpp-parallel-instances=2 \
  --cpp-publish-branch-threshold=0 -o "${OUT}/fanout/default.cpp"
require '_pyc_comb_dirty.markWordUnchecked(_pyc_w, _pyc_m & _pyc_ch);' \
  "${OUT}/fanout/default.cpp" "threshold=0 publish lost its branchless mark"
reject 'if (PYC_UNLIKELY(pyc_comb_6 != pyc_xor_75)) {' "${OUT}/fanout/default.cpp" \
  "threshold=0 publish unexpectedly took the branch form"

# Lane and pending marks: the branch form guards both lane-to-pending arms,
# and the driver checks changed, unchanged and reset cycles.
python3 -m pycircuit.cli emit "${STATE_PY}" -o "${OUT}/comb_dirty_state.pyc"
mkdir -p "${OUT}/state"
"${PYCC}" "${OUT}/comb_dirty_state.pyc" --emit=cpp \
  -o "${OUT}/state/comb_dirty_state.cpp"
state_cpp="${OUT}/state/comb_dirty_state.cpp"
require 'if (PYC_UNLIKELY(pyc_comb_4 != pyc_mux_7)) {' "${state_cpp}" \
  "lane mark publish did not take the branch form"
require '_pyc_lane_marks_1[0u] |= 0x1ull;' "${state_cpp}" \
  "branch form dropped the lane mark"
require '_pyc_fused_pending[0u] |= 0x1ull;' "${state_cpp}" \
  "branch form dropped the pending arm"
"${CXX}" -std=c++17 -O0 -I"${OUT}/state" -I"${INC}" \
  "${STATE_DRIVER}" -o "${OUT}/run_state"
"${OUT}/run_state"

echo "ok publish branch: fanout + lane marks"
