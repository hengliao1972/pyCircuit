#!/usr/bin/env bash
# Gate for the eval() entry port scan: a changed input port marks the combs
# that read it, so no comb keeps a snapshot of a port. The model must still
# settle a comb that also reads a wire driven later in the same eval().
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
OUT="${ROOT}/.pycircuit_out/gates/port_scan"

if [[ ! -x "${PYCC}" ]]; then
  echo "fail: pycc not built at ${PYCC}" >&2
  exit 1
fi

rm -rf "${OUT}"
mkdir -p "${OUT}"
"${PYCC}" "${ROOT}/compiler/mlir/test/Inputs/port_scan.mlir" \
  --emit=cpp --out-dir="${OUT}"

# The two input ports keep one snapshot each; the wire keeps a per-comb one.
test "$(grep -c '^  pyc::cpp::Wire<8> _pyc_port_in_[0-9]*{};' "${OUT}/PortScan.hpp")" -eq 2
test "$(grep -c '^  pyc::cpp::Wire<8> _pyc_comb_[0-9]*_input_[0-9]*{};' "${OUT}/PortScan.hpp")" -eq 1
test "$(grep -c 'if ([a-z] != _pyc_port_in_[0-9]*) {$' "${OUT}/PortScan.cpp")" -eq 2
test "$(grep -c 'const std::uint64_t _pyc_comb_guard = ' "${OUT}/PortScan.cpp")" -eq 1

cat > "${OUT}/main.cpp" <<'EOF'
#include "PortScan.hpp"
#include <cstdio>
int main() {
  pyc::gen::PortScan dut;
  for (unsigned a = 0; a < 4; ++a)
    for (unsigned b = 0; b < 4; ++b) {
      dut.a = pyc::cpp::Wire<8>({a});
      dut.b = pyc::cpp::Wire<8>({b});
      dut.step();
      const unsigned x = a ^ 7u;
      const unsigned y = x ^ b;
      if (dut.x != pyc::cpp::Wire<8>({x}) || dut.y != pyc::cpp::Wire<8>({y}) ||
          dut.z != pyc::cpp::Wire<8>({y ^ a})) {
        std::printf("fail: a=%u b=%u x=%u y=%u z=%u\n", a, b, dut.x.value(), dut.y.value(), dut.z.value());
        return 1;
      }
    }
  return 0;
}
EOF
g++ -std=c++20 -O1 -I "${OUT}" -I "${ROOT}/runtime" \
  "${OUT}/main.cpp" "${OUT}/PortScan.cpp" -o "${OUT}/run"
"${OUT}/run"

echo "port_scan_smoke: PASS"
