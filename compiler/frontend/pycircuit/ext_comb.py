"""Best-effort input->output combinational dependency analysis of ext Verilog (Yosys)."""

from __future__ import annotations

import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
from collections.abc import Iterable, Sequence
from functools import lru_cache
from pathlib import Path

# Q is state: only inputs other than the edge-sampled ones reach it within a cycle.
_STATE = {"$dff", "$dffe", "$sdff", "$sdffe", "$adff", "$adffe", "$aldff"}
_EDGE = {"D", "CLK", "EN", "SRST"}
# Outputs no input determines: nothing is derived for the design.
_FREE = {"$anyconst", "$anyseq", "$anyinit", "$allconst", "$allseq", "$initstate"}


def _bits(v: Iterable) -> list[int]:
    return [b for b in v if isinstance(b, int)]


def _on(mask: str, i: int) -> bool:
    """Port i of a per-port parameter string (MSB-first, as written by Yosys)."""
    return len(mask) > i and mask[::-1][i] == "1"


def _warn(top: str, reason: str) -> None:
    sys.stderr.write(f'WARNING: ext comb_cut auto skipped for "{top}": {reason}\n')


def _mem_reads(cell: dict) -> list[tuple[list[int], list[int]]] | None:
    """(sources, sinks) per read port of $mem_v2, or None when a write port is async."""
    params, conns = cell["parameters"], cell["connections"]
    size = {k: int(str(params[k]), 2) for k in ("ABITS", "WIDTH", "RD_PORTS", "WR_PORTS")}
    if any(not _on(str(params["WR_CLK_ENABLE"]), w) for w in range(size["WR_PORTS"])):
        return None
    aw, dw = size["ABITS"], size["WIDTH"]
    edges = []
    for r in range(size["RD_PORTS"]):
        src = _bits(conns["RD_ARST"][r : r + 1])
        if not _on(str(params["RD_CLK_ENABLE"]), r):  # async read: address and enable feed the data
            src += _bits(conns["RD_ADDR"][r * aw : (r + 1) * aw]) + _bits(conns["RD_EN"][r : r + 1])
        edges.append((src, _bits(conns["RD_DATA"][r * dw : (r + 1) * dw])))
    return edges


def _support(mod: dict) -> tuple[dict[str, int], dict[str, int], dict[str, set[str]]] | None:
    """(input widths, output widths, inputs read per output within a cycle); None if unanalyzable."""
    ports = mod["ports"]
    if any(p["direction"] not in ("input", "output") for p in ports.values()):
        return None
    reads: dict[int, list[int]] = {}  # bit -> bits it is computed from within the cycle
    for cell in mod["cells"].values():
        ctype, conns, dirs = cell["type"], cell["connections"], cell.get("port_directions", {})
        if ctype in _FREE:
            return None
        kept = [p for p, d in dirs.items() if d == "input" and not (ctype in _STATE and p in _EDGE)]
        pairs = [([b for p in kept for b in _bits(conns[p])], _bits(conns[o])) for o, d in dirs.items() if d == "output"]
        if ctype == "$mem_v2":
            pairs = _mem_reads(cell) or pairs  # async write port: keep the all-inputs rule
        for src, dst in pairs:
            for b in dst:
                reads.setdefault(b, []).extend(src)
    in_name = {b: n for n, p in ports.items() if p["direction"] == "input" for b in _bits(p["bits"])}
    support = {}
    for name, port in ports.items():
        if port["direction"] != "output":
            continue
        seen: set[int] = set()
        todo = _bits(port["bits"])
        while todo:
            b = todo.pop()
            if b not in seen:
                seen.add(b)
                todo.extend(reads.get(b, ()))
        support[name] = {in_name[b] for b in seen if b in in_name}
    width = {n: len(p["bits"]) for n, p in ports.items()}
    return (
        {n: w for n, w in width.items() if ports[n]["direction"] == "input"},
        {n: w for n, w in width.items() if ports[n]["direction"] == "output"},
        support,
    )


def _elaborate(files: tuple[Path, ...], top: str) -> dict | None:
    """Elaborate the Verilog top with Yosys; None (with a warning) when that fails."""
    if shutil.which("yosys") is None:
        _warn(top, "yosys not found in PATH")
        return None
    with tempfile.TemporaryDirectory() as td:
        out = Path(td) / "netlist.json"
        sources = " ".join(f'"{f.as_posix()}"' for f in files)
        script = (
            f"read_verilog -sv {sources}; hierarchy -top {top}; "
            f"flatten; proc; opt_expr; opt_clean; memory -nomap; opt_clean; write_json {out}"
        )
        proc = subprocess.run(["yosys", "-q", "-p", script], capture_output=True, text=True)
        if proc.returncode != 0:
            _warn(top, "yosys failed: " + (proc.stderr.strip() or "no diagnostics").splitlines()[-1])
            return None
        try:
            return json.loads(out.read_text())["modules"][top]
        except (OSError, ValueError, KeyError):
            _warn(top, "no netlist written")
            return None


@lru_cache(maxsize=64)
def _derive(
    digest: tuple[bytes, ...], files: tuple[Path, ...], top: str, inputs: tuple, outputs: tuple
) -> dict[str, list[str]]:
    mod = _elaborate(files, top)
    try:
        found = _support(mod) if mod is not None else None
    except (KeyError, TypeError, ValueError, IndexError):
        found = None
    if found is None:
        if mod is not None:
            _warn(top, "netlist cannot be analyzed")
        return {}
    in_widths, out_widths, support = found
    if in_widths != dict(inputs) or out_widths != dict(outputs):
        _warn(top, "Verilog ports differ from the manifest")
        return {}
    cut: dict[str, list[str]] = {}
    for out in dict(outputs):
        for name, _ in inputs:
            if name not in support[out]:
                cut.setdefault(name, []).append(out)
    return cut


def auto_comb_cut(
    files: Iterable[str | Path], top: str, inputs: Sequence, outputs: Sequence
) -> dict[str, list[str]]:
    """{input: [outputs]} pairs with no same-cycle path; empty when nothing was derived.

    inputs/outputs are the manifest ports (objects with name and width).
    """
    files = tuple(Path(f) for f in files)
    if not files:
        _warn(top, "no [backends.verilog] files")
        return {}
    try:
        digest = tuple(hashlib.sha256(f.read_bytes()).digest() for f in files)
    except OSError as e:
        _warn(top, f"cannot read {e.filename}")
        return {}
    return _derive(
        digest, files, top, tuple((p.name, p.width) for p in inputs), tuple((p.name, p.width) for p in outputs)
    )
