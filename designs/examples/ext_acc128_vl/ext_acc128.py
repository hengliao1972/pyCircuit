"""ext_acc128: accumulator whose register is a Verilog-only ext module."""
from __future__ import annotations

from pathlib import Path

from pycircuit import CycleAwareCircuit, CycleAwareDomain

_MANIFEST = str(Path(__file__).resolve().parent / "ext" / "ext_acc128.toml")


def build(m: CycleAwareCircuit, domain: CycleAwareDomain) -> None:
    from pycircuit import ext as extmod

    inc = m.input("inc", width=128)
    fb = m.new_wire(width=128)
    q = extmod.instance(m, _MANIFEST, name="u_acc", clk=domain.clock_domain.clk, rst=domain.clock_domain.rst, d=fb)
    m.assign(fb, q + inc)
    m.output("q", q)


build.__pycircuit_name__ = "ext_acc128_top"
