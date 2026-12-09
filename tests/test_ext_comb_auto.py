"""[module] auto_cut_comb: input->output combinational dependency derived from ext Verilog."""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest
from pycircuit import ext_comb
from pycircuit.design import DesignError
from pycircuit.ext import ext_module_mlir, parse_manifest

_ROOT = Path(__file__).resolve().parents[1]
needs_yosys = pytest.mark.skipif(shutil.which("yosys") is None, reason="yosys not installed")

_RULES = """module m(input clk, input rst_n, input en, input we, input [7:0] wd, input [3:0] wa,
  input [7:0] d, input [3:0] ra, input [3:0] rb, output [7:0] yc, output reg [7:0] qa,
  output reg [7:0] qb, output reg [7:0] qs, output [7:0] qm, output reg [7:0] qr, output [7:0] yl);
  reg [7:0] mem [0:15];
  reg [7:0] l;
  always @(posedge clk) if (we) mem[wa] <= wd;
  assign yc = d + wd;
  always @(posedge clk or negedge rst_n) if (!rst_n) qa <= 0; else if (en) qa <= d;
  always @(posedge clk or negedge rst_n) if (!rst_n) qb <= mem[rb]; else qb <= d;
  always @(posedge clk) if (rst_n) qs <= 0; else qs <= d;
  assign qm = mem[ra];
  always @(posedge clk) qr <= mem[rb];
  always @* if (en) l = d;
  assign yl = l;
endmodule
"""
_RULES_PORTS = [
    ("clk", "clock", 1), ("rst_n", "reset", 1), ("en", "in", 1), ("we", "in", 1), ("wd", "in", 8),
    ("wa", "in", 4), ("d", "in", 8), ("ra", "in", 4), ("rb", "in", 4), ("yc", "out", 8),
    ("qa", "out", 8), ("qb", "out", 8), ("qs", "out", 8), ("qm", "out", 8), ("qr", "out", 8),
    ("yl", "out", 8),
]

_ACC = """module m(input clk, input rst, input [7:0] d, output reg [7:0] q, output [7:0] y);
  always @(posedge clk) if (rst) q <= 0; else q <= q + d;
  assign y = d ^ 8'h5a;
endmodule
"""
_ACC_PORTS = [("clk", "clock", 1), ("rst", "reset", 1), ("d", "in", 8), ("q", "out", 8), ("y", "out", 8)]


def _manifest(
    tmp_path: Path, verilog: str, ports: list[tuple[str, str, int]], cut: str = "", name: str = "m", auto: bool = False
) -> Path:
    (tmp_path / "m.v").write_text(verilog)
    text = f'[module]\nname = "{name}"\n' + (f"auto_cut_comb = {str(auto).lower()}\n" if auto else "")
    text += "".join(f'[[ports]]\nname = "{n}"\ndir = "{d}"\nwidth = {w}\n' for n, d, w in ports)
    m = tmp_path / "m.toml"
    m.write_text(text + f'[backends.verilog]\ntop = "{name}"\nfiles = ["m.v"]\n' + cut)
    return m


def _support(tmp_path: Path, verilog: str, ports: list[tuple[str, str, int]]) -> dict[str, set[str]]:
    decl = parse_manifest(_manifest(tmp_path, verilog, ports))
    cut = ext_comb.auto_comb_cut(
        [tmp_path / "m.v"], decl.verilog_top, decl.inputs, decl.outputs
    )
    return {
        o.name: {i.name for i in decl.inputs if o.name not in cut.get(i.name, ())} for o in decl.outputs
    }


def _mem_cell(rd_clk: str, wr_clk: str) -> dict:
    """Two read ports (0: resettable, 1: plain) and one write port over a 4x2 memory."""
    return {
        "type": "$mem_v2",
        "parameters": {
            "ABITS": "10", "WIDTH": "10", "RD_PORTS": "10", "WR_PORTS": "1",
            "RD_CLK_ENABLE": rd_clk, "WR_CLK_ENABLE": wr_clk,
        },
        "connections": {
            "RD_ADDR": [2, 3, 4, 5], "RD_DATA": [10, 11, 12, 13], "RD_EN": ["1", "1"],
            "RD_ARST": [1, "0"], "WR_ADDR": [2, 3], "WR_DATA": [6, 7], "WR_EN": ["1"],
        },
        "port_directions": {
            "RD_ADDR": "input", "RD_DATA": "output", "RD_EN": "input", "RD_ARST": "input",
            "WR_ADDR": "input", "WR_DATA": "input", "WR_EN": "input",
        },
    }


