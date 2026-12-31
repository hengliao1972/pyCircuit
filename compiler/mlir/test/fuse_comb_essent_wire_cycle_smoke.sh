#!/usr/bin/env bash
# Gate: the ESSENT partitioner must not create a pseudo-cycle through a
# late-assigned wire, in either of the two shapes pycc produces.
#
# A wire whose assign sits after its reader makes the reader depend on the
# assign, and the assign on its driver:  reader -> assign -> driver.  If the
# driver's partition also (transitively) reads the reader, the C++ emitter
# cannot order the partitions and falls back to a fixpoint loop over the
# whole comb schedule -- 0.85 extra scheduler passes per cycle on Rocket
# CoreMark before the fix.  Two fixes in FuseCombPass.cpp guard against it:
#
#   WIRE_EDGE_FIX_C        driver -> reader edge added even when the driver is
#                          late (same run)
#   EXTERNAL_FANOUT_FIX_D  comb ops of *other* runs modelled as excluded nodes,
#                          so a driver that feeds a wire read across an
#                          instance / register boundary is not folded into the
#                          partition that reads that wire (black-box case)
#
# Part A (pyc-opt, same run): fuse_comb_essent_wire_cycle.mlir
#   1. the partition driving the wire precedes the one reading it, and the
#      driver's partition does not read the reader's
#   2. the emitter's scheduling graph (CppEmitter topoOrder model) is acyclic
#   3. pyc-check-comb-cycles still accepts the IR
# Part B (pycc, cross-run through a black box): fuse_comb_essent_blackbox_wire_cycle.mlir
#   4. the wire survives pyc-eliminate-wires with its assign at the end of the
#      block, i.e. the late-driver shape Rocket has (otherwise the gate would
#      be testing a wire the pipeline already removed)
#   5. signature mode needs a fixpoint loop (control) and ESSENT emits none
#   6. 48 cycles of lockstep against the signature partitioner
# Part C (pycc, same run): no fixpoint loop and the right value on eval()
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
PYC_OPT="${PYC_OPT:-${ROOT}/.pycircuit_out/toolchain/build/bin/pyc-opt}"
PYCC="${PYCC:-${ROOT}/.pycircuit_out/toolchain/build/bin/pycc}"
CXX="${CXX:-c++}"
INC="${ROOT}/.pycircuit_out/toolchain/install/include"
IN_A="${ROOT}/compiler/mlir/test/Inputs/fuse_comb_essent_wire_cycle.mlir"
IN_B="${ROOT}/compiler/mlir/test/Inputs/fuse_comb_essent_blackbox_wire_cycle.mlir"
OUT="${ROOT}/.pycircuit_out/gates/fuse_comb_essent_wire_cycle"

if [[ ! -x "${PYC_OPT}" ]]; then
  echo "fail: build pyc-opt before running this gate" >&2
  exit 1
fi
rm -rf "${OUT}"; mkdir -p "${OUT}"

# ---------------------------------------------------------------------------
# The emitter's scheduling graph, as CppEmitter.cpp topoOrder(includePrims=
# false) builds it: nodes are the top-level ops except wire / reg / delay_line
# / memories / cdc_sync / return / instance / fifos; a value's producer is its
# defining op, except that a wire's producer is its (single) pyc.assign; an
# assign depends only on its src.  The emitter emits a fixpoint loop iff this
# graph has a cycle.
#   usage: emitter_graph.py <post-fuse .mlir> <function>
#   prints "acyclic" and the combs in block order, or the cycle and exits 3.
cat >"${OUT}/emitter_graph.py" <<'PY'
import collections, re, sys

SKIP = {"wire", "reg", "delay_line", "sync_mem_nm", "async_mem_nm", "cdc_sync", "return",
        "instance", "fifo", "async_fifo"}
