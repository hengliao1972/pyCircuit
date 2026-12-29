#!/usr/bin/env bash
# Gate for pyc-eliminate-dead-state: unobservable/self-updating/cyclic state
# and its dead cone are removed; observed/returned/asserted/memory-used state
# and live comb inputs survive.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
PIPE='builtin.module(func.func(pyc-eliminate-dead-state))'

if [[ ! -x "$PYC_OPT" ]]; then
  echo "skip: pyc-opt not built at $PYC_OPT" >&2
  exit 0
fi

out="$ROOT/.pycircuit_out/gates/eliminate_dead_state/out.mlir"
out2="$ROOT/.pycircuit_out/gates/eliminate_dead_state/out2.mlir"
mkdir -p "$(dirname "$out")"
"$PYC_OPT" --pass-pipeline="$PIPE" \
  "$ROOT/compiler/mlir/test/eliminate_dead_state.mlir" -o "$out"
"$PYC_OPT" --pass-pipeline="$PIPE" "$out" -o "$out2"
if ! diff -u "$out" "$out2" >/dev/null; then
  echo "fail: eliminate-dead-state is not idempotent" >&2
  diff -u "$out" "$out2" | head -40 >&2
  exit 1
fi

python3 - "$out" <<'PY'
import re, sys
ir = open(sys.argv[1]).read()

def body(name):
    m = re.search(r'func\.func @' + re.escape(name) + r'\b.*?\n  \}', ir, re.S)
    if not m:
        raise SystemExit(f'fail: missing function @{name}\n{ir}')
    return m.group(0)

def check(cond, msg):
    if not cond:
        raise SystemExit('fail: ' + msg)

for fn, absent in (
    ('dead_self_updating', ('pyc.reg', 'pyc.wire', 'pyc.assign', 'pyc.constant', 'pyc.concat', 'pyc.add', 'pyc.xor')),
    ('dead_cyclic_states', ('pyc.reg', 'pyc.wire', 'pyc.assign', 'pyc.constant')),
    ('dead_self_updating_delay', ('pyc.delay_line', 'pyc.delay_tap', 'pyc.reg', 'pyc.wire', 'pyc.assign', 'pyc.xor', 'pyc.constant')),
    ('dead_comb_with_state', ('pyc.reg', 'pyc.comb', 'pyc.wire', 'pyc.assign', 'pyc.constant', 'pyc.not')),
):
    b = body(fn)
    for op in absent:
        check(op not in b, f'{fn} kept {op}\n{b}')
    check('return' in b, f'{fn} lost return')

b = body('live_reg_keeps_init_cone')
for op in ('pyc.reg', 'pyc.concat', 'pyc.mux', 'pyc.wire', 'pyc.assign', 'pyc.not', 'pyc.add'):
    check(op in b, f'live_reg_keeps_init_cone lost {op}\n{b}')
check(b.count('pyc.reg ') == 1, f'live_reg_keeps_init_cone reg count\n{b}')

b = body('live_comb_keeps_input_state')
for op in ('pyc.reg', 'pyc.comb', 'pyc.constant', 'pyc.not', 'pyc.wire', 'pyc.assign', 'return'):
    check(op in b, f'live_comb_keeps_input_state lost {op}\n{b}')
check(b.count('pyc.reg ') == 1, f'live_comb_keeps_input_state reg count\n{b}')
check(b.count('pyc.comb') == 1, f'live_comb_keeps_input_state comb count\n{b}')

b = body('observed_state_kept')
check('pyc.reg' in b and 'pyc.alias' in b, f'observed_state_kept lost state or alias\n{b}')
check('pyc.name = "debug_tap"' in b, f'observed_state_kept lost alias name\n{b}')

b = body('observed_reg_direct')
check('pyc.reg' in b and 'pyc.constant' in b, f'observed_reg_direct lost state or init\n{b}')

b = body('assert_keeps_state')
for op in ('pyc.reg', 'pyc.wire', 'pyc.assign', 'pyc.or', 'pyc.assert'):
    check(op in b, f'assert_keeps_state lost {op}\n{b}')

b = body('mem_keeps_state')
for op in ('pyc.reg', 'pyc.wire', 'pyc.assign', 'pyc.not', 'pyc.async_mem_nm'):
    check(op in b, f'mem_keeps_state lost {op}\n{b}')

b = body('dead_pure_kept_obs')
for op, n in (('pyc.and', 1), ('pyc.or', 1), ('pyc.xor', 1), ('pyc.not', 1), ('pyc.zext', 1)):
    check(b.count(op + ' ') == n, f'dead_pure_kept_obs expected {n} {op}\n{b}')
for pat in ('pyc.name = "keep_me"', 'pyc.observable = true', 'pyc.probe = true',
            'pyc.trace = true', 'pyc.debug_keep = true'):
    check(pat in b, f'dead_pure_kept_obs lost attribute {pat}\n{b}')

b = body('dead_wire_alone')
check('pyc.wire' not in b and 'pyc.assign' not in b and 'pyc.not' not in b,
      f'dead_wire_alone kept dead logic\n{b}')
check(re.search(r'return %arg0 : i1', b), f'dead_wire_alone lost return\n{b}')

b = body('dead_comb_result_pruned')
check(re.search(r'pyc\.comb\(%arg0\) : \(i1\) -> i1', b),
      f'dead_comb_result_pruned did not prune comb operands/results\n{b}')
check('pyc.not' in b and 'pyc.and' not in b and 'pyc.or' not in b,
      f'dead_comb_result_pruned kept dead body ops\n{b}')

b = body('dead_state_into_comb_result')
for op in ('pyc.reg', 'pyc.wire', 'pyc.assign', 'pyc.and', 'pyc.constant'):
    check(op not in b, f'dead_state_into_comb_result kept {op}\n{b}')
check(re.search(r'pyc\.comb\(%arg2\) : \(i1\) -> i1', b),
      f'dead_state_into_comb_result did not prune comb to live input/result\n{b}')
check(b.count('pyc.not') == 1, f'dead_state_into_comb_result not count\n{b}')

b = body('observed_comb_keeps_results')
check('pyc.comb' in b and 'pyc.and' in b and 'pyc.not' in b,
      f'observed_comb_keeps_results lost comb or results\n{b}')
check('pyc.name = "keep_comb"' in b and '(i1) -> (i1, i1)' in b,
      f'observed_comb_keeps_results did not keep identity/results\n{b}')

b = body('dead_mem_pyc_constant_false')
check('pyc.async_mem_nm' not in b,
      f'dead_mem_pyc_constant_false kept memory with zero pyc.constant wvalid\n{b}')
PY

echo "ok: eliminate_dead_state gate passed"
