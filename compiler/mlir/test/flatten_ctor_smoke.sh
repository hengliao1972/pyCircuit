#!/usr/bin/env bash
# Gate smoke: flatten-mode C++ must explicitly construct its RegLoop members
# in front of the first add_lanes registration.
#
# Background: --flatten collapses every module into one class, so the model
# constructor becomes very large. A clang codegen bug silently drops the
# implicit default construction of the RegLoop/DelayLoop members in such
# constructors, leaving loop state uninitialized (registration then operates
# on garbage; with the diagnostic runtime it trips the rst/en invariant
# assert, otherwise it SIGSEGVs later). The emitter therefore emits an
# explicit placement re-construction ('new (&loop) T();') in front of every
# add_lanes statement; this smoke guards that emission.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
EXAMPLE_OUT="${ROOT}/.pycircuit_out/gates/flatten_ctor_smoke"

if [[ ! -x "${PYCC}" ]]; then
  echo "fail: pycc not built at ${PYCC}" >&2
  exit 1
fi
TOOLCHAIN_ROOT="$(cd -- "$(dirname -- "${PYCC}")/.." && pwd)"
RUNTIME_INCLUDE="${TOOLCHAIN_ROOT}/include"
if [[ ! -f "${RUNTIME_INCLUDE}/cpp/pyc_sim.hpp" ]]; then
  echo "fail: installed runtime headers missing under ${RUNTIME_INCLUDE}" >&2
  exit 1
fi

rm -rf "${EXAMPLE_OUT}"
mkdir -p "${EXAMPLE_OUT}"

# Small chained-register design: the lowered flatten output must carry
# RegLoop members (scalar regs lower into width-erased loop lanes).
export PYTHONPATH="${ROOT}/compiler/frontend:${PYTHONPATH:-}"
python3 - "${EXAMPLE_OUT}/flatten_chain.pyc" <<'PY'
import sys
from pathlib import Path

from pycircuit import CycleAwareCircuit, CycleAwareDomain, cas, compile_cycle_aware, mux, wire_of

STAGES = 8


def build(m: CycleAwareCircuit, domain: CycleAwareDomain, width: int = 8) -> None:
    enable = cas(domain, m.input("enable", width=1), cycle=0)
    stages = [domain.signal(width=width, reset_value=i, name=f"stage{i}") for i in range(STAGES)]
    m.output("tap", wire_of(stages[-1]))
    nxt = [mux(enable, stages[(i + 1) % STAGES], stages[i]) for i in range(STAGES)]
    domain.next()
    for i in range(STAGES):
        stages[i] <<= nxt[i]


circuit = compile_cycle_aware(build, name="flatten_chain", eager=True, width=8, hierarchical=True)
mlir = circuit._v5_design.emit_module_mlir_map()["flatten_chain"]
Path(sys.argv[1]).write_text(mlir, encoding="utf-8")
PY

"${PYCC}" "${EXAMPLE_OUT}/flatten_chain.pyc" \
  --emit=cpp \
  --flatten \
  --out-dir "${EXAMPLE_OUT}/cpp" \
  --cpp-split=module \
  --build-profile=dev-fast \
  >"${EXAMPLE_OUT}/pycc.stdout" 2>"${EXAMPLE_OUT}/pycc.stderr"

top_hpp="${EXAMPLE_OUT}/cpp/flatten_chain.hpp"
if [[ ! -f "${top_hpp}" ]]; then
  echo "fail: flatten emission missing ${top_hpp}" >&2
  cat "${EXAMPLE_OUT}/pycc.stderr" >&2
  exit 1
fi

# Design guard: the chain must actually lower into RegLoop members, otherwise
# this smoke no longer exercises the constructor emission under test.
if ! grep -q 'pyc::cpp::RegLoop reg_loop_' "${top_hpp}"; then
  echo "fail: flatten output has no RegLoop members; update the smoke design" >&2
  exit 1
fi

# Fix presence + ordering: every RegLoop registration must be preceded by an
# explicit placement re-construction of the loop member.
python3 - "${top_hpp}" <<'PY'
import re
import sys
from pathlib import Path

hpp = Path(sys.argv[1]).read_text(encoding="utf-8")
lines = hpp.splitlines()
placement, registration = [], []
for i, line in enumerate(lines, start=1):
    if re.search(r"new [(]&reg_loop_[0-9A-Za-z_]+[)] pyc::cpp::RegLoop[(][)];", line):
        placement.append(i)
    if re.search(r"reg_loop_[0-9A-Za-z_]+[.]add_lanes[(][{]", line):
        registration.append(i)
if not registration:
    raise SystemExit("fail: no reg_loop add_lanes registration in flatten ctor")
if not placement:
    raise SystemExit("fail: missing placement re-construction before add_lanes (fix regression)")
for reg_line in registration:
    if not [p for p in placement if p < reg_line]:
        raise SystemExit(f"fail: add_lanes at line {reg_line} has no placement re-construction before it")
print(f"ok: {len(placement)} placement constructions precede {len(registration)} registrations")
PY

# The generated flatten sources must compile with both host compilers; the
# clang pass exercises the very codegen path that dropped the member
# construction before the fix.
seen_clang=0
for cxx in clang++ g++; do
  if command -v "${cxx}" >/dev/null 2>&1; then
    while IFS= read -r src; do
      "${cxx}" -std=c++17 -c "${src}" -o /dev/null -I"${EXAMPLE_OUT}/cpp" -I"${RUNTIME_INCLUDE}"
    done < <(find "${EXAMPLE_OUT}/cpp" -name '*.cpp' -type f | sort)
    if [[ "${cxx}" == "clang++" ]]; then
      seen_clang=1
    fi
  fi
done
if [[ "${seen_clang}" -ne 1 ]]; then
  echo "fail: clang++ unavailable; flatten ctor codegen must be compiled with clang" >&2
  exit 1
fi

echo "ok: flatten ctor smoke passed"