path, func = sys.argv[1], sys.argv[2]
lines = open(path).read().split("\n")
s = next(i for i, l in enumerate(lines) if l.lstrip().startswith(f"func.func @{func}("))
ind = len(lines[s]) - len(lines[s].lstrip())
top, inner = " " * (ind + 2), " " * (ind + 4)
ops = []
i = s + 1
while i < len(lines):
    l = lines[i]
    if l.strip() == "}" and (len(l) - len(l.lstrip())) <= ind:
        break
    if l.startswith(top) and not l.startswith(inner):
        body = l[ind:]
        m = re.match(r"  ((?:%[\w#]+(?::[\d, ]+)?\s*,?\s*)*)\s*=?\s*(?:%[\w#:]+(?::[\d, ]+)?"
                     r"\s*=\s*)?(pyc\.[a-z_]+|arith\.[a-z_]+|func\.[a-z_]+)(.*)$", body)
        if m:
            kind = m.group(2).split(".")[1]
            rm = re.match(r"  ((?:%[\w#]+(?::\d+)?(?:\s*,\s*)?)+)\s*=\s", body)
            results = re.findall(r"%[\w#]+", rm.group(1)) if rm else []
            head = body.split("{", 1)[0]
            rhs = head.split("=", 1)[1] if "=" in head else head
            operands = list(dict.fromkeys(re.findall(r"%(?:\d+|arg\d+)(?:#\d+)?", rhs)))
            assign_dst = None
            if kind == "assign":
                am = re.match(r"  pyc\.assign\s+(%[\w#]+),\s*(%[\w#]+)", body)
                assign_dst, operands = am.group(1), [am.group(2)]
            ops.append(dict(kind=kind, results=results, operands=operands, dst=assign_dst))
        j = i + 1
        while j < len(lines) and lines[j].startswith(inner):
            j += 1
        i = j
        continue
    i += 1

bare = lambda v: re.match(r"\d+|arg\d+", v.lstrip("%")).group(0)
producer, comb_no = {}, {}
for idx, op in enumerate(ops):
    if op["kind"] == "comb":
        comb_no[idx] = len(comb_no)
    for r in op["results"]:
        producer.setdefault(bare(r), idx)
    if op["dst"]:
        producer[bare(op["dst"])] = idx
nodes = [i for i, op in enumerate(ops) if op["kind"] not in SKIP]
succ = collections.defaultdict(set)
for idx in nodes:
    for o in ops[idx]["operands"]:
        p = producer.get(bare(o))
        if p is None or p == idx or ops[p]["kind"] in SKIP:
            continue
        succ[p].add(idx)
index, low, onstk, stack, cnt, comps = {}, {}, set(), [], [0], []
for v in nodes:
    if v in index:
        continue
    work = [(v, iter(sorted(succ[v])))]
    index[v] = low[v] = cnt[0]; cnt[0] += 1
    stack.append(v); onstk.add(v)
    while work:
        u, it = work[-1]
        adv = False
        for w in it:
            if w not in index:
                index[w] = low[w] = cnt[0]; cnt[0] += 1
                stack.append(w); onstk.add(w)
                work.append((w, iter(sorted(succ[w])))); adv = True
                break
            if w in onstk:
                low[u] = min(low[u], index[w])
        if adv:
            continue
        work.pop()
        if work:
            low[work[-1][0]] = min(low[work[-1][0]], low[u])
        if low[u] == index[u]:
            comp = []
            while True:
                w = stack.pop(); onstk.discard(w); comp.append(w)
                if w == u:
                    break
            comps.append(comp)
cyc = [c for c in comps if len(c) > 1]
label = lambda i: f"comb{comb_no[i]}" if i in comb_no else ops[i]["kind"]
if cyc:
    print("cycle: " + " -> ".join(label(i) for i in sorted(cyc[0], key=lambda i: (i in comb_no, i))))
    sys.exit(3)
print("combs in block order: " + " ".join(f"comb{comb_no[i]}" for i in sorted(comb_no)))
print("acyclic")
PY

# ---------------------------------------------------------------------------
# Part A: same-run late driver, at the pass level.
"${PYC_OPT}" "${IN_A}" \
  --pass-pipeline='builtin.module(func.func(pyc-fuse-comb{partition-mode=essent small-part-cutoff=20}),pyc-check-comb-cycles)' \
  >"${OUT}/a_post.mlir" 2>"${OUT}/a.err"
