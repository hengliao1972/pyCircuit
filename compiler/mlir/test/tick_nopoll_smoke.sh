#!/usr/bin/env bash
# Unconditional child-instance tick dispatch: child instances drop the per-input
# shadow polls while local primitives (regs/fifos/mems/cdc) keep them. Repeated
# ticks at the same clock level must not advance any state.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
CXX="${CXX:-c++}"
INC="${ROOT}/.pycircuit_out/toolchain/install/include"
DESIGN="${ROOT}/compiler/mlir/test/Inputs/tick_nopoll_instance.py"
DRIVER="${ROOT}/compiler/mlir/test/Inputs/tick_nopoll_driver.cpp"
FIFO_DESIGN="${ROOT}/designs/examples/fifo_loopback/fifo_loopback.py"
FIFO_DRIVER="${ROOT}/compiler/mlir/test/Inputs/tick_nopoll_fifo_driver.cpp"
OUT="${ROOT}/.pycircuit_out/gates/tick_nopoll"

if [[ ! -x "${PYCC}" ]]; then
  if [[ -z "${PYC_GATE_RUN_ID:-}" ]]; then
    echo "skip: pycc not built at ${PYCC}" >&2
    exit 0
  fi
  echo "fail: pycc is not executable at ${PYCC}" >&2
  exit 1
fi

export PYTHONPATH="${ROOT}/compiler/frontend:${PYTHONPATH:-}"
rm -rf "${OUT}"
mkdir -p "${OUT}/module"

python3 -m pycircuit.cli emit "${DESIGN}" -o "${OUT}/tick_nopoll_instance.pyc"

"${PYCC}" "${OUT}/tick_nopoll_instance.pyc" --emit=cpp \
  -o "${OUT}/tick_nopoll_instance.cpp"
model="${OUT}/tick_nopoll_instance.cpp"

if grep -q 'u_child0__inst_tick_input\|u_child1__inst_tick_input\|u_comb__inst_tick_input\|_pyc_tick_dirty_' "${model}"; then
  echo "fail: child-instance shadow polls were emitted" >&2
  exit 1
fi

python3 - "${model}" <<'PY'
import re
import sys

text = open(sys.argv[1]).read()
block = re.search(r"inline void tick_part_0\(\) \{\n(.*?)\n  \}", text, re.S)
if block is None:
    raise SystemExit("missing tick_part_0")
body = block.group(1)
expected = {"u_child0__inst": 4, "u_child1__inst": 4, "u_comb__inst": 2}
for key, want in expected.items():
    if body.count("%s->tick_sample();" % key) != 1:
        raise SystemExit("child %s tick call missing" % key)
    copies = len(re.findall(r"%s->\w+ = " % re.escape(key), body))
    if copies != want:
        raise SystemExit("child %s copies=%d expected=%d" % (key, copies, want))
if body.count("tick_sample()") != len(expected):
    raise SystemExit("tick calls %d != children %d"
                     % (body.count("tick_sample()"), len(expected)))
if "tick_input" in body or "if (" in body:
    raise SystemExit("tick_part_0 still contains polls")
print("child_blocks=%d unconditional" % len(expected))
PY

CC_FLAGS=(-std=c++17 -O0)

"${CXX}" "${CC_FLAGS[@]}" -I"${OUT}" -I"${INC}" "${DRIVER}" -o "${OUT}/run"
out="$("${OUT}/run")"
want='cycles=64 checksum=2615428579311685647 q_first=165 q_last=181 comb_last=12'
if [[ "${out}" != "${want}" ]]; then
  echo "fail: model output changed" >&2
  echo "got: ${out}" >&2
  echo "want: ${want}" >&2
  exit 1
fi

# Local FIFO dispatch keeps its input poll: a repeated tick at the same clock
# level must not advance fifo_loopback.
python3 -m pycircuit.cli emit "${FIFO_DESIGN}" -o "${OUT}/fifo_loopback.pyc"
"${PYCC}" "${OUT}/fifo_loopback.pyc" --emit=cpp \
  -o "${OUT}/fifo_loopback.cpp"
grep -q '_tick_input_' "${OUT}/fifo_loopback.cpp"

"${CXX}" "${CC_FLAGS[@]}" -I"${OUT}" -I"${INC}" "${FIFO_DRIVER}" -o "${OUT}/run_fifo"
fifo_out="$("${OUT}/run_fifo")"
if [[ "${fifo_out}" != "fifo_count=1 after_repeat=1" ]]; then
  echo "fail: FIFO repeated tick advanced state: ${fifo_out}" >&2
  exit 1
fi

# Split emit must produce compilable translation units.
"${PYCC}" "${OUT}/tick_nopoll_instance.pyc" --emit=cpp \
  --out-dir "${OUT}/module" --cpp-split=module
for cpp in "${OUT}"/module/*.cpp; do
  "${CXX}" "${CC_FLAGS[@]}" -I"${OUT}/module" -I"${INC}" -c "${cpp}" -o /dev/null
done

# Flattened emit must still work.
"${PYCC}" "${OUT}/tick_nopoll_instance.pyc" --emit=cpp --flatten \
  -o "${OUT}/flatten.cpp"
test -s "${OUT}/flatten.cpp"

# Both instance-cache fallbacks must compile and agree.
"${CXX}" "${CC_FLAGS[@]}" -DPYC_DISABLE_INSTANCE_EVAL_CACHE -DPYC_DISABLE_VERSIONED_INPUT_CACHE \
  -I"${OUT}" -I"${INC}" "${DRIVER}" -o "${OUT}/run_disabled"
disabled_out="$("${OUT}/run_disabled")"
if [[ "${disabled_out}" != "${want}" ]]; then
  echo "fail: disabled instance cache path disagrees: ${disabled_out}" >&2
  exit 1
fi

echo "ok tick_nopoll: ${out}"
echo "ok tick_nopoll fifo: ${fifo_out}"
