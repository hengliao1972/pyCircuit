#!/usr/bin/env bash
# Fused-comb dirty scheduling: inactivity, semantic publish filtering, direct
# fanout/reconvergence, first eval, post-commit, and removed-mode hard break.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
CXX="${CXX:-c++}"
INPUT="${ROOT}/compiler/mlir/test/Inputs/comb_dirty_scheduler.mlir"
DRIVER="${ROOT}/compiler/mlir/test/Inputs/comb_dirty_scheduler_driver.cpp"
STATE_PY="${ROOT}/compiler/mlir/test/Inputs/comb_dirty_state.py"
STATE_DRIVER="${ROOT}/compiler/mlir/test/Inputs/comb_dirty_state_driver.cpp"
INSTANCE_PY="${ROOT}/compiler/mlir/test/Inputs/comb_dirty_instance.py"
INSTANCE_DRIVER="${ROOT}/compiler/mlir/test/Inputs/comb_dirty_instance_driver.cpp"
PRIMITIVES_PY="${ROOT}/compiler/mlir/test/Inputs/comb_dirty_primitives.py"
OUT="${ROOT}/.pycircuit_out/gates/comb_dirty_scheduler"

if [[ ! -x "${PYCC}" ]]; then
  echo "skip: pycc not built at ${PYCC}" >&2
  exit 0
fi

if "${PYCC}" --help 2>&1 | grep > /dev/null -- "--comb-update"; then
  echo "fail: pycc still exposes removed --comb-update" >&2
  exit 1
fi
export PYTHONPATH="${ROOT}/compiler/frontend:${PYTHONPATH:-}"
if python3 -m pycircuit.cli build --help 2>&1 |
    grep -q -- "--comb-update"; then
  echo "fail: pycircuit build still exposes removed --comb-update" >&2
  exit 1
fi

rm -rf "${OUT}"
mkdir -p "${OUT}"

common=(--logic-depth=256 --build-profile=dev-fast
        --inline-policy=off --hierarchy-policy=strict)
if "${PYCC}" "${INPUT}" --emit=none --comb-update=dirty -o /dev/null \
    >"${OUT}/removed-pycc-option.stdout" \
    2>"${OUT}/removed-pycc-option.stderr"; then
  echo "fail: pycc accepted removed --comb-update" >&2
  exit 1
fi
grep -q "Unknown command line argument '--comb-update=dirty'" \
  "${OUT}/removed-pycc-option.stderr"
if python3 -m pycircuit.cli build "${INSTANCE_PY}" \
    --comb-update=dirty --out-dir "${OUT}/removed-frontend-option" \
    >"${OUT}/removed-frontend-option.stdout" \
    2>"${OUT}/removed-frontend-option.stderr"; then
  echo "fail: pycircuit build accepted removed --comb-update" >&2
  exit 1
fi
grep -q 'unrecognized arguments: --comb-update=dirty' \
  "${OUT}/removed-frontend-option.stderr"

frontend_build="${OUT}/frontend-build"
python3 -m pycircuit.cli build \
  "${ROOT}/designs/examples/arith/tb_arith.py" \
  --out-dir "${frontend_build}" --target cpp --jobs 1 --profile=dev
python3 - "${frontend_build}/.build_cache.json" <<'PY'
import json
import sys

cache = json.load(open(sys.argv[1], encoding="utf-8"))
for key in ("build_flags", "cpp_build_flags"):
    if "comb_update" in cache.get(key, {}):
        raise SystemExit(f"fail: stale comb_update remains in {key}")
PY

main_dir="${OUT}/main"
mkdir -p "${main_dir}"
dirty_cpp="${main_dir}/comb_dirty_scheduler.cpp"
"${PYCC}" "${INPUT}" --emit=cpp -o "${dirty_cpp}" "${common[@]}"
"${CXX}" -std=c++17 -O0 \
  -I"${main_dir}" -I"${ROOT}/.pycircuit_out/toolchain/install/include" \
  "${DRIVER}" -o "${OUT}/run_dirty"
"${OUT}/run_dirty"

"${PYCC}" "${INPUT}" --emit=verilog --include-primitives=false \
  "${common[@]}" -o "${OUT}/comb_dirty_scheduler.v"

grep -q '_pyc_change_schedule_schema = "pyc.change_schedule.v1"' \
  "${dirty_cpp}"
