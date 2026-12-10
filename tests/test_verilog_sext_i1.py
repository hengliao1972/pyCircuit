"""Verilog emitter regression: sext of a 1-bit scalar wire.

1-bit nets have no range, so bit-selecting them is illegal Verilog; the
emitter must replicate the scalar directly.
"""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest

_REPO_ROOT = Path(__file__).resolve().parents[1]

_SEXT_MLIR = """\
module attributes {pyc.top = @SextI1, pyc.frontend.contract = "pycircuit"} {
  func.func @SextI1(%arg0: !pyc.clock, %arg1: !pyc.reset, %arg2: i1, %arg3: i1, %arg4: i4) -> (i11, i8) attributes {arg_names = ["clock", "reset", "ioa", "iob", "ioc"], result_names = ["ioout1", "ioout2"], pyc.kind = "module", pyc.inline = "false", pyc.params = "{}", pyc.base = "SextI1", pyc.struct.metrics = "{\\"ast_node_count\\":0,\\"collection_count\\":0,\\"collection_instance_count\\":0,\\"estimated_inline_cost\\":0,\\"hardware_call_count\\":0,\\"instance_count\\":0,\\"loop_count\\":0,\\"module_call_count\\":0,\\"module_family_collection_count\\":0,\\"repeat_pressure\\":0,\\"repeated_body_clusters\\":[],\\"source_loc\\":0,\\"state_alloc_count\\":0,\\"state_call_count\\":0}", pyc.struct.collections = "[]"} {
    %a = pyc.and %arg2, %arg3 : i1, i1 -> i1
    %s1 = pyc.sext %a : i1 -> i11
    %s2 = pyc.sext %arg4 : i4 -> i8
    return %s1, %s2 : i11, i8
  }
}
"""


def _find_pycc() -> Path:
    env = os.environ.get("PYCC")
    if env and Path(env).is_file():
        return Path(env)
    local = _REPO_ROOT / "build" / "bin" / "pycc"
    if local.is_file():
        return local
    found = shutil.which("pycc")
    assert found, "pycc not found (set PYCC or build build/bin/pycc)"
    return Path(found)


@pytest.fixture(scope="module")
def emitted_verilog(tmp_path_factory: pytest.TempPathFactory) -> str:
    src = tmp_path_factory.mktemp("sext_i1") / "sext_i1.mlir"
    src.write_text(_SEXT_MLIR, encoding="utf-8")
    out = src.with_suffix(".v")
    subprocess.run(
        [str(_find_pycc()), str(src), "--emit=verilog", "-o", str(out)],
        check=True,
        capture_output=True,
        text=True,
    )
    return out.read_text(encoding="utf-8")


def test_i1_sext_replicates_scalar(emitted_verilog: str) -> None:
    assert "{{10{pyc_and_" in emitted_verilog
    assert "[0]}}" not in emitted_verilog


def test_wide_sext_keeps_bit_select(emitted_verilog: str) -> None:
    assert "[3]}}" in emitted_verilog


def test_verilator_lint_clean(emitted_verilog: str, tmp_path: Path) -> None:
    verilator = shutil.which("verilator")
    if verilator is None:
        pytest.skip("verilator not installed")
    vfile = tmp_path / "sext_i1.v"
    vfile.write_text(emitted_verilog, encoding="utf-8")
    incdir = _REPO_ROOT / "runtime" / "verilog"
    proc = subprocess.run(
        [
            verilator,
            "--lint-only",
            "-Wno-MULTITOP",
            "-Wno-WIDTHTRUNC",
            "-Wno-WIDTHEXPAND",
            f"-I{incdir}",
            str(vfile),
        ],
        capture_output=True,
        text=True,
    )
    assert proc.returncode == 0, proc.stderr
