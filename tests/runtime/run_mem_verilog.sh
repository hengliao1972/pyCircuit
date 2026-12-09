#!/usr/bin/env bash
set -euo pipefail
repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build_dir="$(mktemp -d)"
trap 'rm -rf "$build_dir"' EXIT
"${IVERILOG:-iverilog}" -g2012 -o "$build_dir/t" \
  "$repo_root/runtime/verilog/pyc_async_mem_nm.v" \
  "$repo_root/runtime/verilog/pyc_sync_mem_nm.v" \
  "$repo_root/tests/runtime/test_mem_verilog.sv"
"$build_dir/t"
echo "memory Verilog model tests passed"