grep -q '_pyc_change_schedule_node_count = 5u' "${dirty_cpp}"
grep -q '_pyc_change_schedule_rank{{0u, 1u, 1u, 2u, 0u}}' \
  "${dirty_cpp}"
grep -q '_pyc_change_schedule_slot{{0u, 1u, 2u, 3u, 4u}}' \
  "${dirty_cpp}"
grep -q 'DirtyBitset<' "${dirty_cpp}"
# Fanout wakes emit as (word, mask) pairs ORed through DirtyBitset::markWordUnchecked;
# comb_1 fans out to combs {1, 2} = word 0, mask 0x6.
# Single-word comb->comb fanouts emit as direct markWordUnchecked calls;
# multi-word fanouts keep the constexpr (word, mask) table form. A result with
# a single mark selects its mask from the comparison directly. The main
# fixture's comb_1 fans out to combs {1, 2} = word 0, mask 0x6.
grep -q 'markWordUnchecked(0u, (pyc_comb_1 != pyc_and_6) ? 0x6ull : 0ull);' "${dirty_cpp}"
# The four input ports are compared once per eval(); a changed port marks
# the combs that read it, so no comb keeps an input snapshot of its own.
test "$(grep -c 'if ([a-z_0-9]* != _pyc_port_in_[0-9]*) {$' "${dirty_cpp}")" -eq 4
test "$(grep -c '_pyc_comb_dirty.markWordUnchecked' "${dirty_cpp}")" -eq 7
test "$(grep -c '_pyc_comb_[0-9]*_input_[0-9]*' "${dirty_cpp}")" -eq 0

python3 -m pycircuit.cli emit "${STATE_PY}" -o "${OUT}/comb_dirty_state.pyc"
state_dir="${OUT}/state"
mkdir -p "${state_dir}"
"${PYCC}" "${OUT}/comb_dirty_state.pyc" --emit=cpp \
  -o "${state_dir}/comb_dirty_state.cpp" "${common[@]}"
state_cpp="${state_dir}/comb_dirty_state.cpp"
if grep -q '_pyc_comb_1_input_0' "${state_cpp}"; then
  echo "fail: dirty comb still polls register Q instead of commit fanout" >&2
  exit 1
fi
# Register commit wake is table-driven since the FusedLaneWake walk: the
# reg's q fanout lives in a constexpr table applied on the commit bitmap
# (fused direct_commit or phased commit), instead of per-lane emitted
# commit-changed aliases. The state fixture's only reg is fused, so the
# per-lane names are gone by construction. A fused loop with no comb
# fanout at all legitimately emits a bare direct_commit() instead.
grep -q 'FusedLaneWake<' "${state_cpp}"
grep -q '\.set_fused_commit(' "${state_cpp}"
grep -q 'fused_commit_fast(_pyc_comb_dirty)' "${state_cpp}"
# No markWordUnchecked assertion here: with one comb per module the state
# fixture has no comb→comb fanout; that contract is covered by the main
# fixture's direct markWordUnchecked assertions above.
"${CXX}" -std=c++17 -O0 \
  -I"${state_dir}" -I"${ROOT}/.pycircuit_out/toolchain/install/include" \
  "${STATE_DRIVER}" \
  -o "${OUT}/run_state"
"${OUT}/run_state"

python3 -m pycircuit.cli emit "${INSTANCE_PY}" \
  -o "${OUT}/comb_dirty_instance.pyc"
instance_dir="${OUT}/instance"
mkdir -p "${instance_dir}"
"${PYCC}" "${OUT}/comb_dirty_instance.pyc" --emit=cpp \
  -o "${instance_dir}/comb_dirty_instance.cpp" "${common[@]}"
instance_cpp="${instance_dir}/comb_dirty_instance.cpp"
grep -q '_pyc_comb_dirty.markWordUnchecked' "${instance_cpp}"
grep -q '_pyc_inst_ch =' "${instance_cpp}"
"${CXX}" -std=c++17 -O0 \
  -I"${instance_dir}" -I"${ROOT}/.pycircuit_out/toolchain/install/include" \
  "${INSTANCE_DRIVER}" -o "${OUT}/run_instance"
"${OUT}/run_instance"

python3 -m pycircuit.cli emit "${PRIMITIVES_PY}" \
  -o "${OUT}/comb_dirty_primitives.pyc"
