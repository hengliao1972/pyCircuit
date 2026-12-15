#!/usr/bin/env python3
"""Eval-gate equivalence: emit one stateful model with and without
--cpp-eval-gate, compile the same driver against both headers, and require the
identical cycles/checksum line. The gated header must contain the gate and the
default header must not."""

from __future__ import annotations

import argparse
import os
import tempfile
from pathlib import Path

from _state_model_check import DEFAULT_BUILD, compile_cpp, emit, result

HERE = Path(__file__).resolve().parent


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--pycc", type=Path, default=DEFAULT_BUILD / "pycc")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    args = parser.parse_args()

    source = HERE / "eval_gate_model.mlir"
    driver = HERE / "eval_gate_model.cpp"
    with tempfile.TemporaryDirectory(prefix="pyc-eval-gate-", dir="/tmp") as path:
        temp = Path(path)
        outputs = {}
        for mode, extra in (("off", ()), ("on", ("--cpp-eval-gate",))):
            header = temp / f"{mode}.hpp"
            emit(args.pycc, source, header, *extra)
            text = header.read_text(encoding="utf-8")
            gated = "_pyc_eval_gate_valid" in text
            if gated != (mode == "on"):
                raise AssertionError(f"{mode}: eval gate presence={gated}")
            binary = temp / f"{mode}.bin"
            compile_cpp(args.cxx, header, binary, driver)
            outputs[mode] = result([str(binary)])

        if outputs["off"] != outputs["on"]:
            raise AssertionError(f"eval gate changed behavior: {outputs}")
        cycles, checksum = outputs["on"]
        print(f"eval gate: off == on over {cycles} cycles (checksum={checksum})")


if __name__ == "__main__":
    main()
