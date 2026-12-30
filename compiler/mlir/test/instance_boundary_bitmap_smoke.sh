#!/usr/bin/env bash
# Boundary dirty-bitmap protocol between a parent and a stateful child in the
# C++ emitter (see isBoundaryChild / instBoundary in CppEmitter.cpp).
#
# A parent force-invalidates a stateful child after every clock edge. Before
# this protocol that meant a full child eval() (including its input-port
# relay, 27 compares on CSRFile) followed by a sweep comparing every child
# output in the parent (231 on CSRFile), 99% of which had not moved.
#
# Now the child keeps _pyc_out_dirty[words]: one bit per output port, set by
# a guarded store when the port's value actually changes. The parent's
# instance helper copies and clears the bitmap and visits only the set bits.
# When the invalidation is state-only (no input differs from the child's last
# eval()) the parent calls the child's eval_state_only(), which is eval()
# minus the port-only polled combs (the relay).
#
# Gate:
#  1. the fixture reaches the protocol (child: bitmap + eval_state_only;
#     parent: packed cache, state-only branch, bitmap sweep spanning 2 words);
#  2. eval_state_only() is eval() minus the relay line, byte for byte (the
#     ESSENT dispatch and the publishes are shared), and eval() keeps it.
#     Soundness of skipping the relay: the parent only takes the state-only
#     path when no packed input differs, and every port the relay compares is
#     a packed input (argumentIsClockOnly() is false for any argument a comb
#     reads), so the relay would copy equal values and wake nothing;
#  3. the nested case: the child is a parent too (it has a stateful
#     grandchild), so its eval_state_only() must still run its own instance
#     helper, which is itself on the protocol;
#  4. the driven model is semantically right after every eval() (software
#     model of the registers), on both clock edges, through reset release;
#  5. the run is identical with -DPYC_DISABLE_INSTANCE_EVAL_CACHE, i.e. the
#     protocol changes no observable behaviour;
#  6. a parallel parent (--cpp-parallel-instances, which needs two sibling
#     instances) stays off the protocol -- wake-deferring helpers, no state-
#     only call, no bitmap sweep, no tag -- and runs like the serial emission.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/install/bin/pycc}"
CXX="${CXX:-c++}"
PYTHON3="${PYTHON3:-python3}"
OUT="${PYC_INSTANCE_BOUNDARY_BITMAP_OUT:-${ROOT}/.pycircuit_out/gates/instance_boundary_bitmap}"
INPUT="${ROOT}/compiler/mlir/test/Inputs/instance_boundary_bitmap.mlir"
DRIVER="${ROOT}/compiler/mlir/test/Inputs/instance_boundary_bitmap_driver.cpp"
RT="${ROOT}/.pycircuit_out/toolchain/install/include"

rm -rf "${OUT}"
mkdir -p "${OUT}"

"${PYCC}" "${INPUT}" --emit=cpp --logic-depth=256 -o "${OUT}/instance_boundary_bitmap.cpp"

"${PYTHON3}" - "${OUT}/instance_boundary_bitmap.cpp" <<'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()


def struct_body(name):
    m = re.search(r"^struct " + re.escape(name) + r" \{\n(.*?)^\};", text, re.S | re.M)
    if not m:
        raise SystemExit(f"struct {name} not found")
    return m.group(1)


def fn_body(body, name):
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


child = struct_body("BChild")
top = struct_body("BTop")

# 1. the child is a boundary child: a 2-word bitmap (74 outputs) and eval_state_only().
m = re.search(r"^  std::array<std::uint64_t, (\d+)> _pyc_out_dirty\{\};", child, re.M)
assert m and m.group(1) == "2", f"child bitmap must span 2 words, got {m.group(1) if m else None}"
assert re.search(r"^  void eval_state_only\(\)(?: \{|;)", child, re.M), "child must define eval_state_only()"

# Every child output store is guarded and sets its own bit; none is bare.
bare = re.findall(r"^    (q\d+|konst|relay|grand) = pyc_\w+;\n", child, re.M)
assert not bare, f"unguarded child output stores: {bare[:5]}"
guarded = re.findall(r"^    if \((\w+) != (\w+)\) \{ \1 = \2; _pyc_out_dirty\[(\d)\] \|= 0x([0-9a-f]+)ull; \}\n", child, re.M)
# Two copies: eval() and eval_state_only() each publish (and set bits).
assert len(guarded) == 2 * 74, f"expected 74 guarded output stores x 2 methods, got {len(guarded)}"
assert guarded[:74] == guarded[74:], "eval() and eval_state_only() must publish identically"
guarded = guarded[:74]
# Bit index follows the port's position in the result list: q0 -> word 0 bit 0,
# q64 -> word 1 bit 0, relay (port 72) -> word 1 bit 8, grand (port 73) -> bit 9.
by_port = {g[0]: (int(g[2]), int(g[3], 16)) for g in guarded}
assert by_port["q0"] == (0, 0x1), by_port["q0"]
assert by_port["q63"] == (0, 1 << 63), by_port["q63"]
assert by_port["q64"] == (1, 0x1), by_port["q64"]
assert by_port["konst"] == (1, 0x80), by_port["konst"]
assert by_port["relay"] == (1, 0x100), by_port["relay"]
assert by_port["grand"] == (1, 0x200), by_port["grand"]

