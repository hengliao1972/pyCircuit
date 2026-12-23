#!/usr/bin/env bash
# Early-out gate at the top of eval_comb_pass() in the partial-schedule
# branch of the C++ emitter (hasFullTopo == false, blockOrder == false).
#
# When every statement eval_comb_pass() emits is the guarded dispatch of a
# comb in one dirty word, the whole pass is dead whenever that word is
# clean. The emitter then opens it with
#     if (_pyc_comb_dirty.wordClean(0u)) return;
# and one probe replaces walking every guard. On Rocket (35 guarded combs,
# word 0 only) the word is clean on 62.5% of the 5.4 calls per cycle.
#
# The gate must be absent whenever the pass has anything else to run: a
# plain wire op, a comb polled inside the pass, an assert or the
# block-order loop all execute regardless of dirty state.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/install/bin/pycc}"
OUT="${PYC_EVAL_COMB_PASS_GATE_OUT:-${ROOT}/.pycircuit_out/gates/eval_comb_pass_gate}"
INPUT="${ROOT}/compiler/mlir/test/Inputs/eval_comb_pass_gate.mlir"
INC="${ROOT}/.pycircuit_out/toolchain/install/include"

rm -rf "${OUT}"
mkdir -p "${OUT}"

# --- 1. The Rocket shape: gate present, simulation unchanged ---------------
"${PYCC}" "${INPUT}" --emit=cpp --logic-depth=256 --fuse-comb-partition=essent \
  -o "${OUT}/eval_comb_pass_gate.cpp"

python3 - "${OUT}/eval_comb_pass_gate.cpp" <<'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()
m = re.search(r"^struct CombPassGate \{\n(.*?)^\};", text, re.S | re.M)
if not m:
    raise SystemExit("struct CombPassGate not found")
body = m.group(1)

mm = re.search(r"^  inline void eval_comb_pass\(\) \{\n", body, re.M)
if not mm:
    raise SystemExit("fixture must emit eval_comb_pass")
depth, i = 1, mm.end()
while depth:
    c = body[i]
    depth += (c == "{") - (c == "}")
    i += 1
pass_body = body[mm.end():i - 1]
lines = [l for l in pass_body.split("\n") if l.strip()]

# Branch precondition: not the block-order loop.
if re.search(r"for \(unsigned _pyc_iter", pass_body):
    raise SystemExit("fixture drifted into the block-order branch")

# The gate is the first statement of the pass.
if not lines[0].strip() == "if (_pyc_comb_dirty.wordClean(0u)) return;":
    raise SystemExit(f"gate missing at the top of eval_comb_pass(): first line is {lines[0]!r}")

# Every dispatch in the pass is a guarded one: nothing runs unconditionally.
if re.search(r"^    eval_comb_\d+\(\);$", pass_body, re.M):
    raise SystemExit("an unconditional eval_comb_N() remains inside eval_comb_pass()")
for stmt in re.findall(r"_pyc_comb_dirty\.(?:test|take)\((\d+)u\)", pass_body):
    if int(stmt) // 64 != 0:
        raise SystemExit(f"gate covers word 0 but dispatches comb {stmt} in another word")

# The hoisted port relay ran once at eval() entry, before the first pass.
ev = re.search(r"^  void eval\(\) \{\n", body, re.M)
depth, i = 1, ev.end()
while depth:
    c = body[i]
    depth += (c == "{") - (c == "}")
    i += 1
eval_body = body[ev.end():i - 1]
kinds = ["relay" if x.startswith("eval_comb_0") else "pass"
         for x in re.findall(r"eval_comb_0\(\);|eval_comb_pass\(\);", eval_body)]
if kinds.index("relay") > kinds.index("pass"):
    raise SystemExit(f"port relay must run before the first eval_comb_pass(): {kinds}")

print("eval_comb_pass_gate: structure ok")
PY

"${CXX:-c++}" -std=c++17 -O0 -I"${OUT}" -I"${INC}" \
  -o "${OUT}/eval_comb_pass_gate" \
  "${ROOT}/compiler/mlir/test/Inputs/eval_comb_pass_gate_driver.cpp"

# Golden lines captured from the emitter before the gate existed (HEAD of
# the once-per-eval work), one per eval mode. The two differ in b: the SCC
# worklist path (PYC_SIM_FAST=1) settles the wire one call later than the
# fixpoint fallback here. That is a property of the SCC path, not of this
# gate; the gate must keep each mode byte-identical to its own golden.
want0='cycles=64 checksum=89499 relay_last=187 o_last=107 b_last=224 konst_last=7'
want1='cycles=64 checksum=87931 relay_last=187 o_last=107 b_last=217 konst_last=7'
for mode in 0 1; do
  out="$(PYC_SIM_FAST="${mode}" "${OUT}/eval_comb_pass_gate" | grep -v '^T ')"
  want="${want0}"; [[ "${mode}" == 1 ]] && want="${want1}"
  if [[ "${out}" != "${want}" ]]; then
    echo "fail: PYC_SIM_FAST=${mode} model output changed" >&2
    echo "got:  ${out}" >&2
    echo "want: ${want}" >&2
    exit 1
  fi
done
echo "eval_comb_pass_gate: simulation ok (both eval modes)"

# --- 2. A polled comb inside the pass disables the gate --------------------
# eval_once_per_eval.mlir keeps a comb polled inside the pass (%b reads the
# bare port %k), so its pass must start without the gate.
"${PYCC}" "${ROOT}/compiler/mlir/test/Inputs/eval_once_per_eval.mlir" \
  --emit=cpp --logic-depth=256 -o "${OUT}/polled.cpp"
if grep -q 'wordClean([0-9]*u)) return;' "${OUT}/polled.cpp"; then
  echo "fail: gate emitted although eval_comb_pass() polls a comb" >&2
  exit 1
fi

# --- 3. The block-order loop disables the gate ----------------------------
# The same fixture under the signature partitioner folds the relay into the
# wire reader, which leaves a comb cycle and the block-order fixpoint loop.
# That loop must keep running its unconditional work: no gate.
"${PYCC}" "${INPUT}" --emit=cpp --logic-depth=256 --fuse-comb-partition=signature \
  -o "${OUT}/blockorder.cpp"
if ! grep -q 'for (unsigned _pyc_iter' "${OUT}/blockorder.cpp"; then
  echo "fail: fixture drifted; signature partitioner no longer yields the block-order loop" >&2
  exit 1
fi
if grep -q 'wordClean([0-9]*u)) return;' "${OUT}/blockorder.cpp"; then
  echo "fail: gate emitted into the block-order fixpoint loop" >&2
  exit 1
fi

echo "ok: eval_comb_pass early-out gate"
