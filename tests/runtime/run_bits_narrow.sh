#!/usr/bin/env bash
# Bits<W> with W <= 8 stores one byte (PYC_BITS_NARROW=1, default); the wide
# layout (=0) must stay behaviourally identical.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build_dir="$(mktemp -d)"
trap 'rm -rf "$build_dir"' EXIT

cxx="${CXX:-c++}"
src="${repo_root}/tests/runtime/test_bits_narrow.cpp"

for include_dir in \
  "${repo_root}/runtime/cpp" \
  "${repo_root}/include/pyc/cpp" \
  "${repo_root}/include/cpp"; do
  include_name="${include_dir#${repo_root}/}"
  for narrow in 1 0; do
    out="${build_dir}/${include_name//\//_}_n${narrow}"
    "${cxx}" -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined \
      -DPYC_BITS_NARROW=${narrow} -I"${include_dir}" "${src}" -o "${out}"
    "${out}" >/dev/null
  done
done

echo "bits narrow runtime tests passed"