primitive_dir="${OUT}/primitives"
mkdir -p "${primitive_dir}"
"${PYCC}" "${OUT}/comb_dirty_primitives.pyc" --emit=cpp \
  -o "${primitive_dir}/comb_dirty_primitives.cpp" "${common[@]}"
primitive_cpp="${primitive_dir}/comb_dirty_primitives.cpp"
for required in \
  'DirtyBitset<' \
  'kInReadyChanged' \
  'kOutValidChanged' \
  'kOutDataChanged' \
  'pyc_sync_mem_nm' \
  'pycAsyncMemNM' \
  '_pyc_commit_changed_' \
  '_pyc_comb_dirty.markWordUnchecked'; do
  if ! grep -q "${required}" "${primitive_cpp}"; then
    echo "fail: primitive dirty source missing ${required}" >&2
    exit 1
  fi
done
cat >"${primitive_dir}/driver.cpp" <<'CPP'
#include "comb_dirty_primitives.cpp"

int main() {
  pyc::gen::comb_dirty_primitives dut;
  auto step = [&]() {
    dut.step();
  };
  dut.rst = pyc::cpp::Wire<1>(0);
  dut.data = pyc::cpp::Wire<8>(7);
  dut.eval();
  if (dut.reg_data.word(0) != 1)
    return 1;
  step();
  if (dut.reg_data.word(0) != 8)
    return 2;
  dut.valid = pyc::cpp::Wire<1>(1);
  dut.addr = pyc::cpp::Wire<2>(1);
  dut.strb = pyc::cpp::Wire<1>(1);
  dut.strb8 = pyc::cpp::Wire<8>(0xFF);
  dut.data = pyc::cpp::Wire<8>(0x5A);
  dut.data64 = pyc::cpp::Wire<64>(0x1234);
  step();
  dut.addr = pyc::cpp::Wire<2>(0);
  dut.eval();
  dut.addr = pyc::cpp::Wire<2>(1);
  dut.eval();
  if (dut.byte_data.word(0) != 0x1235)  // memory data plus the output offset
    return 3;
  dut.strb = pyc::cpp::Wire<1>(0);
  dut.strb8 = pyc::cpp::Wire<8>(0);
  step();
  if (dut.sync_data.word(0) != 0x5B)
    return 4;
  dut.strb = pyc::cpp::Wire<1>(1);
  dut.strb8 = pyc::cpp::Wire<8>(0xFF);
  dut.data64 = pyc::cpp::Wire<64>(0x5555);
  step();
  if (dut.byte_data.word(0) != 0x5556)
    return 7;
  dut.valid = pyc::cpp::Wire<1>(0);
  dut.ready = pyc::cpp::Wire<1>(0);
  dut.rst = pyc::cpp::Wire<1>(1);
  step();
  dut.rst = pyc::cpp::Wire<1>(0);
  step();
  dut.valid = pyc::cpp::Wire<1>(1);
  step();
  step();
  if (dut.pyc_fifo_8_inst.debug_count() != 2)
    return 8;
  for (int i = 0; i < 4; ++i)
    step();
  if (dut.async_data.word(0) != 0x5B)
    return 9;
  dut.data = pyc::cpp::Wire<8>(0x33);
  step();
  return dut.cdc_data.word(0) == 0x34 ? 0 : 10;
}
CPP
"${CXX}" -std=c++17 -O0 \
  -I"${primitive_dir}" -I"${ROOT}/.pycircuit_out/toolchain/install/include" \
  "${primitive_dir}/driver.cpp" -o "${OUT}/run_primitives"
"${OUT}/run_primitives"
if grep -q '_tick_input_\|_pyc_tick_dirty_\|_pyc_rise_edge\|_pyc_fall_edge' "${primitive_cpp}"; then
  echo "fail: a tick is still gated by input polls or edge detection" >&2
  exit 1
fi
echo "ok ungated primitive ticks"

# Word-level comb dispatch: a run of consecutive guarded combs sharing a
# dirty word is dispatched by its lowest set bit instead of one test per
# comb, and each member runs at most once per pass. The fixed-point module
# spans two dirty words and carries two comb-granularity cycles (a1 <- wb <-
# b1 <- a2, inst.out -> s1 -> inst.fb), covering eval_comb_pass(), the SCC
# worklist path and its disabled form; the plain module takes the
# single-pass topological eval().
word_src="${ROOT}/compiler/mlir/test/Inputs"
word_driver="${word_src}/comb_word_dispatch_driver.cpp"
word_dir="${OUT}/word_dispatch"
word_fixed="${word_dir}/fixed_point"
word_topo="${word_dir}/topo"
mkdir -p "${word_fixed}" "${word_topo}"
python3 - "${word_dir}" <<'PY'
import sys