def _mem_module(cell: dict) -> dict:
    return {
        "ports": {
            "rst": {"direction": "input", "bits": [1]}, "a": {"direction": "input", "bits": [2, 3]},
            "b": {"direction": "input", "bits": [4, 5]}, "wd": {"direction": "input", "bits": [6, 7]},
            "o0": {"direction": "output", "bits": [10, 11]}, "o1": {"direction": "output", "bits": [12, 13]},
        },
        "cells": {"mem": cell},
    }


@pytest.mark.parametrize(
    "rd_clk, support",
    [
        ("10", {"o0": {"rst", "a"}, "o1": set()}),  # port 0 async: address reaches the data
        ("01", {"o0": {"rst"}, "o1": {"b"}}),  # port 0 sync: only its async reset reaches the data
        ("00", {"o0": {"rst", "a"}, "o1": {"b"}}),
    ],
)
def test_mem_read_ports(rd_clk: str, support: dict) -> None:
    assert ext_comb._support(_mem_module(_mem_cell(rd_clk, "1")))[2] == support


def test_mem_async_write_keeps_every_path() -> None:
    everything = {"rst", "a", "b", "wd"}
    assert ext_comb._support(_mem_module(_mem_cell("10", "0")))[2] == {"o0": everything, "o1": everything}


@needs_yosys
def test_support_rules(tmp_path: Path) -> None:
    assert _support(tmp_path, _RULES, _RULES_PORTS) == {
        "yc": {"d", "wd"},
        "qa": {"rst_n"},  # async reset: d and en are sampled at the edge
        "qb": {"rb", "rst_n"},  # async load of a memory read
        "qs": set(),  # sync reset
        "qm": {"ra"},  # async read: the write port only acts at the edge
        "qr": set(),  # sync read
        "yl": {"d", "en"},  # latch is transparent
    }


@needs_yosys
def test_async_write_memory_is_not_cut(tmp_path: Path) -> None:
    verilog = """module m(input [3:0] wa, input [7:0] wd, input [3:0] ra, output [7:0] rd, output sel);
  reg [7:0] mem [0:15];
  always @* mem[wa] = wd;
  assign rd = mem[ra];
  assign sel = wa[0];
endmodule
"""
    ports = [("wa", "in", 4), ("wd", "in", 8), ("ra", "in", 4), ("rd", "out", 8), ("sel", "out", 1)]
    assert _support(tmp_path, verilog, ports) == {"rd": {"wa", "wd", "ra"}, "sel": {"wa"}}


@needs_yosys
def test_auto_derives_registered_pairs(tmp_path: Path) -> None:
    cut = parse_manifest(_manifest(tmp_path, _ACC, _ACC_PORTS, auto=True)).comb_cut
    assert cut == (("clk", ("q", "y")), ("d", ("q",)), ("rst", ("q", "y")))


@needs_yosys
def test_auto_merges_with_manual(tmp_path: Path) -> None:
    cut = parse_manifest(_manifest(tmp_path, _ACC, _ACC_PORTS, '[comb_cut]\nd = ["y"]\n', auto=True)).comb_cut
    assert dict(cut)["d"] == ("q", "y")


@needs_yosys
def test_unused_input_is_cut(tmp_path: Path) -> None:
    ext = tmp_path / "ext"
    ext.mkdir()
    for name in ("ext_dct8.toml", "dct8.v"):
        text = (_ROOT / "designs/examples/ext_dct8/ext" / name).read_text()
        (ext / name).write_text(text.replace('name = "ext_dct8"\n', 'name = "ext_dct8"\nauto_cut_comb = true\n'))
    assert parse_manifest(ext / "ext_dct8.toml").comb_cut == (("valid", ("out",)),)