# 2. eval_state_only() is exactly eval() minus the relay line: not "similar",
# byte-identical. The ESSENT dispatch (polling loops, publish) must be shared,
# or a register commit could leave an output stale.
ev = fn_body(child, "eval")
es = fn_body(child, "eval_state_only")
assert ev is not None and es is not None, "child must define eval() and eval_state_only()"
# The relay is an identity comb: the dispatcher takes its dirty bit and runs
# the body (its publishes are the change detector).
relay = "    (void)_pyc_comb_dirty.take(0u);\n    eval_comb_0();\n"
assert ev.count(relay) == 1, "eval() must run the relay exactly once"
assert relay not in es, "eval_state_only() must skip the relay"
assert es.strip(), "eval_state_only() must still run the dispatch"
assert ev.replace(relay, "", 1) == es, "eval_state_only() must be eval() minus the relay, byte for byte"

# 2b. the nested case: the child is a parent too. Its eval_state_only() must
# still run its own instance helper, and that helper is itself on the protocol
# (the grandchild is a stateful callee, so a boundary child).
grand = struct_body("BGrand")
assert re.search(r"^  std::array<std::uint64_t, 1> _pyc_out_dirty\{\};", grand, re.M), "grandchild must be a boundary child"
assert re.search(r"^  void eval_state_only\(\)(?: \{|;)", grand, re.M), "grandchild must define eval_state_only()"
nested = fn_body(child, "eval_instance_cached_0")
assert nested is not None, "child must have an instance helper for the grandchild"
assert "u_grand__inst_eval_cache_state_only" in nested, "nested helper must compute the state-only case"
assert "u_grand__inst->eval_state_only();" in nested, "nested helper must call eval_state_only()"
assert "u_grand__inst->eval();" in nested, "nested helper must still call eval()"
assert "std::uint64_t _pyc_out_dirty[1];" in nested, "nested helper must sweep through the bitmap"
assert es.count("eval_instance_cached_0();") == 1 and ev.count("eval_instance_cached_0();") == 1, \
    "eval_state_only() must run the nested instance helper exactly like eval()"
# The child's tick_commit() tags the grandchild the same way the top tags the child.
tcc = fn_body(child, "tick_commit")
assert tcc is not None and "u_grand__inst_eval_cache_state_dirty = true;" in tcc, \
    "child's tick_commit() must tag the grandchild's invalidation"
# The grandchild has clock-only operands (p0..p11 unread, clk): those are left
# out of its packed input words, and it is never on the state-only path with a
# changed input, so the relay it does not have is not missed. Only rst and d
# are packed, in that order.
packed = re.findall(r"appendPackedWireWords\(_pyc_inputs, _pyc_inputs_off, (\w+)\)", nested)
assert packed == ["rst", "d"], f"grandchild's packed inputs must be exactly rst, d: {packed}"

# 3. the parent uses the protocol: packed cache, state-only branch, bitmap sweep.
helper = fn_body(top, "eval_instance_cached_0")
assert helper is not None, "parent must have the instance helper"
assert "_eval_cache_words != _pyc_inputs" in helper, "parent must use the packed input cache"
assert "u_child__inst_eval_cache_state_only" in helper, "parent must compute the state-only case"
assert "u_child__inst->eval_state_only();" in helper, "parent must call eval_state_only() on the state-only path"
assert "u_child__inst->eval();" in helper, "parent must still call eval() otherwise"
sweep = helper[helper.index("std::uint64_t _pyc_out_dirty[2];"):]
for w in (0, 1):
    assert f"_pyc_out_dirty[{w}] = u_child__inst->_pyc_out_dirty[{w}];" in sweep, f"word {w} not read"
    assert f"u_child__inst->_pyc_out_dirty[{w}] = 0;" in sweep, f"word {w} not cleared"
    assert f"if (_pyc_out_dirty[{w}] != 0) {{" in sweep, f"word {w} not skipped when clean"
assert sweep.count("__builtin_ctzll(_pyc_bits)") == 2, "one ctz loop per word"
# Cases are numbered by bit within the word: 64 in word 0, 10 in word 1.
assert len(re.findall(r"case \d+: \{", sweep)) == 74, "one case per output port"
assert len(re.findall(r"case 63: \{", sweep)) == 1, "word 0 ends at bit 63"
# Word 1's first case is bit 0 of that word = port q64; its body publishes q64.
w1 = sweep[sweep.index("if (_pyc_out_dirty[1] != 0) {"):]
case0 = w1[w1.index("case 0: {"):w1.index("} break;", w1.index("case 0: {"))]
assert "pyc_instance_" in case0 and " != u_child__inst->q64" in case0, \
    "word 1 bit 0 must be port q64"
