#!/usr/bin/env bash
# Gate for pyc-flatten-instances: after inlining every pyc.instance callsite,
# all non-top function definitions must become private so the following
# symbol-dce drops orphan public module roots as well as inlined templates.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
INPUT="${ROOT}/compiler/mlir/test/Inputs/flatten_prune.mlir"
OUT="${ROOT}/.pycircuit_out/gates/flatten_prune"

if [[ ! -x "${PYC_OPT}" || ! -x "${PYCC}" ]]; then
  echo "skip: pyc-opt/pycc not built at ${PYC_OPT} / ${PYCC}" >&2
  exit 0
fi

rm -rf "${OUT}"
mkdir -p "${OUT}"

"${PYC_OPT}" "${INPUT}" --pyc-flatten-instances -o "${OUT}/flatten.mlir"

if grep -q 'pyc.instance' "${OUT}/flatten.mlir"; then
  echo "fail: flatten-instances left pyc.instance ops behind" >&2
  exit 1
fi
if ! grep -Eq '^[[:space:]]*func\.func @top\(' "${OUT}/flatten.mlir"; then
  echo "fail: flatten-instances must keep the pyc.top function public" >&2
  exit 1
fi
for fn in child orphan; do
  if ! grep -Eq "^[[:space:]]*func\.func private @${fn}\\(" "${OUT}/flatten.mlir"; then
    echo "fail: flatten-instances did not mark non-top function @${fn} private" >&2
    exit 1
  fi
done

# End-to-end: symbol-dce must drop both the inlined callee and the orphan root.
"${PYCC}" "${INPUT}" --emit=verilog --flatten -o "${OUT}/flat.v" \
  >"${OUT}/pycc.stdout" 2>"${OUT}/pycc.stderr"
if [[ "$(grep -c '^module ' "${OUT}/flat.v")" != "1" ]]; then
  echo "fail: flattened Verilog must emit only the top module" >&2
  grep -n '^module ' "${OUT}/flat.v" >&2 || true
  exit 1
fi
if ! grep -q '^module top (' "${OUT}/flat.v"; then
  echo "fail: flattened Verilog is missing the top module" >&2
  exit 1
fi

echo "flatten_prune_smoke: PASS"