out = sys.argv[1]
metrics = '{\\22ast_node_count\\22:0,\\22collection_count\\22:0,\\22collection_instance_count\\22:0,\\22estimated_inline_cost\\22:0,\\22hardware_call_count\\22:0,\\22instance_count\\22:%d,\\22loop_count\\22:0,\\22module_call_count\\22:0,\\22module_family_collection_count\\22:0,\\22repeat_pressure\\22:0,\\22repeated_body_clusters\\22:[],\\22source_loc\\22:0,\\22state_alloc_count\\22:0,\\22state_call_count\\22:0}'


def attrs(name, args, results, inst):
    names = lambda xs: ", ".join('"%s"' % x for x in xs)
    return ("attributes {arg_names = [%s], pyc.base = %s, pyc.inline = \"false\", "
            "pyc.kind = \"module\", pyc.params = \"{}\", pyc.struct.collections = \"[]\", "
            "pyc.struct.metrics = \"%s\", pyc.value_param_types = [], pyc.value_params = [], "
            "result_names = [%s]}" % (names(args), names([name]), metrics % inst,
                                    names(results)))


def comb(results, inputs, body):
    bits = lambda n: ", ".join("i8" for _ in range(n))
    lines = ["    %s = pyc.comb(%s) : (%s) -> (%s) {" % (
        ", ".join(results), ", ".join(inputs), bits(len(inputs)), bits(len(results)))]
    lines.append("    ^bb0(%s):" % ", ".join("%%a%d : i8" % i for i in range(len(inputs))))
    lines += ["      " + line for line in body]
    lines.append("      pyc.yield %s : %s" % (
        ", ".join("%%r%d" % i for i in range(len(results))), bits(len(results))))
    return lines + ["    }"]


def step(k, op, res="%r0"):
    return ["%%k = pyc.constant %d : i8" % k,
            "%s = pyc.%s %%a0, %%k : i8, i8 -> i8" % (res, op)]


def chains(n):
    # x_i = x_{i-1} + 1 from x0 = p + 3; y_i = y_{i-1} + 3 from y0 = q ^ 15.
    lines = comb(["%x0"], ["%p"], step(3, "add"))
    lines += comb(["%y0"], ["%q"], step(15, "xor"))
    for i in range(1, n):
        lines += comb(["%%x%d" % i], ["%%x%d" % (i - 1)], step(1, "add"))
        lines += comb(["%%y%d" % i], ["%%y%d" % (i - 1)], step(3, "add"))
    return lines


N = 40
hdr = 'module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @comb_word_dispatch} {'
fixed = [hdr,
         "  func.func @comb_word_dispatch_child(%x: i8, %fb: i8, %en: i8) -> (i8, i8) "
         + attrs("comb_word_dispatch_child", ["x", "fb", "en"], ["out", "unused"], 0) + " {",
         "    %out = pyc.add %x, %en : i8, i8 -> i8",
         "    %zero = pyc.constant 0 : i8",
         "    %unused = pyc.and %fb, %zero : i8, i8 -> i8",
         "    return %out, %unused : i8, i8",
         "  }",
         "  func.func @comb_word_dispatch(%a: i8, %p: i8, %q: i8) -> (i8, i8, i8, i8, i8, i8, i70, i130) "
         + attrs("comb_word_dispatch", ["a", "p", "q"],
                 ["a1", "b1", "inst_out", "s1", "x39", "y39", "k70", "k130"], 1) + " {",
         "    %k8 = pyc.constant 7 : i8",
         "    %k70 = pyc.constant 75222050998243593158364 : i70",
         "    %k130 = pyc.constant 793993920221400275148719509331522604527 : i130",
         "    %wb = pyc.wire {pyc.name = " + chr(34) + "wb" + chr(34) + "} : i8"]
fixed += comb(["%a1", "%a2"], ["%a", "%wb"],
              ["%r0 = pyc.or %a0, %a1 : i8, i8 -> i8"] + step(1, "add", "%r1"))
fixed += comb(["%b1"], ["%a2"], step(170, "xor"))
fixed += ["    pyc.assign %wb, %b1 : i8",
          "    %ws1 = pyc.wire {pyc.name = " + chr(34) + "ws1" + chr(34) + "} : i8"]