# ...and its last case is bit 9 = the grandchild's output.
case9 = w1[w1.index("case 9: {"):w1.index("} break;", w1.index("case 9: {"))]
assert "pyc_instance_" in case9 and " != u_child__inst->grand" in case9, \
    "word 1 bit 9 must be port grand (the nested instance's output)"
# The forced invalidation raises the state-dirty flag the helper consumes.
tc = fn_body(top, "tick_commit")
assert tc is not None and "u_child__inst_eval_cache_state_dirty = true;" in tc, "tick_commit() must tag the invalidation"
print("emit checks passed")
PY

# build_and_run <name> <include dir> <extra flags...>: compile the driver
# against the emission in <include dir>, run it, and keep the output line.
build_and_run() {
  local name=$1 incdir=$2
  shift 2
  "${CXX}" -std=c++17 -O1 -I"${RT}" -I"${incdir}" "$@" \
    -x c++ "${DRIVER}" -o "${OUT}/run_${name}"
  "${OUT}/run_${name}" > "${OUT}/${name}.txt" || true
  if grep -q "SEMANTIC FAILURES" "${OUT}/${name}.txt"; then
    echo "fail: ${name} has semantic failures" >&2
    head -12 "${OUT}/${name}.txt" >&2
    exit 1
  fi
  if ! grep -q "^cycles=96 checksum=" "${OUT}/${name}.txt"; then
    echo "fail: ${name} did not complete" >&2
    cat "${OUT}/${name}.txt" >&2
    exit 1
  fi
  echo "${name}: $(tail -1 "${OUT}/${name}.txt")"
}

# proto: the protocol. nocache: the same emission with the instance cache
# compiled out (child re-evaluated on every eval(), full output sweep).
build_and_run proto "${OUT}"
build_and_run nocache "${OUT}" -DPYC_DISABLE_INSTANCE_EVAL_CACHE
if ! cmp -s "${OUT}/proto.txt" "${OUT}/nocache.txt"; then
  echo "fail: boundary protocol run differs from the cache-disabled run" >&2
  diff "${OUT}/proto.txt" "${OUT}/nocache.txt" >&2
  exit 1
fi

# 6. the parallel parent. With two sibling instances the emitter applies
# --cpp-parallel-instances: the helper takes the wake-deferring signature and
# is not on the protocol (no state-only call, no bitmap sweep, and
# tick_commit() leaves the tag alone). Its run must match the serial emission
# of the same two-instance design. Both return the sibling's konst as a 75th
# port, so the driver is compiled with -DPYC_TWO_INSTANCES.
GEN="${ROOT}/compiler/mlir/test/Inputs/gen_instance_boundary_bitmap.py"
mkdir -p "${OUT}/par" "${OUT}/ser"
"${PYTHON3}" "${GEN}" --second-instance > "${OUT}/two.mlir"
"${PYCC}" "${OUT}/two.mlir" --emit=cpp --logic-depth=256 \
  --cpp-parallel-instances=2 -o "${OUT}/par/instance_boundary_bitmap.cpp"
"${PYCC}" "${OUT}/two.mlir" --emit=cpp --logic-depth=256 \
  -o "${OUT}/ser/instance_boundary_bitmap.cpp"
"${PYTHON3}" - "${OUT}/par/instance_boundary_bitmap.cpp" <<'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()
m = re.search(r"^struct BTop \{\n(.*?)^\};", text, re.S | re.M)
assert m, "struct BTop not found"
top = m.group(1)
assert len(re.findall(r"^  inline bool eval_instance_cached_\d+\(std::uint64_t \*_pyc_wake\) \{", top, re.M)) == 2, \
    "a parallel parent's helpers must take the wake buffer"
for line in top.splitlines():
    assert "_eval_cache_state_dirty = true;" not in line, "a parallel parent must not set the state-only tag"
    assert "->eval_state_only();" not in line, "a parallel parent must not call eval_state_only()"
    assert "std::uint64_t _pyc_out_dirty[" not in line, "a parallel parent must not sweep the bitmap"
print("parallel emit checks passed")
PY
build_and_run par "${OUT}/par" -pthread -DPYC_TWO_INSTANCES -DPYC_PARALLEL_PARENT
build_and_run ser "${OUT}/ser" -DPYC_TWO_INSTANCES
if ! cmp -s "${OUT}/par.txt" "${OUT}/ser.txt"; then
  echo "fail: parallel parent run differs from the serial run" >&2
  diff "${OUT}/par.txt" "${OUT}/ser.txt" >&2
  exit 1
fi
echo "instance_boundary_bitmap: pass"
