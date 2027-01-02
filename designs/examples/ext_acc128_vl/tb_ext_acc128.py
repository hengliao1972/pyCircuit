"""Testbench for ext_acc128: q accumulates inc at each clock edge."""
from __future__ import annotations

import sys
from pathlib import Path

from pycircuit import Tb, testbench

_THIS_DIR = Path(__file__).resolve().parent
if str(_THIS_DIR) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR))

from ext_acc128 import build  # noqa: E402,F401  (design entry for the CLI)

INCS = [(1 << 64) + 3, (1 << 100) | 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF, 5, (1 << 127) | 1, 7]


@testbench
def tb(t: Tb) -> None:
    t.clock("clk")
    t.reset("rst", cycles_asserted=2, cycles_deasserted=1)
    t.timeout(64)
    for i, v in enumerate(INCS):
        t.drive("inc", v, at=i)
    acc = 0
    for i, v in enumerate(INCS):
        acc = (acc + v) % (1 << 128)
        t.expect("q", acc, at=i)
    t.finish(at=len(INCS) + 2)