fixed += comb(["%s0"], ["%b1"], step(2, "add"))
fixed += ["    %o, %unused = pyc.instance %s0, %ws1, %k8 {callee = @comb_word_dispatch_child, "
          "name = " + chr(34) + "u_child" + chr(34) + "} : (i8, i8, i8) -> (i8, i8)"]
fixed += comb(["%s1"], ["%o"], step(51, "xor"))
fixed += ["    pyc.assign %ws1, %s1 : i8"]
fixed += chains(N)
fixed += ["    return %a1, %b1, %o, %s1, %x39, %y39, %k70, %k130 "
          ": i8, i8, i8, i8, i8, i8, i70, i130", "  }", "}"]
topo = [hdr,
        "  func.func @comb_word_dispatch(%p: i8, %q: i8) -> (i8, i8) "
        + attrs("comb_word_dispatch", ["p", "q"], ["x39", "y39"], 0) + " {"]
topo += chains(N) + ["    return %x39, %y39 : i8, i8", "  }", "}"]
for name, lines in (("comb_word_dispatch", fixed), ("comb_word_dispatch_topo", topo)):
    with open("%s/%s.mlir" % (out, name), "w", encoding="utf-8") as handle:
        handle.write("\n".join(lines) + "\n")
PY
"${PYCC}" "${word_dir}/comb_word_dispatch.mlir" --emit=cpp \
  -o "${word_fixed}/comb_word_dispatch.cpp" "${common[@]}"
"${PYCC}" "${word_dir}/comb_word_dispatch_topo.mlir" --emit=cpp \
  -o "${word_topo}/comb_word_dispatch.cpp" "${common[@]}"
# $1: output dir, $2: FIXED_POINT, $3: label; the rest are extra defines.
word_run() {
  local dir=$1 fixed_point=$2 label=$3
  shift 3
  "${CXX}" -std=c++17 -O0 -DFIXED_POINT="${fixed_point}" \
    -DDUT_CPP='"comb_word_dispatch.cpp"' -DDUT_NAME=comb_word_dispatch "$@" \
    -I"${dir}" -I"${ROOT}/.pycircuit_out/toolchain/install/include" \
    "${word_driver}" -o "${dir}/run_${label}"
  "${dir}/run_${label}"
}
word_run "${word_fixed}" 1 default
word_run "${word_topo}" 0 topo
echo "ok comb word dispatch behavior"
# A member that sets its own dirty bit again never converges: the run loop
# must hand it to the next pass so the pass limit aborts instead of a hang.
word_wake="${word_dir}/self_wake"
mkdir -p "${word_wake}"
sed 's/case 6: _pyc_comb_dirty.take(6u); eval_comb_6(); break;/case 6: _pyc_comb_dirty.take(6u); eval_comb_6(); _pyc_comb_dirty.mark(6u); break;/' \
  "${word_fixed}/comb_word_dispatch.cpp" > "${word_wake}/comb_word_dispatch.cpp"
test "$(grep -c '_pyc_comb_dirty.mark(6u)' "${word_wake}/comb_word_dispatch.cpp")" -eq 1
"${CXX}" -std=c++17 -O0 -DFIXED_POINT=1 \
  -DDUT_CPP='"comb_word_dispatch.cpp"' -DDUT_NAME=comb_word_dispatch \
  -I"${word_wake}" -I"${ROOT}/.pycircuit_out/toolchain/install/include" \
  "${word_driver}" -o "${word_wake}/run_self_wake"
rc=0
timeout 20 "${word_wake}/run_self_wake" >"${word_wake}/run.out" 2>&1 || rc=$?
test "${rc}" -eq 134
grep -q 'failed to converge' "${word_wake}/run.out"
echo "ok comb word dispatch self-wake abort"

