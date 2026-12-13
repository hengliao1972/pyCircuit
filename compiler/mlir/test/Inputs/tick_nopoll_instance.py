from __future__ import annotations

from pycircuit import Circuit, module


@module
def child(m: Circuit, clk, rst, en, d):
    state = m.reg(clk, rst, en, d, init=0xA5)
    return state.q


@module
def comb_child(m: Circuit, a, mask):
    return a & mask


@module
def build(m: Circuit) -> None:
    clk = m.clock("clock")
    rst = m.reset("reset")
    en = m.input("enable", width=1)
    d = m.input("d", width=8)
    mask = m.input("mask", width=8)
    q0 = m.instance(child, name="u_child0", clk=clk, rst=rst, en=en, d=d).read()
    q1 = m.instance(child, name="u_child1", clk=clk, rst=rst, en=en, d=q0).read()
    comb = m.instance(comb_child, name="u_comb", a=d, mask=mask).read()
    m.output("q0", q0)
    m.output("q", q1)
    m.output("comb_out", comb)


build.__pycircuit_name__ = "tick_nopoll_instance"
