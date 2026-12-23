#!/usr/bin/env bash
# Gate for deep combinational chains in clock-domain and comb-dependency analyzers.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
OUT="${ROOT}/.pycircuit_out/gates/clock_domain_deep_chain"

if [[ ! -x "${PYC_OPT}" ]]; then
  echo "fail: pyc-opt not built at ${PYC_OPT}" >&2
  exit 1
fi

rm -rf "${OUT}"
mkdir -p "${OUT}"
INPUT="${OUT}/deep_chain.mlir"

python3 - "${INPUT}" <<'PY'
from pathlib import Path
import sys

n = 20000
attrs = (
    'arg_names = ["clk", "rst", "d"], result_names = ["out"], '
    'pyc.kind = "module", pyc.inline = "false", pyc.params = "{}", '
    'pyc.struct.metrics = "{}", pyc.struct.collections = "[]", '
    'pyc.value_param_types = [], pyc.value_params = []'
)
lines = [
    'module attributes {pyc.top = @top, pyc.frontend.contract = "pycircuit"} {',
    f'  func.func @deep(%clk: !pyc.clock, %rst: !pyc.reset, %d: i1) -> i1 attributes {{{attrs}}} {{',
    '    %en = pyc.constant 1 : i1',
    '    %init = pyc.constant 0 : i1',
    '    %v0 = pyc.alias %d : i1',
]
for i in range(1, n):
    lines.append(f'    %v{i} = pyc.alias %v{i - 1} : i1')
lines += [
    f'    %q = pyc.reg %clk, %rst, %en, %v{n - 1}, %init : i1',
    '    return %q : i1',
    '  }',
    f'  func.func @top(%clk: !pyc.clock, %rst: !pyc.reset, %d: i1) -> i1 attributes {{{attrs}}} {{',
    '    %r = pyc.instance %clk, %rst, %d {callee = @deep, name = "u_deep"} : (!pyc.clock, !pyc.reset, i1) -> i1',
    '    return %r : i1',
    '  }',
    '}',
]
Path(sys.argv[1]).write_text('\n'.join(lines) + '\n', encoding='utf-8')
PY

"${PYC_OPT}" --pass-pipeline='builtin.module(pyc-check-clock-domains,pyc-check-comb-cycles)' \
  "${INPUT}" -o "${OUT}/out.mlir"
echo "clock_domain_deep_chain_smoke: PASS"

