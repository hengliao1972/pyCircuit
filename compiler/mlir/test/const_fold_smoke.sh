#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
TEST="${ROOT}/compiler/mlir/test"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
PIPE='builtin.module(func.func(pyc-comb-canonicalize))'

if [[ ! -x "${PYC_OPT}" ]]; then
  echo "skip: pyc-opt not built at ${PYC_OPT}" >&2
  exit 0
fi

out="${ROOT}/.pycircuit_out/gates/const_fold/out.mlir"
mkdir -p "$(dirname "${out}")"
"${PYC_OPT}" --pass-pipeline="${PIPE}" "${TEST}/const_fold.mlir" -o "${out}"

python3 - "${out}" <<'PY'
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

b = body('shift_const')
check(not re.search(r'pyc\.(shl|lshr|ashr)\b', b), f'shift_const kept dynamic shift\n{b}')
for value in (129, 16, 240, 255):
    check(f'pyc.constant {value} : i8' in b, f'shift_const missing constant {value}\n{b}')

b = body('shift_zero')
check(not re.search(r'pyc\.(shl|lshr|ashr|shli|lshri|ashri)\b', b), f'shift_zero kept shift\n{b}')
check('pyc.constant 255 : i8' in b, f'shift_zero missing all-ones result\n{b}')

b = body('shift_norm')
check(not re.search(r'pyc\.(shl|lshr|ashr)\b', b), f'shift_norm kept dynamic shift\n{b}')
check(b.count('pyc.shli ') == 1, f'shift_norm expected one shli\n{b}')
check(b.count('pyc.lshri ') == 1, f'shift_norm expected one lshri\n{b}')
check(b.count('pyc.ashri ') == 2, f'shift_norm expected two ashri\n{b}')
check('amount = 3 : i64' in b and 'amount = 7 : i64' in b, f'shift_norm lost immediate amounts\n{b}')

b = body('shift_wide_amount')
check(b.count('pyc.shl ') == 1 and 'pyc.shli' not in b, f'shift_wide_amount was folded\n{b}')
check('4294967296 : i33' in b, f'shift_wide_amount lost wide constant\n{b}')

b = body('select_fold')
check('pyc.prio_select' not in b and 'pyc.indexed_select' not in b,
      f'select_fold kept select\n{b}')
check('pyc.constant 5 : i4' in b and 'pyc.constant 7 : i4' in b,
      f'select_fold lost selected constants\n{b}')

b = body('select_observed')
check(b.count('pyc.prio_select ') == 1 and 'pyc.name = "keep"' in b,
      f'select_observed folded observed select\n{b}')

b = body('select_indexed_oob_lo')
check(b.count('pyc.indexed_select ') == 1,
      f'select_indexed_oob_lo folded out-of-range keys\n{b}')

b = body('select_indexed_empty')
check('pyc.indexed_select' not in b, f'select_indexed_empty kept select\n{b}')
check('return %arg0 : i4' in b, f'select_indexed_empty did not return default\n{b}')

b = body('compare_fold')
check(not re.search(r'pyc\.(ult|slt)\b', b), f'compare_fold kept compare\n{b}')
check('return %0, %0, %0, %0, %1 : i1, i1, i1, i1, i1' in b,
      f'compare_fold returned unexpected values\n{b}')

b = body('rem_self')
check(not re.search(r'pyc\.(urem|srem)\b', b), f'rem_self kept rem\n{b}')
check('pyc.constant 0 : i8' in b, f'rem_self missing zero\n{b}')
PY

if [[ -x "${PYCC}" ]]; then
  tmp="$(mktemp -d)"
  trap 'rm -rf "${tmp}"' EXIT
  "${PYCC}" "${TEST}/const_fold_pipeline.mlir" --emit=none -o /dev/null \
    --dump-pass-ir="${tmp}/ir" --dump-pass-ir-phase=after \
    --dump-pass-ir-filter=fuse-comb >/dev/null 2>&1
  dump="$(ls "${tmp}"/ir/*fuse-comb*.mlir | head -1)"
  if grep -Eq 'pyc\.shl[ (]' "${dump}"; then
    echo "fail: fuse-comb ran before constant shift normalization" >&2
    cat "${dump}" >&2
    exit 1
  fi
  if ! grep -q 'pyc.shli ' "${dump}"; then
    echo "fail: fuse-comb dump lost normalized shli" >&2
    cat "${dump}" >&2
    exit 1
  fi
fi

echo "const_fold_smoke: PASS"
