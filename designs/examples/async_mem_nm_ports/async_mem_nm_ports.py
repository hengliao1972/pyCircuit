from __future__ import annotations

from pycircuit import compile_cycle_aware, CycleAwareCircuit, CycleAwareDomain, u


def build(
    m: CycleAwareCircuit,
    domain: CycleAwareDomain,
    depth: int = 64,
    data_width: int = 32,
    addr_width: int = 6,
) -> None:
    """2-read x 2-write async memory plus an initialized read-only ROM."""
    clk = domain.clock_domain.clk
    sw = data_width // 8

    reads = [
        (m.input("rv0", width=1), m.input("ra0", width=addr_width)),
        (m.input("rv1", width=1), m.input("ra1", width=addr_width)),
    ]
    writes = [
        (
            m.input(f"wv{i}", width=1),
            m.input(f"wa{i}", width=addr_width),
            m.input(f"wd{i}", width=data_width),
            m.input(f"ws{i}", width=sw),
        )
        for i in range(2)
    ]

    mem_init = bytes((i * 7 + 3) & 0xFF for i in range(depth))
    rdatas = m.async_mem_nm(
        clk, reads, writes, depth=depth, name="mem_nm", init=mem_init
    )
    for i, rd in enumerate(rdatas):
        m.output(f"rdata{i}", rd)

    rom_init = bytes((0xA5 ^ i) & 0xFF for i in range(depth))
    rom = m.async_mem(
        clk,
        raddr=m.input("rom_addr", width=addr_width),
        wvalid=u(1, 0),
        waddr=u(addr_width, 0),
        wdata=u(data_width, 0),
        wstrb=u(sw, 0),
        depth=depth,
        name="rom",
        init=rom_init,
    )
    m.output("rom_rdata", rom)


build.__pycircuit_name__ = "async_mem_nm_ports"


if __name__ == "__main__":
    print(
        compile_cycle_aware(
            build, name="async_mem_nm_ports", eager=True, depth=64, data_width=32, addr_width=6
        ).emit_mlir()
    )
