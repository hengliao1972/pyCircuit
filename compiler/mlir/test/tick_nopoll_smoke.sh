#!/usr/bin/env bash
# Opt-in unconditional tick dispatch (--cpp-tick-nopoll): the default emit
# keeps the per-input shadow polls, the flag drops them while keeping the
# child tick calls, and both forms compile and simulate identically.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
CXX="${CXX:-c++}"
DESIGN="${ROOT}/compiler/mlir/test/Inputs/tick_nopoll_instance.py"
DRIVER="${ROOT}/compiler/mlir/test/Inputs/tick_nopoll_driver.cpp"
OUT="${ROOT}/.pycircuit_out/gates/tick_nopoll"

if [[ ! -x "${PYCC}" ]]; then
  echo "skip: pycc not built at ${PYCC}" >&2
  exit 0
fi

export PYTHONPATH="${ROOT}/compiler/frontend:${PYTHONPATH:-}"
rm -rf "${OUT}"
mkdir -p "${OUT}/default" "${OUT}/nopoll"

python3 -m pycircuit.cli emit "${DESIGN}" -o "${OUT}/tick_nopoll_instance.pyc"

"${PYCC}" "${OUT}/tick_nopoll_instance.pyc" --emit=cpp \
  -o "${OUT}/default/tick_nopoll_instance.cpp"
"${PYCC}" "${OUT}/tick_nopoll_instance.pyc" --emit=cpp \
  -o "${OUT}/nopoll/tick_nopoll_instance.cpp" --cpp-tick-nopoll

default_cpp="${OUT}/default/tick_nopoll_instance.cpp"
nopoll_cpp="${OUT}/nopoll/tick_nopoll_instance.cpp"

grep -q '_tick_input_' "${default_cpp}"
if grep -q '_tick_input_' "${nopoll_cpp}"; then
  echo "fail: --cpp-tick-nopoll kept the _tick_input_ shadow polls" >&2
  exit 1
fi
grep -q -- '->tick_sample()' "${nopoll_cpp}"

INC="${ROOT}/.pycircuit_out/toolchain/install/include"
"${CXX}" -std=c++17 -O0 -I"${OUT}/default" -I"${INC}" "${DRIVER}" -o "${OUT}/run_default"
"${CXX}" -std=c++17 -O0 -I"${OUT}/nopoll" -I"${INC}" "${DRIVER}" -o "${OUT}/run_nopoll"

default_out="$("${OUT}/run_default")"
nopoll_out="$("${OUT}/run_nopoll")"
if [[ "${default_out}" != "${nopoll_out}" ]]; then
  echo "fail: default and --cpp-tick-nopoll models disagree" >&2
  echo "default: ${default_out}" >&2
  echo "nopoll : ${nopoll_out}" >&2
  exit 1
fi

echo "ok tick_nopoll: ${default_out}"
