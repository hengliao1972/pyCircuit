#!/usr/bin/env bash
# Gates for pyc-select-fold: contiguous eq-key chains fold to
# pyc.indexed_select, generic when-chains fold to pyc.prio_select with the
# tail (highest priority) as the first condition operand.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
PIPE='builtin.module(func.func(pyc-select-fold))'

if [[ ! -x "$PYC_OPT" ]]; then
  echo "skip: pyc-opt not built at $PYC_OPT" >&2
  exit 0
fi

out="$ROOT/.pycircuit_out/gates/select_fold/out_select_fold.mlir"
mkdir -p "$(dirname "$out")"
"$PYC_OPT" --pass-pipeline="$PIPE" \
  "$ROOT/compiler/mlir/test/select_fold.mlir" -o "$out"

if grep -q "pyc.mux" "$out"; then
  echo "fail: mux spines were not folded" >&2
  exit 1
fi
if ! grep -q "pyc.indexed_select" "$out"; then
  echo "fail: contiguous eq-key chain did not fold to indexed_select" >&2
  exit 1
fi
if ! grep -qF 'pyc.prio_select %0, [%arg2, %arg1]' "$out"; then
  echo "fail: prio_select condition order must be tail-first" >&2
  exit 1
fi
if ! grep -q 'pyc.not' "$out"; then
  echo "fail: true-arm chain did not fold with a negated condition" >&2
  exit 1
fi
# Shared-suffix chain: a mux with an outside user cuts the spine, giving two
# chained indexed_selects (the second based on the first, lo = 2).
shared_out="$ROOT/.pycircuit_out/gates/select_fold/out_select_fold_shared.mlir"
"$PYC_OPT" --pass-pipeline="$PIPE" \
  "$ROOT/compiler/mlir/test/select_fold_shared.mlir" -o "$shared_out"
if grep -q "pyc.mux" "$shared_out"; then
  echo "fail: shared-suffix chain was not fully folded" >&2
  exit 1
fi
n_idx=$(grep -c "pyc.indexed_select" "$shared_out" || true)
if [[ "$n_idx" != "2" ]]; then
  echo "fail: shared-suffix chain must fold to exactly 2 indexed_select (got $n_idx)" >&2
  exit 1
fi
if ! grep -q "lo = 2" "$shared_out"; then
  echo "fail: outer indexed_select of shared-suffix chain must start at lo = 2" >&2
  exit 1
fi

# Unordered keys (1, 0, 2): not a contiguous run, so it must stay a
# prio_select and must not become an indexed_select table.
unord_out="$ROOT/.pycircuit_out/gates/select_fold/out_select_fold_unordered.mlir"
"$PYC_OPT" --pass-pipeline="$PIPE" \
  "$ROOT/compiler/mlir/test/select_fold_unordered.mlir" -o "$unord_out"
if grep -q "pyc.mux" "$unord_out"; then
  echo "fail: unordered-key chain was not folded" >&2
  exit 1
fi
if grep -q "pyc.indexed_select" "$unord_out"; then
  echo "fail: unordered-key chain must not fold to indexed_select" >&2
  exit 1
fi
if ! grep -Eq 'pyc.prio_select %[0-9]+, \[%[0-9]+, %[0-9]+, %[0-9]+\], \[%[0-9]+, %[0-9]+, %[0-9]+\]' "$unord_out"; then
  echo "fail: unordered-key chain must fold to a 3-way prio_select" >&2
  exit 1
fi

# A cut that leaves one step keeps that plain two-way mux: a select only
# replaces a segment with at least two conditions.
pair_out="$ROOT/.pycircuit_out/gates/select_fold/out_select_fold_pair.mlir"
"$PYC_OPT" --pass-pipeline="$PIPE" \
  "$ROOT/compiler/mlir/test/select_fold_pair.mlir" -o "$pair_out"
n_mux=$(grep -c "pyc.mux" "$pair_out" || true)
if [[ "$n_mux" != "2" ]]; then
  echo "fail: one-step segments must stay as pyc.mux (got $n_mux mux)" >&2
  exit 1
fi
if ! grep -Eq 'pyc.indexed_select %[A-Za-z0-9]+, %[0-9]+, \[%[0-9]+, %[0-9]+, %[0-9]+\] \{lo = 0 : i64\}' "$pair_out"; then
  echo "fail: inner steps of the cut eq-key chain must fold to a 3-arm indexed_select" >&2
  exit 1
fi
if ! grep -Eq 'pyc.prio_select %[0-9]+, \[%arg[0-9]+, %arg[0-9]+, %arg[0-9]+\], \[%[0-9]+, %[0-9]+, %[0-9]+\]' "$pair_out"; then
  echo "fail: inner steps of the cut when-chain must fold to a 3-way prio_select" >&2
  exit 1
fi

# Shorted selects: constant index/OOB, all-default arms, duplicate or
# constant priority conditions fold to values or plain mux.
shorted_out="$ROOT/.pycircuit_out/gates/select_fold/out_select_fold_shorted.mlir"
"$PYC_OPT" --pass-pipeline="$PIPE" \
  "$ROOT/compiler/mlir/test/select_fold_shorted.mlir" -o "$shorted_out"
if grep -Eq 'pyc\.(prio|indexed)_select' "$shorted_out"; then
  echo "fail: shorted select was not folded ($shorted_out)" >&2
  exit 1
fi
n_mux=$(grep -c "pyc.mux" "$shorted_out" || true)
if [[ "$n_mux" != "2" ]]; then
  echo "fail: shorted prio_select must fold to two plain mux (got $n_mux)" >&2
  exit 1
fi
if ! grep -q 'pyc.add %arg1, %arg3' "$shorted_out"; then
  echo "fail: shorted indexed_select arms/default did not fold to a/d" >&2
  exit 1
fi
if ! grep -q 'return %arg2 : i4' "$shorted_out"; then
  echo "fail: out-of-range constant indexed_select did not fold to default" >&2
  exit 1
fi

# No select may carry a single-element list anywhere.
for f in "$out" "$shared_out" "$unord_out" "$pair_out"; do
  if grep -E 'pyc\.(prio|indexed)_select .*\[[^],]*\]' "$f" >/dev/null; then
    echo "fail: two-way choice must stay a pyc.mux, not a one-element select ($f)" >&2
    exit 1
  fi
done

echo "ok: select_fold gates passed"