@needs_yosys
def test_path_with_spaces(tmp_path: Path) -> None:
    _manifest(tmp_path, _ACC, _ACC_PORTS, auto=True)
    spaced = tmp_path / "ext dir"
    spaced.mkdir()
    for name in ("m.toml", "m.v"):
        (tmp_path / name).rename(spaced / name)
    assert parse_manifest(spaced / "m.toml").comb_cut != ()


def test_auto_off_by_default(tmp_path: Path) -> None:
    assert parse_manifest(_manifest(tmp_path, _ACC, _ACC_PORTS)).comb_cut == ()


def test_auto_cut_comb_must_be_boolean(tmp_path: Path) -> None:
    m = _manifest(tmp_path, _ACC, _ACC_PORTS, auto=True)
    m.write_text(m.read_text().replace("auto_cut_comb = true", 'auto_cut_comb = "yes"'))
    with pytest.raises(DesignError, match="auto_cut_comb must be a boolean"):
        parse_manifest(m)


def test_without_yosys_nothing_is_cut(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture) -> None:
    monkeypatch.setattr(shutil, "which", lambda _: None)
    m = _manifest(tmp_path, _ACC, _ACC_PORTS, auto=True)
    assert parse_manifest(m).comb_cut == ()
    assert "yosys not found" in capsys.readouterr().err


def test_without_verilog_nothing_is_cut(tmp_path: Path, capsys: pytest.CaptureFixture) -> None:
    text = _manifest(tmp_path, _ACC, _ACC_PORTS, auto=True).read_text()
    (tmp_path / "m.toml").write_text(text.replace('files = ["m.v"]', 'files = []'))
    assert parse_manifest(tmp_path / "m.toml").comb_cut == ()
    assert "no [backends.verilog] files" in capsys.readouterr().err


@needs_yosys
def test_ports_differing_from_manifest_are_not_cut(tmp_path: Path, capsys: pytest.CaptureFixture) -> None:
    extra = _ACC_PORTS + [("spare", "in", 1)]
    m = _manifest(tmp_path, _ACC, extra, auto=True)
    assert parse_manifest(m).comb_cut == ()
    assert "Verilog ports differ from the manifest" in capsys.readouterr().err


@needs_yosys
def test_elaboration_runs_once_per_content(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    calls = []
    run = subprocess.run
    monkeypatch.setattr(subprocess, "run", lambda *a, **k: (calls.append(a), run(*a, **k))[1])
    m = _manifest(tmp_path, _ACC, _ACC_PORTS, auto=True)
    parse_manifest(m)
    assert parse_manifest(m).comb_cut != () and len(calls) == 1


def _pyc_opt() -> str | None:
    for c in (os.environ.get("PYC_OPT"), shutil.which("pyc-opt"), _ROOT / ".pycircuit_out/toolchain/build/bin/pyc-opt"):
        if c and Path(c).is_file():
            return str(c)
    return None


@pytest.mark.skipif(_pyc_opt() is None, reason="pyc-opt not built")
@needs_yosys
def test_derived_cut_clears_feedback_cycle(tmp_path: Path) -> None:
    reg = """module ext_reg(input clk, input rst, input [7:0] d, output reg [7:0] q);
  always @(posedge clk) if (rst) q <= 8'h0; else q <= d;
endmodule
"""
    ports = [("clk", "clock", 1), ("rst", "reset", 1), ("d", "in", 8), ("q", "out", 8)]
    loop = (_ROOT / "compiler/mlir/test/Inputs/ext_comb_cut_feedback_loop.mlir").read_text()
    declared = next(line for line in loop.splitlines() if "pyc.ext_module" in line)
    for auto, passes in ((True, True), (False, False)):
        decl = parse_manifest(_manifest(tmp_path, reg, ports, name="ext_reg", auto=auto))
        mlir = tmp_path / "top.mlir"
        mlir.write_text(loop.replace(declared, ext_module_mlir(decl).rstrip("\n")))
        proc = subprocess.run([_pyc_opt(), str(mlir), "--pyc-check-comb-cycles", "-o", "/dev/null"], capture_output=True)
        assert (proc.returncode == 0) is passes
