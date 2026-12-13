from __future__ import annotations

from pycircuit import Circuit, module


@module
def child(m: Circuit, clk, rst, en, d):
    state = m.reg(clk, rst, en, d, init=0)
    return state.q


@module
def build(m: Circuit) -> None:
    clk = m.clock("clock")
    rst = m.reset("reset")
    en = m.input("enable", width=1)
    d = m.input("d", width=8)
    q0 = m.instance(child, name="u_child0", clk=clk, rst=rst, en=en, d=d).read()
    q1 = m.instance(child, name="u_child1", clk=clk, rst=rst, en=en, d=q0).read()
    m.output("q", q1)


build.__pycircuit_name__ = "tick_nopoll_instance"
