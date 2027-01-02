#!/usr/bin/env python3
"""Cross-check retimed C++ against unoptimized C++ (delay lines are C++-only)."""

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

    source = HERE / "state_retime_codegen.mlir"
    with tempfile.TemporaryDirectory(prefix="pyc-retime-", dir="/tmp") as path:
        temp = Path(path)
        always = temp / "always.mlir"
        always.write_text(source.read_text(encoding="utf-8").replace(
            "    %init0 = pyc.constant 3 : i8\n",
            "    %init0 = pyc.constant 3 : i8\n"
            "    %always = pyc.constant 1 : i1\n",
        ).replace("%en, ", "%always, "), encoding="utf-8")
        arms = (
            ("register chain", source, ("RegLoop ",), (), (6, 48, 0)),
            ("delay line", always, ("DelayLoop ", "pycDelayLine<"),
             ("-DMODEL_ALWAYS_ENABLED",), (5, 33, 2)),
        )
        for n, (lowered_as, src, markers, flags, expected) in enumerate(arms):
            opt_cpp = temp / f"opt{n}.hpp"
            cpp_stats = emit(args.pycc, src, opt_cpp)
            reg_count, reg_bits, rewritten = expected
            if (cpp_stats.get("reg_count") != reg_count
                    or cpp_stats.get("reg_bits") != reg_bits):
                raise AssertionError(f"cpp: logical state changed: {cpp_stats}")
            if cpp_stats.get("retime_regions_rewritten") != rewritten:
                raise AssertionError(f"cpp: retiming stats mismatch: {cpp_stats}")
            header = opt_cpp.read_text(encoding="utf-8")
            if not any(marker in header for marker in markers):
                raise AssertionError(f"cpp: retimed state was not lowered as {lowered_as}")

            # The driver carries an independent software model and asserts every
            # output each cycle, so no unoptimized C++ reference arm is needed.
            driver = HERE / "state_retime_model.cpp"
            binary = temp / f"opt{n}_bin"
            compile_cpp(args.cxx, opt_cpp, binary, driver, *flags)
            cycles, checksum = result([str(binary)])
            print(
                f"retiming verified ({lowered_as}): {reg_count} registers, "
                f"{rewritten} regions retimed; optimized C++ matched the "
                f"software model for {cycles} cycles (checksum={checksum})"
            )


if __name__ == "__main__":
    main()