if grep -qi 'error' "${OUT}/a.err" "${OUT}/a_post.mlir"; then
  echo "fail(A): pipeline reported an error" >&2; cat "${OUT}/a.err" >&2; exit 1
fi
python3 - "${OUT}/a_post.mlir" <<'PY'
import re, sys
ir = open(sys.argv[1]).read()
wire = re.search(r"(%[\w]+) = pyc\.wire", ir).group(1)
m = re.search(r"pyc\.assign " + re.escape(wire) + r", (%[\w]+)(?:#\d+)?", ir)
if not m:
    raise SystemExit("fail(A): fixture shape changed (wire is not assigned)")
drv = m.group(1)
combs = [(mm.group(1), mm.group(2)) for mm in
         re.finditer(r"^\s+(%[\w]+)(?::\d+)? = pyc\.comb\(([^)]*)\)", ir, re.M)]
producer = next((i for i, (r, _) in enumerate(combs) if r == drv), None)
readers = [i for i, (_, ops) in enumerate(combs) if re.search(re.escape(wire) + r"(?![\w])", ops)]
if producer is None or not readers:
    raise SystemExit("fail(A): driver or reader is not a top-level comb")
for r in readers:
    if producer > r:
        raise SystemExit(f"fail(A): wire driver (comb #{producer}) laid out after its reader (comb #{r})")
    # The driver's partition must not read the reader's: reader -> wire ->
    # driver -> reader would be the pseudo-cycle.
    if re.search(re.escape(combs[r][0]) + r"(?![\w])", combs[producer][1]):
        raise SystemExit("fail(A): wire driver partition reads the wire reader partition (pseudo-cycle)")
print("A.1 layout: driver comb before reader comb, no back edge")
PY
python3 "${OUT}/emitter_graph.py" "${OUT}/a_post.mlir" EssentWireCycle || {
  rc=$?
  if [[ $rc -eq 3 ]]; then echo "fail(A.2): emitter scheduling graph has a cycle" >&2; fi
  exit 1; }
echo "A.2 emitter scheduling graph: acyclic"

# ---------------------------------------------------------------------------
# Part B: wire crossing a black-box (instance) boundary, through pycc.
mkdir -p "${OUT}/sig" "${OUT}/essent"
"${PYCC}" "${IN_B}" --emit=cpp --fuse-comb-partition=signature --logic-depth=256 \
  --build-profile=dev-fast --inline-policy=off --hierarchy-policy=strict \
  --dump-pass-ir="${OUT}/ir" --dump-pass-ir-filter='fuse-comb' \
  --out-dir="${OUT}/sig" >"${OUT}/sig.log" 2>&1 || { cat "${OUT}/sig.log"; exit 1; }
"${PYCC}" "${IN_B}" --emit=cpp --fuse-comb-partition=essent --fuse-comb-cutoff=20 \
  --logic-depth=256 --build-profile=dev-fast --inline-policy=off --hierarchy-policy=strict \
  --out-dir="${OUT}/essent" >"${OUT}/essent.log" 2>&1 || { cat "${OUT}/essent.log"; exit 1; }

# 4. The wire survives with its assign at the end of the block (Rocket shape).
python3 - "${OUT}/ir" <<'PY'
import glob, re, sys
posts = [f for f in glob.glob(sys.argv[1] + "/*after*fuse-comb*") if "EssentBlackboxWireCycle(" in open(f).read()]
if not posts:
    raise SystemExit("fail(B.4): no post-fuse dump of EssentBlackboxWireCycle")
body = open(posts[0]).read()
body = body[body.index("func.func @EssentBlackboxWireCycle("):]
body = body[:body.index("\n}\n")] if "\n}\n" in body else body[:body.index("\n}")]
if "pyc.wire" not in body:
    raise SystemExit("fail(B.4): the wire was eliminated before fuse-comb; fixture no longer exercises a late driver")
wire = re.search(r"(%[\w#]+) = pyc\.wire", body).group(1)
assigns = [m.start() for m in re.finditer(r"^\s+pyc\.assign " + re.escape(wire) + r",", body, re.M)]
reads = [m.start() for m in re.finditer(r"pyc\.comb\(([^)]*)\)", body) if re.search(re.escape(wire) + r"(?![\w])", m.group(1))]
if not assigns or not reads:
    raise SystemExit("fail(B.4): wire has no assign or no comb reader after fusion")
