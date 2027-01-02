#!/usr/bin/env bash
# Gate for delay taps behind the eval gate: a design with 16+ combs skips
# eval() when nothing is dirty, and a tap wire refreshed only inside the
# scheduled body would keep the value of an older commit. A register that
# samples the tap then takes a value that is one edge late. The companion
# case checks that a comb reading only a tap is still re-evaluated.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
CXX="${CXX:-c++}"
OUT="${ROOT}/.pycircuit_out/gates/delay_tap_gate"

if [[ ! -x "${PYCC}" ]]; then
  echo "fail: pycc not built at ${PYCC}" >&2
  exit 1
fi

rm -rf "${OUT}"
mkdir -p "${OUT}"

for case in delay_tap_gate_refresh delay_tap_wake; do
  for loop in true false; do
    header="${OUT}/${case}.${loop}.hpp"
    "${PYCC}" "${ROOT}/compiler/mlir/test/${case}.mlir" \
      --emit=cpp --state-loop="${loop}" -o "${header}"
    grep -q "_pyc_eval_gate_miss" "${header}" ||
      { echo "fail: ${case} loop=${loop} has no eval gate" >&2; exit 1; }
    "${CXX}" -std=c++17 -O2 -I "${ROOT}/runtime" \
      "-DMODEL_HEADER=\"${header}\"" \
      "${ROOT}/compiler/mlir/test/${case}_model.cpp" -o "${OUT}/${case}.${loop}"
    "${OUT}/${case}.${loop}" > /dev/null
  done
done

echo "delay_tap_gate_smoke: PASS"