# Fixed-point module: the runs are {b1, s0}, the interleaved x/y chains up
# to bit 63 and their continuation in word 1; a1 stays a singleton. The three
# input ports a, p, q are compared once per eval() and mark the combs that
# read them. The instance u_child is inline like a comb: its dirty bit is the
# first one after the combs (bit 84, set 85 wide), numbered in block order so
# it can join a word run; here its neighbours are not in its word, so the scan
# carries `if (PYC_UNLIKELY(test(84u))) { take(84u); eval_prim_84(); }`,
# and the body calls eval_instance_cached_0(). Its constant input k8 is
# not polled: constants never trigger a primitive.
word_cpp="${word_fixed}/comb_word_dispatch.cpp"
grep -q 'DirtyBitset<85>' "${word_cpp}"
test "$(grep -c '_pyc_comb_dirty.word(0u) & 0x5ull' "${word_cpp}")" -eq 2
test "$(grep -c '_pyc_comb_dirty.word(0u) & 0xFFFFFFFFFFFFFFF8ull' "${word_cpp}")" -eq 2
test "$(grep -c '_pyc_comb_dirty.word(1u) & 0xFFFFFull' "${word_cpp}")" -eq 2
# Three runs in the top module and one in the child, whose out comb is now
# dispatched from its dirty bit as well.
test "$(grep -c 'if (!_pyc_comb_dirty.wordClean(' "${word_cpp}")" -eq 4
test "$(grep -c 'switch (__builtin_ctzll(_pyc_bits))' "${word_cpp}")" -eq 4
test "$(grep -c '& _pyc_rest' "${word_cpp}")" -eq 8
test "$(grep -c 'if (PYC_UNLIKELY(_pyc_comb_dirty.test(1u)))' "${word_cpp}")" -eq 1
# The constructor marks the comb range and the primitive range (the child
# struct has its own single-range loop, so count inside the top module's
# constructor only).
word_ctor="$(sed -n '/^  comb_word_dispatch() {$/,/^  }$/p' "${word_cpp}")"
test "$(printf '%s\n' "${word_ctor}" | grep -c '_pyc_comb_dirty.mark(_pyc_id)')" -eq 2
grep -q 'for (unsigned _pyc_id = 84u; _pyc_id < 85u; ++_pyc_id)' "${word_cpp}"
# eval() compares each input port with its snapshot once and marks the combs
# that read it (a -> a1, p -> x0, q -> y0, and the child's i); no comb keeps
# an input snapshot.
test "$(grep -c 'if ([a-z] != _pyc_port_in_[0-9]*) {$' "${word_cpp}")" -eq 4
grep -q 'markWordUnchecked(0u, 0x2ull);' "${word_cpp}"
grep -q 'markWordUnchecked(0u, 0x10ull);' "${word_cpp}"
grep -q 'markWordUnchecked(0u, 0x20ull);' "${word_cpp}"
test "$(grep -c '_pyc_comb_[0-9]*_input_[0-9]*' "${word_cpp}")" -eq 0
# eval_comb_pass() assigns the three constants once ahead of the passes; the
# run members and the singletons take their dirty bit in the dispatcher.
word_pass="$(sed -n '/^  inline void eval_comb_pass() {$/,/^  }$/p' "${word_cpp}")"
test "$(printf '%s\n' "${word_pass}" | sed -n '2,4p' | grep -c 'pyc_constant_[0-9]* = pyc::cpp::Wire<')" -eq 3
printf '%s\n' "${word_pass}" | sed -n '5p' | grep -q '^    for (unsigned _pyc_iter = 0; ; ++_pyc_iter) {$'
# Three constants are rebuilt once per pass and nothing else in the pass
# reads a constant: the instance's constant input is not polled.
test "$(printf '%s\n' "${word_pass}" | grep -c 'pyc_constant_')" -eq 3
test "$(printf '%s\n' "${word_pass}" | grep -c '_pyc_comb_dirty.take([0-9]*u); eval_comb_')" -eq 83
test "$(printf '%s\n' "${word_pass}" | grep -c '^      _pyc_comb_dirty.take([0-9]*u);$')" -eq 2
# The inline instance: one guarded call in the scan, its body in
# eval_prim_84() with no input snapshot (its only non-driven input is a
# constant); the guard takes the bit, the body does not.
printf '%s\n' "${word_pass}" | grep -q '^    if (PYC_UNLIKELY(_pyc_comb_dirty.test(84u))) {$'
printf '%s\n' "${word_pass}" | grep -q '^      _pyc_comb_dirty.take(84u);$'
printf '%s\n' "${word_pass}" | grep -q '^      eval_prim_84();$'
test "$(printf '%s\n' "${word_pass}" | grep -c 'eval_prim_84()')" -eq 1
test "$(printf '%s\n' "${word_pass}" | grep -c 'eval_instance_cached_0')" -eq 0
word_prim="$(sed -n '/^  inline void eval_prim_84() {$/,/^  }$/p' "${word_cpp}")"
test "$(printf '%s\n' "${word_prim}" | grep -c '_pyc_comb_dirty.take')" -eq 0
printf '%s\n' "${word_prim}" | grep -q '^    eval_instance_cached_0();$'
test "$(printf '%s\n' "${word_prim}" | grep -c '_pyc_prim_84_input_')" -eq 0
# Every comb is dispatched from its dirty bit alone, and the child's out comb
# has its ports scanned like the top's. No comb guard, no primitive guard and
# no input snapshot exists any more.
test "$(grep -c 'const std::uint64_t _pyc_comb_guard = ' "${word_cpp}")" -eq 0
test "$(grep -c '_pyc_prim_guard\|_pyc_prim_84_input_' "${word_cpp}")" -eq 0
if grep -q '_pyc_comb_inputs_changed' "${word_cpp}"; then
  echo "fail: word dispatch fixture kept the old comb guard form" >&2
  exit 1