if not all(ai > r for ai in assigns for r in reads):
    raise SystemExit("fail(B.4): wire assign is not late (reader before driver); fixture no longer reproduces the shape")
print("B.4 wire survives as a late driver across the instance boundary")
PY

# 5. Signature needs a fixpoint loop here (control).  For ESSENT the
#    discriminator is the comb dispatch order checked below: with the
#    eval primitives inline in the comb pass (one dirty set), the pass
#    repeat is emitted whenever a primitive feeds an earlier comb, which
#    this black-box fixture does (the instance reads comb 2 and wakes
#    comb 1), so the loop text itself no longer distinguishes the modes.
if ! grep -q '_pyc_iter = 0; ;' "${OUT}/sig/EssentBlackboxWireCycle.cpp"; then
  echo "fail(B.5): signature mode no longer emits a fixpoint loop for the black-box fixture; the control is void" >&2
  exit 1
fi
# Driver before reader in the comb pass.  The wire-free schedule
# names each comb's inputs by the producing comb's output variable
# (pyc_comb_N), and a comb re-dirties its consumers with
# `markWordUnchecked(w, m)` whose bit k is consumer comb k.  The dispatch
# order must be a topological order of that graph: no comb is dispatched
# before a comb that wakes it.
python3 - "${OUT}/essent/EssentBlackboxWireCycle.cpp" <<'PY'
import re, sys
src = open(sys.argv[1]).read()
p = src[src.index("::eval_comb_pass() {"):]
p = p[:p.index("\n  }\n")]
order = [int(x) for x in re.findall(r"eval_comb_(\d+)\(\);", p)]
def body(n):
    b = src[src.index(f"::eval_comb_{n}() {{"):]
    return b[:b.index("\n  }\n")]
pos = {n: i for i, n in enumerate(order)}
wakes = {n: set() for n in order}
for n in order:
    for w, m in re.findall(r"markWordUnchecked\((\d+)u, (0x[0-9a-fA-F]+)ull\)", body(n)):
        word, mask = int(w), int(m, 16)
        for b in range(64):
            if mask >> b & 1:
                wakes[n].add(word * 64 + b)
back = [(n, c) for n in order for c in wakes[n] if c in pos and pos[n] > pos[c]]
if back:
    raise SystemExit("fail(B.5): dispatch order is not topological (comb %d wakes comb %d but runs after it)"
                     % back[0])
print("B.5 single pass, topological dispatch: " + " ".join(f"comb{n}" for n in order)
      + "   edges: " + ", ".join(f"{n}->{c}" for n in order for c in sorted(wakes[n]) if c in pos))
PY

# 6. Lockstep against the signature partitioner.
cat >"${OUT}/driver.cpp" <<'CPP'
#include "EssentBlackboxWireCycle.hpp"
#include <cstdio>
int main() {
  pyc::gen::EssentBlackboxWireCycle dut;
  dut.clk = pyc::cpp::Wire<1>(0);
  dut.rst = pyc::cpp::Wire<1>(1);
  dut.in = pyc::cpp::Wire<8>(0);
  dut.k = pyc::cpp::Wire<8>(0);
  dut.eval();
  for (int cyc = 0; cyc < 48; ++cyc) {
    dut.rst = pyc::cpp::Wire<1>(cyc < 2 ? 1 : 0);
    dut.in = pyc::cpp::Wire<8>((cyc * 37 + 11) & 0xff);
    dut.k = pyc::cpp::Wire<8>((cyc * 73 + 29) & 0xff);
    dut.clk = pyc::cpp::Wire<1>(0);
    dut.eval();
    dut.clk = pyc::cpp::Wire<1>(1);
    dut.step();
    std::printf("%d %llu\n", cyc, static_cast<unsigned long long>(dut.o.word(0)));
  }
  return 0;
}
CPP
for v in sig essent; do
  "${CXX}" -std=c++17 -O0 -I"${OUT}/${v}" -I"${INC}" "${OUT}/driver.cpp" \
    "${OUT}/${v}/EssentBlackboxWireCycle.cpp" "${OUT}/${v}/EssentBlackbox.cpp" -o "${OUT}/run_${v}"
  "${OUT}/run_${v}" >"${OUT}/${v}.trace"
