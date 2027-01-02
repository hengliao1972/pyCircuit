#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"

if [[ ! -x "$PYC_OPT" ]]; then
  echo "skip: pyc-opt not built at $PYC_OPT" >&2
  exit 0
fi

out="$ROOT/.pycircuit_out/gates/constant_state/out.mlir"
mkdir -p "$(dirname "$out")"
"$PYC_OPT" --pass-pipeline='builtin.module(func.func(pyc-select-fold,pyc-eliminate-dead-state))' \
  "$ROOT/compiler/mlir/test/constant_state.mlir" -o "$out"

python3 - "$out" <<'PY'
import re, sys
ir = open(sys.argv[1]).read()
regs = re.findall(r'pyc\.reg [^\n]+', ir)
assert len(regs) == 4, f'expected the live, waking, named and returned registers, got:\n{regs}'
assert any('pyc.name = "kept"' in r for r in regs), regs
assert 'pyc.mux' not in ir, ir
PY

echo "ok: constant_state gate passed"
