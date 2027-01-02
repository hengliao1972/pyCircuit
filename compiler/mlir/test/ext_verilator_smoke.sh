#!/usr/bin/env bash
# Gate: Verilog-only ext modules build through Verilator and match on the C++ backend.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "${OUT}"' EXIT
export PYTHONPATH="${ROOT}/compiler/frontend${PYTHONPATH:+:${PYTHONPATH}}"

if ! command -v verilator >/dev/null 2>&1; then
  echo "ext_verilator_smoke: SKIP (verilator not found)"
  exit 0
fi

mkdir "${OUT}/nested"
cp -r "${ROOT}/designs/examples/ext_acc128_vl/ext" "${ROOT}/compiler/mlir/test/Inputs/ext_negedge" "${ROOT}/compiler/mlir/test/Inputs/tb_ext_nested_clock.py" "${OUT}/nested/"

for d in "${ROOT}/designs/examples/ext_dct8_vl/tb_ext_dct8" "${ROOT}/designs/examples/ext_acc128_vl/tb_ext_acc128" "${OUT}/nested/tb_ext_nested_clock"; do
  python3 -m pycircuit.cli build "${d}.py" --out-dir "${OUT}/${d##*/}" --target cpp --jobs 8 >/dev/null
  "${OUT}/${d##*/}/cpp_build/build/pyc_tb" 2>&1 | grep -qx OK
done

echo "ext_verilator_smoke: PASS"
