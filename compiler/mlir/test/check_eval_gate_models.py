#!/usr/bin/env python3
"""Eval-gate equivalence: the qualified fixture is emitted with the always-on
gate and must reproduce the golden cycles/checksum recorded from an ungated
emission. The emitted header must contain the gate."""

from __future__ import annotations

import argparse
import os
import tempfile
from pathlib import Path

from _state_model_check import DEFAULT_BUILD, compile_cpp, emit, result

HERE = Path(__file__).resolve().parent

GOLDEN_CYCLES = 2000
GOLDEN_CHECKSUM = 14835814222978122916


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--pycc", type=Path, default=DEFAULT_BUILD / "pycc")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()

    source = HERE / "eval_gate_model.mlir"
    driver = HERE / "eval_gate_model.cpp"
    with tempfile.TemporaryDirectory(prefix="pyc-eval-gate-", dir="/tmp") as path:
        temp = Path(path)
        header = temp / "gated.hpp"
        emit(args.pycc, source, header)
        if "_pyc_eval_gate_valid" not in header.read_text(encoding="utf-8"):
            raise AssertionError("eval gate missing from qualified module")
        binary = temp / "gated.bin"
        compile_cpp(args.cxx, header, binary, driver)
        cycles, checksum = result([str(binary)])
        if (cycles, checksum) != (GOLDEN_CYCLES, GOLDEN_CHECKSUM):
            raise AssertionError(
                f"eval gate changed behavior: cycles={cycles} checksum={checksum}")
        print(f"eval gate: matches golden over {cycles} cycles (checksum={checksum})")


if __name__ == "__main__":
    main()
