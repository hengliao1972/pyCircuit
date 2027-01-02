#!/usr/bin/env python3
"""State-loop lowering must not change behavior: emit each state fixture with
and without --state-loop, compile the same driver against both headers, and
require identical cycles/checksum (the drivers also assert a software model)."""

from __future__ import annotations

import argparse
import os
import re
import tempfile
from pathlib import Path

from _state_model_check import DEFAULT_BUILD, compile_cpp, emit, result

HERE = Path(__file__).resolve().parent
FIXTURES = (
    ("state_delay_tap_codegen.mlir", "state_delay_tap_model.cpp"),
    ("state_retime_codegen.mlir", "state_retime_model.cpp"),
    # Named stages become lazy tap probes (DelayLoop::TapView registration).
    ("state_loop_probe.mlir", "state_delay_tap_model.cpp"),
    # State wired through pyc.wire/pyc.assign must stay a dependency.
    ("state_wire_control.mlir", "state_wire_control_model.cpp"),
    # Fused commit walk: pending-only visits must keep every control shape
    # (port/comb/constant enable, two resets, always-marked lane, two pending
    # words, probe-bound lanes) identical to the per-object registers.
    ("state_fused_pending.mlir", "state_fused_pending_model.cpp"),
    # The same walk in a parent and in an instantiated child.
    ("state_fused_pending_hier.mlir", "state_fused_pending_hier_model.cpp"),
    # Reset slow path: hoisted reset reads across fused/phased/delay loops,
    # two reset signals, always-marked lanes, and quiet reset releases.
    ("state_reset_hoist.mlir", "state_reset_hoist_model.cpp"),
)


def check_reset_hoist(text: str, source: str) -> None:
    """Loop paths must not read reset per loop: one hoisted read per signal in
    tick_sample drives reset/fast verbs and the fused reset mask."""
    reads = re.findall(r"_pyc_rst_\d+ = (\w+)\.toBool\(\);", text)
    if not reads:
        raise AssertionError(f"{source}: reset signal not hoisted")
    if re.search(r"\.compute\(", text):
        raise AssertionError(f"{source}: loop compute still reads reset per loop")
    if "fused_commit(_pyc_comb_dirty)" in text:
        raise AssertionError(f"{source}: fused commit still reads reset per loop")
    if re.search(r"reg_loop_\w+_phased", text):
        for verb in ("compute_fast", "compute_reset"):
            if not re.search(r"reg_loop_\w+\." + verb + r"\(", text):
                raise AssertionError(f"{source}: missing reg loop {verb}")
    if "DelayLoop " in text:
        for verb in ("compute_fast", "compute_reset"):
            if not re.search(r"delay_loop_\d+\." + verb + r"\(", text):
                raise AssertionError(f"{source}: missing delay loop {verb}")
    if "_pyc_fused_rst_mask_" in text:
        for verb in ("fused_commit_fast", "fused_commit_reset"):
            if verb + "(_pyc_comb_dirty)" not in text:
                raise AssertionError(f"{source}: missing fused {verb}")


def check_pending_walk(text: str, source: str) -> None:
    """The fused walk visits a loop only when its pending bit is set, so every
    lane mark published by a comb result must arm the same loop in the same
    publish block, and every loop must own one pending bit."""
    if "_pyc_fused_loops" not in text:
        return
    marks = re.findall(
        r"_pyc_fused_pending\.data\(\) \+ (\d+)u, 0x([0-9a-f]+)ull", text)
    loops = re.findall(r"_pyc_fused_loops\[(\d+)\] = ", text)
    bits = [int(m, 16) for _, m in marks]
    if len(bits) != len(loops) or any(m & (m - 1) for m in bits) or 0 in bits:
        raise AssertionError(f"{source}: fused loops without a pending bit")
    if "__builtin_ctzll" not in text:
        raise AssertionError(f"{source}: pending walk is not bit-scanned")
    block, depth = [], 0
    for line in text.splitlines():
        if not block and re.match(r"\s*if \(pyc_comb_\d+ != ", line):
            block, depth = [line], 1
            continue
        if not block:
            continue
        block.append(line)
        depth += line.count("{") - line.count("}")
        if depth == 0:
            if "_pyc_lane_marks_" in block and not any(
                    "_pyc_fused_pending[" in b for b in block):
                raise AssertionError(
                    f"{source}: lane mark published without pending arm")
            block = []


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--pycc", type=Path, default=DEFAULT_BUILD / "pycc")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="pyc-state-loop-", dir="/tmp") as path:
        temp = Path(path)
        for source, driver in FIXTURES:
            outputs = {}
            for mode, flag in (("loop", "--state-loop=true"),
                               ("flat", "--state-loop=false")):
                header = temp / f"{source}.{mode}.hpp"
                emit(args.pycc, HERE / source, header, flag)
                text = header.read_text(encoding="utf-8")
                looped = "RegLoop " in text or "DelayLoop " in text
                if looped != (mode == "loop"):
                    raise AssertionError(f"{source} {mode}: loop lowering={looped}")
                if mode == "loop":
                    check_pending_walk(text, source)
                    check_reset_hoist(text, source)
                i = text.find("if (_pyc_fused_rise)")
                j = text.find("void tick_commit()")
                if mode == "loop" and i >= 0 and j > i:
                    # The fused commit must stay single-phase and table-
                    # driven: direct_commit_fast() with no per-lane emitted dirty
                    # tests. A fused loop whose lanes feed no comb (all
                    # fanout retimed away) legitimately emits a bare
                    # direct_commit() — the empty wake table + apply() would
                    # be dead code — so only pair tables with .apply() when
                    # one is emitted.
                    seg = text[i:j]
                    table_driven = "direct_commit_fast()" in seg or \
                            "fused_commit_fast(_pyc_comb_dirty)" in seg
                    if not table_driven or \
                            "_pyc_commit_changed_" in seg or \
                            ("FusedLaneWake<" in seg and ".apply(" not in seg):
                        raise AssertionError(
                            f"{source}: fused wake missing table-driven walk")
                for line in text.splitlines():
                    if "LaneWake" in line and \
                            line.count("{") != line.count("}"):
                        raise AssertionError(
                            f"{source}: unbalanced LaneWake table line")
                # The phased commit walk is table-driven too: no per-lane
                # emitted dirty tests on a reg loop's commit bitmap remain.
                if mode == "loop" and "_pyc_loop_dirty_" in text:
                    raise AssertionError(
                        f"{source}: stale per-lane reg loop commit walk")
                binary = temp / f"{source}.{mode}.bin"
                compile_cpp(args.cxx, header, binary, HERE / driver)
                outputs[mode] = result([str(binary)])
            if outputs["loop"] != outputs["flat"]:
                raise AssertionError(f"{source}: loop/flat mismatch {outputs}")
            cycles, checksum = outputs["loop"]
            print(f"{source}: loop == flat over {cycles} cycles "
                  f"(checksum={checksum})")


if __name__ == "__main__":
    main()