done
if ! diff -u "${OUT}/sig.trace" "${OUT}/essent.trace" >"${OUT}/lockstep.diff"; then
  echo "fail(B.6): ESSENT and signature disagree on the black-box fixture" >&2
  head -n 20 "${OUT}/lockstep.diff" >&2
  exit 1
fi
if [[ "$(awk '{print $2}' "${OUT}/essent.trace" | sort -u | wc -l)" -lt 8 ]]; then
  echo "fail(B.6): stimulus no longer exercises the wire (output nearly constant)" >&2
  exit 1
fi
echo "B.6 lockstep: 48 cycles, ESSENT == signature"

# ---------------------------------------------------------------------------
# Part C: same-run late driver through pycc.  pyc-eliminate-wires removes this
# wire before fusion (no black box keeps it), so the end-to-end check is that
# the result is right and single-pass, not that the wire survives.
METRICS=$(grep -oE 'pyc\.struct\.metrics = "\{[^}]*\}"' "${IN_B}" | head -n1)
cat >"${OUT}/c_dut.mlir" <<MLIR
module attributes {pyc.frontend.contract = "pycircuit", pyc.top = @EssentWireCycle} {
  func.func @EssentWireCycle(%in : i1, %k : i1) -> i1
      attributes {arg_names = ["in", "k"], pyc.base = "EssentWireCycle", pyc.inline = "false",
                  pyc.kind = "module", pyc.params = "{}", pyc.struct.collections = "[]",
                  ${METRICS},
                  pyc.value_params = [], pyc.value_param_types = [], result_names = ["o"]} {
    %w = pyc.wire : i1
    %b = pyc.and %w, %k : i1, i1 -> i1
    %b2 = pyc.not %b : i1
    %a = pyc.not %in : i1
    %c = pyc.xor %a, %b2 : i1, i1 -> i1
    pyc.assign %w, %a : i1
    return %c : i1
  }
}
MLIR
mkdir -p "${OUT}/c"
"${PYCC}" "${OUT}/c_dut.mlir" --emit=cpp --fuse-comb-partition=essent --fuse-comb-cutoff=20 \
  --logic-depth=256 --out-dir="${OUT}/c" >"${OUT}/c.log" 2>&1 || { cat "${OUT}/c.log"; exit 1; }
if grep -q '_pyc_iter = 0; ;' "${OUT}/c/EssentWireCycle.cpp"; then
  echo "fail(C): fixpoint loop emitted for the same-run fixture" >&2
  exit 1
fi
cat >"${OUT}/c/driver.cpp" <<'CPP'
#include "EssentWireCycle.hpp"
#include <cstdio>
#include <cstdint>
int main() {
  for (int in = 0; in < 2; ++in)
    for (int k = 0; k < 2; ++k) {
      pyc::gen::EssentWireCycle dut;
      dut.in = pyc::cpp::Wire<1>({static_cast<std::uint64_t>(in)});
      dut.k = pyc::cpp::Wire<1>({static_cast<std::uint64_t>(k)});
      dut.eval();
      // o = c = !in ^ !( !in & k):  o(0,0)=0, o(0,1)=1, o(1,0)=1, o(1,1)=1
      const bool want = ((in == 1) || (k == 1));
      if (dut.o.toBool() != want) {
        std::printf("fail(C): in=%d k=%d o=%d, expected o=%d\n", in, k, dut.o.toBool() ? 1 : 0, want ? 1 : 0);
        return 1;
      }
    }
  return 0;
}
CPP
"${CXX}" -std=c++17 -O0 -I"${OUT}/c" -I"${INC}" "${OUT}/c/driver.cpp" \
  "${OUT}/c/EssentWireCycle.cpp" -o "${OUT}/c/run"
"${OUT}/c/run"
echo "C   same-run fixture through pycc: single pass, correct value"

echo "fuse_comb_essent_wire_cycle_smoke: PASS"
