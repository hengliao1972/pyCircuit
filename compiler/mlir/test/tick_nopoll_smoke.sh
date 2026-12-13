#!/usr/bin/env bash
# Opt-in unconditional child-instance tick dispatch (--cpp-tick-nopoll):
# child instances drop the per-input shadow polls while local primitives
# (regs/fifos/mems/cdc) keep them. Default and nopoll models must compile and
# simulate identically, including repeated ticks at the same clock level.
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
mkdir -p "${OUT}/default" "${OUT}/nopoll" "${OUT}/fifo_default" "${OUT}/fifo_nopoll" "${OUT}/module"

python3 -m pycircuit.cli emit "${DESIGN}" -o "${OUT}/tick_nopoll_instance.pyc"

"${PYCC}" "${OUT}/tick_nopoll_instance.pyc" --emit=cpp \
  -o "${OUT}/default/tick_nopoll_instance.cpp"
"${PYCC}" "${OUT}/tick_nopoll_instance.pyc" --emit=cpp \
  -o "${OUT}/nopoll/tick_nopoll_instance.cpp" --cpp-tick-nopoll

default_cpp="${OUT}/default/tick_nopoll_instance.cpp"
nopoll_cpp="${OUT}/nopoll/tick_nopoll_instance.cpp"

grep -q '_tick_inputs_valid' "${default_cpp}"
if grep -q '_tick_inputs_valid' "${nopoll_cpp}"; then
  echo "fail: --cpp-tick-nopoll kept the child-instance shadow polls" >&2
  exit 1
fi

python3 - "${default_cpp}" "${nopoll_cpp}" <<'PY'
import re
import sys

default_text = open(sys.argv[1]).read()
nopoll_text = open(sys.argv[2]).read()
keys = re.findall(r"bool _pyc_tick_dirty_(\w+) =", default_text)
if not keys:
    raise SystemExit("no child-instance dispatch blocks")
expected = {"u_child0__inst": 4, "u_child1__inst": 4, "u_comb__inst": 2}
for key in keys:
    polls = len(re.findall(r"%s_tick_input_\d+ != " % re.escape(key), default_text))
    block = re.search(
        r"if \(_pyc_tick_dirty_%s\) \{\n(.*?)%s->tick_sample\(\);"
        % (re.escape(key), re.escape(key)),
        default_text,
        re.S,
    )
    if block is None:
        raise SystemExit("missing dirty block for %s" % key)
    copies = len(re.findall(r"%s->\w+ = " % re.escape(key), block.group(1)))
    want = expected.get(key)
    if want is None or polls != want or copies != want:
        raise SystemExit("child %s polls=%d copies=%d expected=%s"
                         % (key, polls, copies, want))
if nopoll_text.count("->tick_sample()") != len(keys):
    raise SystemExit("nopoll tick calls %d != children %d"
                     % (nopoll_text.count("->tick_sample()"), len(keys)))
print("child_blocks=%d inst_polls_gone" % len(keys))
PY

# Local FIFO dispatch keeps its input poll: a repeated tick at the same clock
# level must not advance fifo_loopback.
python3 -m pycircuit.cli emit "${FIFO_DESIGN}" -o "${OUT}/fifo_loopback.pyc"
"${PYCC}" "${OUT}/fifo_loopback.pyc" --emit=cpp \
  -o "${OUT}/fifo_default/fifo_loopback.cpp"
"${PYCC}" "${OUT}/fifo_loopback.pyc" --emit=cpp \
  -o "${OUT}/fifo_nopoll/fifo_loopback.cpp" --cpp-tick-nopoll
grep -q '_tick_input_' "${OUT}/fifo_nopoll/fifo_loopback.cpp"

CC_FLAGS=(-std=c++17 -O0)

"${CXX}" "${CC_FLAGS[@]}" -I"${OUT}/default" -I"${INC}" "${DRIVER}" -o "${OUT}/run_default"
"${CXX}" "${CC_FLAGS[@]}" -I"${OUT}/nopoll" -I"${INC}" "${DRIVER}" -o "${OUT}/run_nopoll"
"${CXX}" "${CC_FLAGS[@]}" -I"${OUT}/fifo_default" -I"${INC}" "${FIFO_DRIVER}" -o "${OUT}/run_fifo_default"
"${CXX}" "${CC_FLAGS[@]}" -I"${OUT}/fifo_nopoll" -I"${INC}" "${FIFO_DRIVER}" -o "${OUT}/run_fifo_nopoll"

default_out="$("${OUT}/run_default")"
nopoll_out="$("${OUT}/run_nopoll")"
if [[ "${default_out}" != "${nopoll_out}" ]]; then
  echo "fail: default and --cpp-tick-nopoll models disagree" >&2
  echo "default: ${default_out}" >&2
  echo "nopoll : ${nopoll_out}" >&2
  exit 1
fi

fifo_default_out="$("${OUT}/run_fifo_default")"
fifo_nopoll_out="$("${OUT}/run_fifo_nopoll")"
if [[ "${fifo_default_out}" != "${fifo_nopoll_out}" ]]; then
  echo "fail: FIFO dispatch differs between default and nopoll" >&2
  echo "default: ${fifo_default_out}" >&2
  echo "nopoll : ${fifo_nopoll_out}" >&2
  exit 1
fi
case "${fifo_default_out}" in
  fifo_count=1*) ;;
  *) echo "fail: FIFO repeated tick advanced state: ${fifo_default_out}" >&2; exit 1;;
esac

# Split emit must produce compilable translation units.
"${PYCC}" "${OUT}/tick_nopoll_instance.pyc" --emit=cpp \
  --out-dir "${OUT}/module" --cpp-split=module --cpp-tick-nopoll
for cpp in "${OUT}"/module/*.cpp; do
  "${CXX}" "${CC_FLAGS[@]}" -I"${OUT}/module" -I"${INC}" -c "${cpp}" -o /dev/null
done

# Flattened emit must still accept the flag.
"${PYCC}" "${OUT}/tick_nopoll_instance.pyc" --emit=cpp --flatten \
  -o "${OUT}/flatten.cpp" --cpp-tick-nopoll
test -s "${OUT}/flatten.cpp"

# Both instance-cache fallbacks must compile against the nopoll dispatch.
"${CXX}" "${CC_FLAGS[@]}" -DPYC_DISABLE_INSTANCE_EVAL_CACHE -DPYC_DISABLE_VERSIONED_INPUT_CACHE \
  -I"${OUT}/nopoll" -I"${INC}" "${DRIVER}" -o "${OUT}/run_nopoll_disabled"
disabled_out="$("${OUT}/run_nopoll_disabled")"
if [[ "${disabled_out}" != "${nopoll_out}" ]]; then
  echo "fail: disabled instance cache path disagrees: ${disabled_out}" >&2
  exit 1
fi

echo "ok tick_nopoll: ${default_out}"
echo "ok tick_nopoll fifo: ${fifo_default_out}"