fi
# a1 consumes a forwarding wire from b1 and the port a: the driver fanout
# wakes it, and the port is covered by the eval() entry scan.
if grep -q '_pyc_comb_1_input_' "${word_cpp}"; then
  echo "fail: forwarding-wire comb input still polled" >&2
  exit 1
fi
grep -q 'if (a != _pyc_port_in_0) {' "${word_cpp}"
if grep -q '_pyc_comb_should_eval' "${word_cpp}"; then
  echo "fail: a dispatched comb still takes its own dirty bit at entry" >&2
  exit 1
fi
# The separate primitive phase is gone: eval() is the pass and nothing else,
# and no primitive group / fixpoint helper is emitted any more (the module's
# own helper names must not reappear either).
if grep -q 'eval_prim_group_\|eval_fixpoint_fallback_path\|eval_fast_scc_path\|eval_scc_comp_\|_pyc_sim_fast_enable' "${word_cpp}"; then
  echo "fail: generated C++ still carries the separate primitive phase" >&2
  exit 1
fi
word_eval="$(sed -n '/^  void eval() {$/,/^  }$/p' "${word_cpp}" | sed -n '/eval_comb_pass();/,$p')"
test "$(printf '%s\n' "${word_eval}" | grep -c 'eval_comb_pass();')" -eq 1
# The instance is inline like a comb: it must wake the combs that read its
# output. Without that wake s1 (inst.out ^ 51) stays stale after the
# instance fires, exactly like a comb whose producer never marked it.
word_nopass="${word_dir}/no_prim_pass"
mkdir -p "${word_nopass}"
sed 's|_pyc_comb_dirty.markWordUnchecked(0u, 0x8ull & _pyc_inst_ch);||' \
  "${word_fixed}/comb_word_dispatch.cpp" \
  > "${word_nopass}/comb_word_dispatch.cpp"
test "$(grep -c '0x8ull & _pyc_inst_ch' "${word_nopass}/comb_word_dispatch.cpp")" -eq 0
test "$(grep -c '0x8ull & _pyc_inst_ch' "${word_fixed}/comb_word_dispatch.cpp")" -eq 1
"${CXX}" -std=c++17 -O0 -DFIXED_POINT=1 \
  -DDUT_CPP='"comb_word_dispatch.cpp"' -DDUT_NAME=comb_word_dispatch \
  -I"${word_nopass}" -I"${ROOT}/.pycircuit_out/toolchain/install/include" \
  "${word_driver}" -o "${word_nopass}/run"
rc=0
"${word_nopass}/run" >"${word_nopass}/run.out" 2>&1 || rc=$?
test "${rc}" -eq 1
grep -q 'gate: s1' "${word_nopass}/run.out" && ! grep -q 'gate: a1' "${word_nopass}/run.out"
echo "ok inline instance wakes its comb readers"
# Topological module: x and y chains split into two runs per dirty word.
word_cpp="${word_topo}/comb_word_dispatch.cpp"
test "$(grep -c 'if (!_pyc_comb_dirty.wordClean(' "${word_cpp}")" -eq 4
test "$(grep -c '_pyc_comb_dirty.test(' "${word_cpp}")" -eq 0

if grep -R -E '_pyc_sim_stats|PYC_SIM_STATS|PYC_SIM_TIMING|dump_sim_stats' \
    "${OUT}" --include='*.cpp'; then
  echo "fail: generated C++ still contains simulator stats" >&2
  exit 1
fi

echo "ok: fused-comb dirty scheduler smoke"
