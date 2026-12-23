#!/usr/bin/env bash
# Gate for the pyc.async_mem_nm / pyc.sync_mem_nm verifiers and init metadata.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
FILECHECK_BIN="${FILECHECK:-$(command -v FileCheck || command -v FileCheck-19 || true)}"
if [[ -z "${FILECHECK_BIN}" ]]; then
  FILECHECK_BIN="$(ls -1v /usr/lib/llvm-*/bin/FileCheck /usr/bin/FileCheck-19 /opt/llvm19/bin/FileCheck 2>/dev/null | tail -1)" || true
fi

if [[ ! -x "${PYC_OPT}" ]]; then
  echo "fail: build pyc-opt before running this gate" >&2
  exit 1
fi
if [[ -z "${FILECHECK_BIN}" || ! -x "${FILECHECK_BIN}" ]]; then
  echo "fail: FileCheck not found (install any llvm package or set FILECHECK)" >&2
  exit 1
fi

TMP_DIR="$(mktemp -d /tmp/pyc-mem-nm.XXXXXX)"
trap 'rm -rf "${TMP_DIR}"' EXIT

"${PYC_OPT}" "${ROOT}/compiler/mlir/test/async_mem_nm_verify.mlir" \
  --split-input-file --verify-diagnostics -o /dev/null

"${PYC_OPT}" "${ROOT}/compiler/mlir/test/async_mem_nm_dead_state.mlir" \
  --pass-pipeline='builtin.module(func.func(pyc-eliminate-dead-state))' \
  -o "${TMP_DIR}/dead-state.mlir"

"${FILECHECK_BIN}" "${ROOT}/compiler/mlir/test/async_mem_nm_dead_state.mlir" \
  --check-prefix=KEEP --input-file="${TMP_DIR}/dead-state.mlir"
"${FILECHECK_BIN}" "${ROOT}/compiler/mlir/test/async_mem_nm_dead_state.mlir" \
  --check-prefix=DROP --input-file="${TMP_DIR}/dead-state.mlir"

echo "mem_nm_verify_smoke: PASS"
