"""Gates for Verilog-only ext modules (no [backends.cpp]): manifest rule + adapter generation."""

from __future__ import annotations

from pathlib import Path

import pytest

from pycircuit.design import DesignError
from pycircuit.ext import parse_manifest
from pycircuit.ext_verilator import _check_ports, render_adapter

_EX = Path(__file__).resolve().parents[1] / "designs/examples"
_VL = _EX / "ext_dct8_vl/ext/ext_dct8.toml"
_ACC = _EX / "ext_acc128_vl/ext/ext_acc128.toml"
_HAND = _EX / "ext_dct8/ext/ext_dct8.toml"


def test_cpp_auto_rule(tmp_path: Path) -> None:
    assert parse_manifest(_VL).cpp_auto
    assert not parse_manifest(_HAND).cpp_auto
    p = tmp_path / "m.toml"
    p.write_text('[module]\nname = "x"\n[[ports]]\nname = "a"\ndir = "in"\nwidth = 1\n')
    assert not parse_manifest(p).cpp_auto  # neither backend: nothing to generate


def test_adapter_wide_and_clock() -> None:
    src = render_adapter(parse_manifest(_ACC))
    assert '#include "Vext_acc128.h"' in src
    assert "m_->d[i]" in src and "m_->q[2 * i]" in src  # 128-bit word split
    assert "void tick_commit() {\n    m_->clk" in src  # clock applied at commit
    comb = render_adapter(parse_manifest(_VL))
    assert "void tick_commit() {\n  }" in comb  # no clock port: empty verbs


def test_port_mismatch_rejected() -> None:
    decl = parse_manifest(_VL)
    with pytest.raises(DesignError, match="in\\[32\\]"):
        _check_ports(decl, {"in": ("in", 32), "valid": ("in", 1), "out": ("out", 64)})
    with pytest.raises(DesignError, match="not found"):
        _check_ports(decl, {"valid": ("in", 1), "out": ("out", 64)})
    with pytest.raises(DesignError, match="missing from manifest"):
        _check_ports(decl, {"in": ("in", 64), "valid": ("in", 1), "out": ("out", 64), "z": ("in", 1)})


def test_model_header_port_regex(tmp_path: Path) -> None:
    from pycircuit.ext_verilator import _model_ports

    h = tmp_path / "V.h"
    h.write_text(
        "VL_IN8(&clk,0,0);\nVL_IN(&a,31,0);\nVL_OUT16(&b,15,0);\nVL_OUT64(&c,63,0);\nVL_INW(&w,127,0,4);\n"
    )
    assert _model_ports(h) == {
        "clk": ("in", 1), "a": ("in", 32), "b": ("out", 16), "c": ("out", 64), "w": ("in", 128)
    }
