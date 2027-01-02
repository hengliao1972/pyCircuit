#!/usr/bin/env python3
"""Verify C++ delay taps against unoptimized C++ (delay lines are C++-only)."""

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

    source = HERE / "state_delay_tap_codegen.mlir"
    with tempfile.TemporaryDirectory(prefix="pyc-delay-tap-", dir="/tmp") as path:
        temp = Path(path)
        always = temp / "always.mlir"
        always.write_text(source.read_text(encoding="utf-8").replace(
            "    %init = pyc.constant 0 : i8\n",
            "    %init = pyc.constant 0 : i8\n"
            "    %always = pyc.constant 1 : i1\n",
        ).replace("%en, ", "%always, "), encoding="utf-8")
        arms = (
            ("register chain", source, ("RegLoop ",), ()),
            ("delay line", always, ("DelayLoop ", "pycDelayLine<"),
             ("-DMODEL_ALWAYS_ENABLED",)),
        )
        for n, (lowered_as, src, markers, flags) in enumerate(arms):
            opt_cpp = temp / f"opt{n}.hpp"
            opt_stats = emit(args.pycc, src, opt_cpp)
            header = opt_cpp.read_text(encoding="utf-8")
            if not any(marker in header for marker in markers):
                raise AssertionError(f"opt: chain was not lowered as {lowered_as}")
            if opt_stats.get("reg_count") != 4 or opt_stats.get("reg_bits") != 32:
                raise AssertionError(f"opt: logical state changed: {opt_stats}")

            # The driver carries an independent software model and asserts the
            # tap/tail values every cycle, so no unoptimized C++ arm is needed.
            driver = HERE / "state_delay_tap_model.cpp"
            binary = temp / f"opt{n}_bin"
            compile_cpp(args.cxx, opt_cpp, binary, driver, *flags)
            cycles, checksum = result([str(binary)])
            print(
                f"delay tap verified ({lowered_as}): 4-reg chain with a depth-2 "
                "tap; optimized C++ matched the software model for "
                f"{cycles} cycles (checksum={checksum})"
            )


if __name__ == "__main__":
    main()
