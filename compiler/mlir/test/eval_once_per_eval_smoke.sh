#!/usr/bin/env bash
# Once-per-eval hoisting in the partial-schedule branch of the C++ emitter
# (hasFullTopo == false, blockOrder == false), the branch Rocket takes.
#
# Inside one eval() two kinds of top-level work cannot change and used to be
# redone on every dispatch (eval_comb_pass + every SCC part that lists them):
#   * a polled comb whose inputs are all module ports (a port relay), and
#   * top-level constants.
# The emitter must run the port relay once at eval() entry, before the first
# eval_comb_pass(), and must give constants a default member initializer so
# no eval code assigns them at all.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/install/bin/pycc}"
OUT="${PYC_EVAL_ONCE_PER_EVAL_OUT:-${ROOT}/.pycircuit_out/gates/eval_once_per_eval}"
INPUT="${ROOT}/compiler/mlir/test/Inputs/eval_once_per_eval.mlir"

rm -rf "${OUT}"
mkdir -p "${OUT}"

"${PYCC}" "${INPUT}" --emit=cpp --logic-depth=256 \
  -o "${OUT}/eval_once_per_eval.cpp"

python3 - "${OUT}/eval_once_per_eval.cpp" <<'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()

# Isolate the body of @OncePerEval (the struct named OncePerEval).
m = re.search(r"^struct OncePerEval \{\n(.*?)^\};", text, re.S | re.M)
if not m:
    raise SystemExit("struct OncePerEval not found")
body = m.group(1)


def fn_body(name):
    """Body of a member function, by brace matching."""
    mm = re.search(r"^  (?:inline )?(?:void|bool) " + re.escape(name) + r"\([^)]*\)(?: \{)? *\{\n", body, re.M)
    if not mm:
        return None
    depth = 1
    i = mm.end()
    while depth:
        c = body[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        i += 1
    return body[mm.end():i - 1]


# Branch precondition: the fixture must hit the partial-schedule branch.
assert fn_body("eval_comb_pass") is not None, "fixture must emit eval_comb_pass"

# --- Item 3: top-level constants -------------------------------------------
# Three top-level constants: 1:i1 (en), 5:i8 (reg init), 7:i8 (instance bias).
decls = dict(re.findall(r"^  pyc::cpp::Wire<\d+> (pyc_constant_\d+)([^;]*);", body, re.M))
if len(decls) != 3:
    raise SystemExit(f"expected 3 top-level constants, got {sorted(decls)}")
for name, tail in decls.items():
    if "= pyc::cpp::Wire<" not in tail:
        raise SystemExit(
            f"{name} has no default member initializer: '{tail.strip()}' -- "
            "a constant must be initialised at construction, not in eval()"
        )

# No eval-time assignment to a top-level constant anywhere in the struct.
assigns = re.findall(r"^\s+(pyc_constant_\d+) = pyc::cpp::Wire<", body, re.M)
if assigns:
    raise SystemExit(f"top-level constants assigned at eval time: {sorted(set(assigns))}")

# Every other Wire member keeps its value-initialiser: Bits' default
# constructor leaves the words indeterminate, so `Wire<N> x;` would read
# garbage before the first eval() (input snapshots, reg-loop lanes).
bare = re.findall(r"^  pyc::cpp::Wire<\d+> (?!pyc_constant_)\w+;", body, re.M)
if bare:
    raise SystemExit(f"Wire members lost their {{}} initialiser: {bare[:6]}")

# --- Item 2: the port relay -------------------------------------------------
# eval_comb_0 is the port relay: it reads only the block argument `in`.
relay = fn_body("eval_comb_0")
reads = set(re.findall(r"\b(in|k|clk|rst)\b", relay))
if reads != {"in"}:
    raise SystemExit(f"fixture drifted: eval_comb_0 reads {sorted(reads)}, expected only 'in'")
# It must read only ports: the only wire value in its body is its own
# output (compared against, and assigned from, the port).
wires = set(re.findall(r"\bpyc_(?:comb|reg|instance|wire|constant)_\w+", relay))
if len(wires) != 1:
    raise SystemExit(f"fixture drifted: eval_comb_0 is no longer a pure port relay: {sorted(wires)}")

# It must not be dispatched from eval_comb_pass() or any SCC part.
pass_body = fn_body("eval_comb_pass")
if re.search(r"\beval_comb_0\(\);", pass_body):
    raise SystemExit("port relay eval_comb_0 is still dispatched inside eval_comb_pass()")
for part in re.findall(r"^  inline void (eval_scc_comp_\d+_part_\d+)\(", body, re.M):
    if re.search(r"\beval_comb_0\(\);", fn_body(part) or ""):
        raise SystemExit(f"port relay eval_comb_0 is still dispatched inside {part}()")

# Exactly once at eval() entry, before the first eval_comb_pass().
ev = fn_body("eval")
calls = [(mm.start(), "relay" if mm.group(0).startswith("eval_comb_0") else "pass")
         for mm in re.finditer(r"eval_comb_0\(\);|eval_comb_pass\(\);", ev)]
kinds = [k for _, k in calls]
if kinds.count("relay") != 1:
    raise SystemExit(f"port relay must be called exactly once in eval(), got {kinds}")
if kinds.index("relay") > kinds.index("pass"):
    raise SystemExit(f"port relay must run before the first eval_comb_pass(): {kinds}")

print("eval_once_per_eval: ok")
PY

# The model must still simulate and match the hand-written reference in the
# driver, in both eval modes: the fixpoint fallback and the SCC worklist path.
INC="${ROOT}/.pycircuit_out/toolchain/install/include"
"${CXX:-c++}" -std=c++17 -O0 -I"${OUT}" -I"${INC}" \
  -o "${OUT}/eval_once_per_eval" \
  "${ROOT}/compiler/mlir/test/Inputs/eval_once_per_eval_driver.cpp"

want='cycles=64 checksum=30896 relay_last=187 o_last=36 konst_last=7'
for mode in 0 1; do
  out="$(PYC_SIM_FAST="${mode}" "${OUT}/eval_once_per_eval")"
  if [[ "${out}" != "${want}" ]]; then
    echo "fail: PYC_SIM_FAST=${mode} model output changed" >&2
    echo "got:  ${out}" >&2
    echo "want: ${want}" >&2
    exit 1
  fi
done
echo "${want}"
