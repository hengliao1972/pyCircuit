#!/usr/bin/env bash
# sext regression: the sign fill must not clobber the word holding a word-top sign bit.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build_dir="$(mktemp -d)"
trap 'rm -rf "$build_dir"' EXIT

cxx="${CXX:-c++}"
source_file="${repo_root}/tests/runtime/test_bits_sext.cpp"

for include_dir in \
  "${repo_root}/runtime/cpp" \
  "${repo_root}/include/pyc/cpp" \
  "${repo_root}/include/cpp"; do
  include_name="${include_dir#${repo_root}/}"
  output_name="${include_name//\//_}"
  "${cxx}" -std=c++17 -Wall -Wextra -Werror \
    -I"${include_dir}" "${source_file}" \
    -o "${build_dir}/${output_name}"
  "${build_dir}/${output_name}"
done
