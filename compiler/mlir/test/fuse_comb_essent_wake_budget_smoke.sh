#!/usr/bin/env bash
# fuse_comb_essent_wake_budget_smoke.sh — gate for the ESSENT wake-set budget.
#
# Locks kEssentDefaultMaxWake (pyc/Transforms/Passes.h) as the default of
# pyc-fuse-comb's essent-max-wake, and the budget's binding semantics:
#   default      -> the 40-register chain is cut so no comb reads > 32 regs
#   max-wake=0   -> unlimited: one comb reads all 40
#   max-wake=40  -> the budget admits the whole chain
#   max-wake=20  -> cut evenly, no comb reads > 20
# Runs the text pipeline (pyc-opt) and the pycc path, so a default that is
# changed in only one of the three declaration sites fails here.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
INPUT="${ROOT}/compiler/mlir/test/Inputs/fuse_comb_essent_wake_budget.mlir"

if [[ ! -x "${PYC_OPT}" ]]; then
  echo "fail: build pyc-opt before running this gate" >&2
  exit 1
fi

# run <label> <pass-options> ; prints "<ncombs> <fan-in,...>" for the one func.
run() {
  "${PYC_OPT}" "${INPUT}" \
    --pass-pipeline="builtin.module(func.func(pyc-fuse-comb{$2}),pyc-check-comb-cycles)" |
    python3 -c '
import re, sys
ir = sys.stdin.read()
if "error" in ir:
    raise SystemExit("unexpected error:\n" + ir[:400])
defs = {m.group(1): m.group(2) for m in re.finditer(r"(%\d+) = (pyc\.\w+)", ir)}
regs = {v for v, o in defs.items() if o == "pyc.reg"}
fan = [sum(a in regs for a in re.findall(r"%\d+", m.group(1)))
       for m in re.finditer(r"pyc\.comb\s*\(([^)]*)\)", ir)]
print(len(fan), ",".join(map(str, sorted(fan))))
'
}

check() { # check <label> <expected "n f,f,.."> <actual>
  if [[ "$3" != "$2" ]]; then
    echo "fail($1): expected [$2], got [$3]" >&2
    exit 1
  fi
  echo "ok($1): $3"
}

# The default budget must cut the chain: 2 combs, the larger reading exactly
# the budget (32), the smaller the remaining 8.
check "default-budget" "2 8,32" "$(run default 'partition-mode=essent')"
# Unlimited: the whole 40-register MFFC is one partition.
check "unlimited" "1 40" "$(run unlimited 'partition-mode=essent essent-max-wake=0')"
# A budget at or above the fan-in does not bind.
check "budget-40" "1 40" "$(run b40 'partition-mode=essent essent-max-wake=40')"
# A tighter budget cuts the chain evenly and no comb exceeds it.
check "budget-20" "2 20,20" "$(run b20 'partition-mode=essent essent-max-wake=20')"

# The pycc CLI must carry the same default.  Emit C++ with no explicit budget
# and with the budget spelled as its default value: the two must be identical.
if [[ -x "${PYCC}" ]]; then
  OUT="${ROOT}/.pycircuit_out/gates/fuse_comb_essent_wake_budget"
  rm -rf "${OUT}"
  mkdir -p "${OUT}/default" "${OUT}/explicit"
  "${PYCC}" "${INPUT}" --emit=cpp --fuse-comb-partition=essent \
    --out-dir="${OUT}/default" >/dev/null 2>&1
  "${PYCC}" "${INPUT}" --emit=cpp --fuse-comb-partition=essent \
    --fuse-comb-essent-max-wake=32 --out-dir="${OUT}/explicit" >/dev/null 2>&1
  # Compare only the generated sources: the manifests carry the output path
  # and pass timing, which differ by construction.
  if ! diff -rq "${OUT}/default" "${OUT}/explicit" -x '*.json' >/dev/null; then
    echo "fail(pycc-default): --fuse-comb-essent-max-wake default is not 32" >&2
    diff -r "${OUT}/default" "${OUT}/explicit" >&2 | head -n 20 || true
    exit 1
  fi
  echo "ok(pycc-default): default emission == explicit --fuse-comb-essent-max-wake=32"
else
  echo "skip(pycc-default): pycc not built"
fi
