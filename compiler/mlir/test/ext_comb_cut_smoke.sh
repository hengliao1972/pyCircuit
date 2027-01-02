#!/usr/bin/env bash
# Gate for pyc.ext_module comb_cut: a declared input->output cut removes the
# same-tick edge, an undeclared feedback loop is still a combinational cycle.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
T="${ROOT}/compiler/mlir/test"

if [[ ! -x "${PYC_OPT}" ]]; then
  echo "fail: build pyc-opt before running this gate" >&2
  exit 1
fi

"${PYC_OPT}" "${T}/ext_comb_cut_verify.mlir" --split-input-file --verify-diagnostics -o /dev/null
"${PYC_OPT}" "${T}/Inputs/ext_comb_cut_feedback.mlir" --pyc-check-comb-cycles -o /dev/null
if "${PYC_OPT}" "${T}/Inputs/ext_comb_cut_feedback_loop.mlir" --pyc-check-comb-cycles -o /dev/null 2>/dev/null; then
  echo "fail: feedback without comb_cut must report a combinational cycle" >&2
  exit 1
fi

echo "ext_comb_cut_smoke: PASS"
