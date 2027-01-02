"""Frontend coverage for async_mem_nm / sync_mem_nm port and init encoding."""

from __future__ import annotations

import pytest

from pycircuit import CycleAwareCircuit


def _async_circuit(init=bytes(range(32)), data_width=32):
    circuit = CycleAwareCircuit("mem_ports")
    domain = circuit.create_domain("clk")
    clk = domain.clock_domain.clk
    ra0 = circuit.input("ra0", width=5)
    ra1 = circuit.input("ra1", width=5)
    rv = circuit.input("rv", width=1)
    wv0 = circuit.input("wv0", width=1)
    wa0 = circuit.input("wa0", width=5)
    wd0 = circuit.input("wd0", width=data_width)
    ws0 = circuit.input("ws0", width=data_width // 8)
    wv1 = circuit.input("wv1", width=1)
    wa1 = circuit.input("wa1", width=5)
    wd1 = circuit.input("wd1", width=data_width)
    ws1 = circuit.input("ws1", width=data_width // 8)
    rdatas = circuit.async_mem_nm(
        clk,
        [ra0, (rv, ra1)],
        [(wv0, wa0, wd0, ws0), (wv1, wa1, wd1, ws1)],
        depth=32,
        name="mem",
        init=init,
    )
    circuit.output("r0", rdatas[0])
    circuit.output("r1", rdatas[1])
    return circuit


def test_async_mem_nm_ports_and_init_are_encoded() -> None:
    mlir = _async_circuit().emit_mlir()
    line = next(line for line in mlir.splitlines() if "pyc.async_mem_nm" in line)
    assert "rd_ports = 2" in line
    assert "wr_ports = 2" in line
    assert "operandSegmentSizes = array<i32: 2, 2, 2, 2, 2, 2, 1>" in line
    assert 'init = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"' in line


def test_async_mem_nm_accepts_bare_raddr() -> None:
    mlir = _async_circuit().emit_mlir()
    assert "pyc.constant 1 : i1" in mlir


def test_sync_mem_nm_init_is_encoded() -> None:
    circuit = CycleAwareCircuit("sync_init")
    domain = circuit.create_domain("clk")
    clk = domain.clock_domain.clk
    ra = circuit.input("ra", width=3)
    rv = circuit.input("rv", width=1)
    wv = circuit.input("wv", width=1)
    wa = circuit.input("wa", width=3)
    wd = circuit.input("wd", width=32)
    ws = circuit.input("ws", width=4)
    rdatas = circuit.sync_mem_nm(
        clk, [(rv, ra)], [(wv, wa, wd, ws)], depth=8, name="mem", init=bytes(range(32))
    )
    circuit.output("r", rdatas[0])
    line = next(line for line in circuit.emit_mlir().splitlines() if "pyc.sync_mem_nm" in line)
    assert 'init = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"' in line


def test_async_mem_nm_rejects_bad_init_length() -> None:
    with pytest.raises(ValueError, match="init must be 32 bytes"):
        _async_circuit(init=b"\x00")


def test_async_mem_nm_rejects_non_byte_width() -> None:
    with pytest.raises(ValueError, match="multiple of 8"):
        _async_circuit(data_width=12)


def test_async_mem_nm_rejects_bad_ren_type() -> None:
    circuit = CycleAwareCircuit("bad_ren")
    domain = circuit.create_domain("clk")
    clk = domain.clock_domain.clk
    ra = circuit.input("ra", width=5)
    bad = circuit.input("bad", width=2)
    wv = circuit.input("wv", width=1)
    wa = circuit.input("wa", width=5)
    wd = circuit.input("wd", width=32)
    ws = circuit.input("ws", width=4)
    with pytest.raises(TypeError, match="ren must be i1"):
        circuit.async_mem_nm(
            clk, [(bad, ra)], [(wv, wa, wd, ws)], depth=32, name="mem"
        )
