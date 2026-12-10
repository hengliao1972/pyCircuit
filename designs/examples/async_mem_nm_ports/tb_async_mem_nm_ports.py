from __future__ import annotations

import sys
from pathlib import Path

from pycircuit import CycleAwareTb, Tb, compile_cycle_aware, testbench

_THIS_DIR = Path(__file__).resolve().parent
if str(_THIS_DIR) not in sys.path:
    sys.path.insert(0, str(_THIS_DIR))

from async_mem_nm_ports import build  # noqa: E402
from async_mem_nm_ports_config import DEFAULT_PARAMS, TB_PRESETS  # noqa: E402


def _word(data: bytes, addr: int, width: int) -> int:
    n = width // 8
    return int.from_bytes(data[addr : addr + n], "little")


@testbench
def tb(t: Tb) -> None:
    tb = CycleAwareTb(t)
    p = TB_PRESETS["smoke"]
    tb.clock("clk")
    tb.reset("rst", cycles_asserted=2, cycles_deasserted=1)
    tb.timeout(int(p["timeout"]))

    mem_init = bytes((i * 7 + 3) & 0xFF for i in range(DEFAULT_PARAMS["depth"]))
    rom_init = bytes((0xA5 ^ i) & 0xFF for i in range(DEFAULT_PARAMS["depth"]))

    for i in range(2):
        tb.drive(f"rv{i}", 0)
        tb.drive(f"ra{i}", 0)
        tb.drive(f"wv{i}", 0)
        tb.drive(f"wa{i}", 0)
        tb.drive(f"wd{i}", 0)
        tb.drive(f"ws{i}", 0)
    tb.drive("rom_addr", 0)

    # The primitive's initial block runs at time 0; wait for one edge so the
    # testbench and memory initial blocks cannot race.
    tb.next()

    # Time-0 init is visible before any write.
    tb.drive("rv0", 1)
    tb.drive("rv1", 1)
    tb.drive("ra0", 0)
    tb.drive("ra1", 4)
    tb.drive("rom_addr", 0)
    tb.expect("rdata0", _word(mem_init, 0, 32), phase="pre")
    tb.expect("rdata1", _word(mem_init, 4, 32), phase="pre")
    tb.expect("rom_rdata", _word(rom_init, 0, 32), phase="pre")

    tb.next()  # cycle 1: same-address conflict + read-during-write
    tb.drive("ra0", 8)
    tb.drive("ra1", 8)
    tb.drive("wv0", 1)
    tb.drive("wa0", 8)
    tb.drive("wd0", 0x11111111)
    tb.drive("ws0", 0xF)
    tb.drive("wv1", 1)
    tb.drive("wa1", 8)
    tb.drive("wd1", 0x22222222)
    tb.drive("ws1", 0xF)
    tb.expect("rdata0", _word(mem_init, 8, 32), phase="pre", msg="async RDW must be old data")
    tb.expect("rdata0", 0x22222222, phase="post", msg="higher write port must win")

    tb.next()  # cycle 2: committed value
    tb.drive("wv0", 0)
    tb.drive("wv1", 0)
    tb.drive("ra0", 8)
    tb.drive("ra1", 8)
    tb.expect("rdata0", 0x22222222, phase="pre")
    tb.expect("rdata1", 0x22222222, phase="pre")

    tb.next()  # cycle 3: partial strobe on port 0
    tb.drive("wv0", 1)
    tb.drive("wa0", 8)
    tb.drive("wd0", 0xDEADBEEF)
    tb.drive("ws0", 0x2)

    tb.next()  # cycle 4: only byte 1 changed
    tb.drive("wv0", 0)
    tb.drive("ws0", 0)
    tb.drive("ra0", 8)
    tb.expect("rdata0", 0x2222BE22, phase="pre")

    tb.next()  # cycle 5: ren gates the combinational read to 0
    tb.drive("rv0", 0)
    tb.drive("ra0", 0)
    tb.expect("rdata0", 0, phase="pre")

    tb.next()  # cycle 6: ren re-enables the read
    tb.drive("rv0", 1)
    tb.expect("rdata0", _word(mem_init, 0, 32), phase="pre")

    tb.next()  # cycle 7: ROM read at another address
    tb.drive("rom_addr", 4)
    tb.expect("rom_rdata", _word(rom_init, 4, 32), phase="pre")

    tb.finish(at=int(p["finish"]))


if __name__ == "__main__":
    print(compile_cycle_aware(build, name="tb_async_mem_nm_ports_top", eager=True, **DEFAULT_PARAMS).emit_mlir())
