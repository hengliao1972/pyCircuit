#!/usr/bin/env bash
# Gate for expression simplification: one-hot decode -> compare, extract chains
# through extract/trunc/zext/concat/shli, and boundary patterns left intact.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
TEST="${ROOT}/compiler/mlir/test"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
CXX="${CXX:-c++}"
PIPE='builtin.module(func.func(pyc-comb-canonicalize))'

if [[ ! -x "${PYC_OPT}" || ! -x "${PYCC}" ]]; then
  echo "skip: pyc-opt/pycc not built at ${PYC_OPT}" >&2
  exit 0
fi

out="${ROOT}/.pycircuit_out/gates/expr_simplify/out.mlir"
mkdir -p "$(dirname "${out}")"
"${PYC_OPT}" --pass-pipeline="${PIPE}" "${ROOT}/compiler/mlir/test/expr_simplify.mlir" -o "${out}"

python3 - "${out}" <<'PY'
import collections, re, sys
ir = open(sys.argv[1]).read()
funcs = {}
for m in re.finditer(r'func\.func @([A-Za-z0-9_]+)\([^)]*\)[^{]*\{(.*?)\n  \}', ir, re.S):
    body = m.group(2)
    c = collections.Counter(re.findall(r'pyc\.([a-z_]+)', body))
    funcs[m.group(1)] = (body, c)

def expect(name, op, n):
    body, c = funcs[name]
    got = c[op]
    if got != n:
        raise SystemExit(f'fail: {name}: expected {n} pyc.{op}, got {got}\n{body}')

# Positive one-hot: all decoders and bit extracts become comparisons.
expect('onehot_positive', 'shl', 0)
expect('onehot_positive', 'extract', 0)
expect('onehot_positive', 'eq', 5)
# k < log2(base) and k out of range for the index width fold to zero.
expect('onehot_zero', 'shl', 0)
expect('onehot_zero', 'extract', 0)
expect('onehot_zero', 'eq', 0)
if 'pyc.constant 0 : i1' not in funcs['onehot_zero'][0]:
    raise SystemExit('fail: onehot_zero did not materialize i1 zero')
# Extract chains collapse; transients (trunc/zext/concat/shli) die.
body, c = funcs['extract_collapse']
for op in ('trunc', 'zext', 'concat', 'shli'):
    if c[op] != 0:
        raise SystemExit(f'fail: extract_collapse left pyc.{op}: {c[op]}')
if c['extract'] != 6:
    raise SystemExit(f'fail: extract_collapse expected 6 extracts, got {c["extract"]}\n{body}')
if 'lsb = 4 : i64, msb = 5 : i64' not in body or 'lsb = 2 : i64, msb = 4 : i64' not in body:
    raise SystemExit(f'fail: extract_collapse did not compose lsb offsets\n{body}')
if 'pyc.constant 0 : i2' not in body:
    raise SystemExit('fail: extract_collapse did not fold zero slices')
# Boundary shapes must stay untouched.
body, c = funcs['extract_negative']
for op, n in (('shl', 4), ('extract', 7), ('concat', 1), ('zext', 1), ('shli', 1), ('eq', 0)):
    if c[op] != n:
        raise SystemExit(f'fail: extract_negative expected {n} pyc.{op}, got {c[op]}\n{body}')
PY

# Exhaustively compare a generated model against an independent reference for
# the rewritten and boundary-preserved shapes.
TMP_DIR="$(mktemp -d /tmp/pyc-expr-simplify.XXXXXX)"
trap 'rm -rf "${TMP_DIR}"' EXIT
"${PYCC}" "${TEST}/expr_simplify_model.mlir" --emit=cpp -o "${TMP_DIR}/model.hpp" >/dev/null
"${CXX}" -std=c++20 -O1 -I"${ROOT}/runtime" \
  -DMODEL_HEADER="\"${TMP_DIR}/model.hpp\"" \
  "${TEST}/expr_simplify_model.cpp" -o "${TMP_DIR}/model"
"${TMP_DIR}/model" > "${TMP_DIR}/model.out"
grep -q '^vectors=32768 checksum=' "${TMP_DIR}/model.out"

echo "expr_simplify_smoke: PASS"
