from __future__ import annotations

from pathlib import Path

from pycircuit import Tb, module, testbench
from pycircuit import ext as extmod

_MANIFEST = str(Path(__file__).resolve().parent / "ext" / "ext_acc128.toml")
_NEGEDGE = str(Path(__file__).resolve().parent / "ext_negedge" / "ext_negedge.toml")

INCS = [(1 << 64) + 3, (1 << 100) | 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF, 5, (1 << 127) | 1, 7]


@module
def _acc(m):
    clk = m.clock("clk")
    rst = m.reset("rst")
    inc = m.input("inc", width=128)
    fb = m.new_wire(width=128)
    q = extmod.instance(m, _MANIFEST, name="u_acc", clk=clk, rst=rst, d=fb)
    m.assign(fb, q + inc)
    m.output("q", q)


@module
def _half(m):
    clk = m.clock("clk")
    rst = m.reset("rst")
    count = m.out("count", clk=clk, rst=rst, width=8, init=0)
    count.set(count.out() + 1)
    held = extmod.instance(m, _NEGEDGE, name="u_neg", clk=clk, rst=rst, d=count.out() + 10)
    taken = m.out("taken", clk=clk, rst=rst, width=8, init=0)
    taken.set(held)
    m.output("q", taken)


@module
def build(m):
    clk = m.clock("clk")
    rst = m.reset("rst")
    inc = m.input("inc", width=128)
    m.output("q", m.instance(_acc, name="u_child", clk=clk, rst=rst, inc=inc))
    count = m.out("count", clk=clk, rst=rst, width=8, init=0)
    count.set(count.out() + 1)
    held = extmod.instance(m, _NEGEDGE, name="u_neg", clk=clk, rst=rst, d=count.out() + 10)
    taken = m.out("taken", clk=clk, rst=rst, width=8, init=0)
    taken.set(held)
    m.output("half_top", taken)
    m.output("half_child", m.instance(_half, name="u_half", clk=clk, rst=rst))


build.__pycircuit_name__ = "ext_nested_clock"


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
        t.expect("half_top", 11 + i, at=i)
        t.expect("half_child", 11 + i, at=i)
    t.finish(at=len(INCS) + 2)
