#!/usr/bin/env bash
# Gate: GSIM supernode partitioning pre-groups sole consumers, sole
# predecessors and same-predecessor siblings, caps supernode size, and emits
# an acyclic topological comb order; the default signature mode is unchanged.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
INPUT="${ROOT}/compiler/mlir/test/Inputs/fuse_comb_gsim.mlir"
ACYCLIC="${ROOT}/compiler/mlir/test/Inputs/fuse_comb_gsim_acyclic.mlir"

if [[ ! -x "${PYC_OPT}" ]]; then
  echo "fail: build pyc-opt before running this gate" >&2
  exit 1
fi

tmp="$(mktemp -d)"
trap 'rm -rf "${tmp}"' EXIT

gsim_pipe='builtin.module(func.func(pyc-fuse-comb{partition-mode=gsim max-supernode-size=4}),pyc-check-comb-cycles)'
"${PYC_OPT}" "${INPUT}" --pass-pipeline="${gsim_pipe}" > "${tmp}/gsim.mlir"
python3 - "${tmp}/gsim.mlir" <<'PY'
import re
import sys

ir = open(sys.argv[1], encoding="utf-8").read()
combs = re.findall(r"= pyc\.comb\(([^)]*)\)[^\n]*\n(.*?)\n    \}", ir, re.S)
if len(combs) != 6:
    raise SystemExit(f"fail: expected latch + 5 supernodes, got {len(combs)}\n{ir}")
kinds = []
for _, body in combs:
    ops = re.findall(r"= pyc\.(\w+)", body)
    if len(ops) > 4:
        raise SystemExit(f"fail: supernode exceeds max size 4: {ops}\n{ir}")
    kinds.append(sorted(ops))
expected = sorted([[], ["and", "or"], ["not", "xor"], ["and", "xor"],
                   ["not"] * 4, ["not"] * 4])
if sorted(kinds) != expected:
    raise SystemExit(f"fail: pre-grouping rules or size cap wrong: {kinds}\n{ir}")

defined = set()
in_body = False
for line in ir.splitlines():
    if line.startswith("  func.func"):
        in_body = True
        defined |= set(re.findall(r"%arg\d+", line.split("->")[0]))
        continue
    if not in_body:
        continue
    if line == "  }":
        break
    if not line.startswith("    ") or line.startswith("     "):
        continue
    text = line.strip()
    if not text.startswith("%"):
        continue
    lhs, rest = text.split("=", 1)
    match = re.match(r"^(%\w+)(?::(\d+))?", lhs.strip())
    name = match.group(1)
    count = int(match.group(2)) if match.group(2) else 1
    for ref in re.findall(r"%\w+(?:#\d+)?", rest):
        if ref not in defined:
            raise SystemExit(f"fail: comb input {ref} not defined before use\n{ir}")
    if count > 1:
        served = set()
        for i in range(count):
            served.add(f"{name}#{i}")
        defined |= served
    else:
        defined.add(name)
PY

"${PYC_OPT}" "${INPUT}" --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=signature}))' > "${tmp}/sig.mlir"
python3 - "${tmp}/sig.mlir" <<'PY'
import re
import sys

ir = open(sys.argv[1], encoding="utf-8").read()
combs = re.findall(r"= pyc\.comb\(([^)]*)\)[^\n]*\n(.*?)\n    \}", ir, re.S)
sizes = [len(re.findall(r"= pyc\.(\w+)", body)) for _, body in combs]
if len(combs) != 5 or max(sizes) != 8:
    raise SystemExit(f"fail: signature mode no longer keeps the 8-op chain\n{ir}")
PY
"${PYC_OPT}" "${INPUT}" --pyc-fuse-comb > "${tmp}/default.mlir"
cmp "${tmp}/default.mlir" "${tmp}/sig.mlir"

"${PYC_OPT}" "${ACYCLIC}" --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=gsim max-supernode-size=3}),pyc-check-comb-cycles)' > "${tmp}/acyclic.mlir"
python3 - "${tmp}/acyclic.mlir" <<'PY'
import re
import sys

ir = open(sys.argv[1], encoding="utf-8").read()
combs = re.findall(r"= pyc\.comb\(([^)]*)\)[^\n]*\n(.*?)\n    \}", ir, re.S)
if len(combs) < 2:
    raise SystemExit(f"fail: expected supernodes for crossing branches\n{ir}")
for _, body in combs:
    ops = re.findall(r"= pyc\.(\w+)", body)
    if len(ops) > 3:
        raise SystemExit(f"fail: supernode exceeds max size 3: {ops}\n{ir}")
PY

if "${PYC_OPT}" "${INPUT}" --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=bogus}))' > /dev/null 2> "${tmp}/badmode.err"; then
  echo "fail: pyc-fuse-comb accepted an invalid partition mode" >&2
  exit 1
fi
grep -q "invalid pyc-fuse-comb partition-mode" "${tmp}/badmode.err"
if "${PYC_OPT}" "${INPUT}" --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=gsim max-supernode-size=0}))' > /dev/null 2> "${tmp}/badsize.err"; then
  echo "fail: pyc-fuse-comb accepted max-supernode-size=0" >&2
  exit 1
fi
grep -q "max-supernode-size must be positive" "${tmp}/badsize.err"

if [[ -x "${PYCC}" ]]; then
  "${PYCC}" "${ROOT}/compiler/mlir/test/Inputs/comb_dirty_scheduler.mlir" \
    --emit=none --fuse-comb-partition=gsim --fuse-comb-max-size=4 \
    > "${tmp}/pycc.out" 2>&1
  grep -q 'fuse_comb=on' "${tmp}/pycc.out"
  if "${PYCC}" "${ROOT}/compiler/mlir/test/Inputs/comb_dirty_scheduler.mlir" \
      --emit=none --fuse-comb-partition=bogus > "${tmp}/pycc_bad.out" 2> "${tmp}/pycc_bad.err"; then
    echo "fail: pycc accepted an invalid fuse-comb partition mode" >&2
    exit 1
  fi
  grep -q "invalid pyc-fuse-comb partition-mode" "${tmp}/pycc_bad.err"
fi

echo "fuse_comb_gsim_smoke: PASS"
