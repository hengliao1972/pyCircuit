"""Verilog-only ext modules: Verilator --cc plus a generated C++ adapter header."""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
from pathlib import Path
from typing import Iterable

from .design import DesignError
from .ext import ExtModuleDecl, ExtPort, parse_manifest

_PORT_RE = re.compile(r"VL_(IN|OUT)(?:8|16|64|W)?\(&(\w+),(\d+),(\d+)")
_RUNTIME = ("verilated.cpp", "verilated_threads.cpp")


def _verilator_root() -> Path:
    exe = shutil.which("verilator")
    if not exe:
        raise DesignError("ext module without [backends.cpp] needs verilator >= 5 on PATH")
    out = subprocess.run([exe, "-V"], capture_output=True, text=True).stdout
    # "verilator -V" prints the compiled-in default before the environment value;
    # prebuilt kits target prefix "/", so require a root that has include/verilated.cpp.
    cands = [Path(p) for p in re.findall(r"VERILATOR_ROOT\s*=\s*(\S+)", out)]
    if os.environ.get("VERILATOR_ROOT"):
        cands.insert(0, Path(os.environ["VERILATOR_ROOT"]))
    prefix = Path(exe).resolve().parent.parent
    cands.extend([prefix, prefix / "share" / "verilator"])
    for c in cands:
        for r in (c, c / "share" / "verilator"):
            if (r / "include" / "verilated.cpp").is_file():
                return r
    raise DesignError("cannot locate the Verilator include directory; set VERILATOR_ROOT")


def _model_ports(header: Path) -> dict[str, tuple[str, int]]:
    """Map port name -> (direction, width) from the Verilator-generated model header."""
    ports: dict[str, tuple[str, int]] = {}
    for d, name, msb, lsb in _PORT_RE.findall(header.read_text(encoding="utf-8")):
        ports[name] = (d.lower(), int(msb) - int(lsb) + 1)
    return ports


def _check_ports(decl: ExtModuleDecl, model: dict[str, tuple[str, int]]) -> None:
    for p in (*decl.inputs, *decl.outputs):
        want = "out" if p.dir == "out" else "in"
        got = model.get(p.name)
        if got is None:
            raise DesignError(f"ext module {decl.name}: port {p.name!r} not found on Verilog top {decl.verilog_top!r}")
        if got != (want, p.width):
            raise DesignError(
                f"ext module {decl.name}: port {p.name!r} is {got[0]}[{got[1]}] in Verilog, "
                f"manifest says {want}[{p.width}]"
            )
    names = {p.name for p in (*decl.inputs, *decl.outputs)}
    extra = sorted(set(model) - names)
    if extra:
        raise DesignError(f"ext module {decl.name}: Verilog ports missing from manifest: {extra}")


def _load(p: ExtPort) -> str:
    if p.width > 64:
        n32 = (p.width + 31) // 32
        return (
            f"    for (unsigned i = 0; i < {n32}; i++) "
            f"m_->{p.name}[i] = static_cast<std::uint32_t>({p.name}.word(i / 2) >> (32 * (i % 2)));\n"
        )
    return f"    m_->{p.name} = static_cast<std::remove_reference_t<decltype(m_->{p.name})>>({p.name}.value());\n"


def _store(p: ExtPort) -> str:
    if p.width > 64:
        n32 = (p.width + 31) // 32
        return (
            f"    for (unsigned i = 0; i < {(p.width + 63) // 64}; i++) {{\n"
            f"      std::uint64_t w = m_->{p.name}[2 * i];\n"
            f"      if (2 * i + 1 < {n32}) w |= static_cast<std::uint64_t>(m_->{p.name}[2 * i + 1]) << 32;\n"
            f"      {p.name}.setWord(i, w);\n    }}\n"
        )
    return f"    {p.name} = pyc::cpp::Wire<{p.width}>(static_cast<std::uint64_t>(m_->{p.name}));\n"


def render_adapter(decl: ExtModuleDecl) -> str:
    """C++ class with the 3-verb ext ABI wrapping the Verilated model."""
    clocks = [p for p in decl.inputs if p.dir == "clock"]
    data_in = [p for p in decl.inputs if p.dir != "clock"]
    pre = "V" + decl.name
    o = [f"// Generated adapter for {decl.name}: wraps the Verilator model of {decl.verilog_top}.\n"]
    o.append("#pragma once\n#include <cstdint>\n#include <memory>\n#include <type_traits>\n#include <cpp/pyc_bits.hpp>\n")
    o.append(f'#include "{pre}.h"\n\nstruct {decl.name} {{\n')
    for p in (*decl.inputs, *decl.outputs):
        o.append(f"  pyc::cpp::Wire<{p.width}> {p.name};\n")
    o.append(f"\n  {decl.name}() : m_(std::make_unique<{pre}>()) {{ m_->eval(); }}\n")
    o.append(f"  ~{decl.name}() {{ m_->final(); }}\n\n  void eval() {{\n")
    o.extend(_load(p) for p in data_in)
    o.append("    m_->eval();\n")
    o.extend(_store(p) for p in decl.outputs)
    o.append("  }\n\n  void tick_sample() {\n")
    if clocks:
        o.extend(_load(p) for p in data_in)
    o.append("  }\n  void tick_commit() {\n")
    if clocks:
        o.extend(_load(p) for p in clocks)
        o.append("    m_->eval();\n")
    o.append("  }\n\n private:\n")
    o.append(f"  std::unique_ptr<{pre}> m_;\n}};\n")
    return "".join(o)


def generate(manifest: Path, out_dir: Path) -> tuple[list[Path], list[Path]]:
    """Verilate a Verilog-only ext manifest; return (C++ sources, include dirs)."""
    decl = parse_manifest(manifest)
    root = _verilator_root()
    pre = "V" + decl.name
    mdir = out_dir / decl.name
    files = [(manifest.parent / f).resolve() for f in decl.verilog_files]
    missing = [str(f) for f in files if not f.is_file()]
    if missing:
        raise DesignError(f"ext module {decl.name}: Verilog files not found: {missing}")
    adapter = render_adapter(decl)
    h = hashlib.sha256(adapter.encode())
    for f in files:
        h.update(f.read_bytes())
    stamp = mdir / ".stamp"
    if not (stamp.is_file() and stamp.read_text() == h.hexdigest() and (mdir / f"{pre}.h").is_file()):
        shutil.rmtree(mdir, ignore_errors=True)
        mdir.mkdir(parents=True)
        cmd = ["verilator", "--cc", "--no-timing", "-Wno-fatal", "-Wno-lint", "--top-module", decl.verilog_top,
               "--prefix", pre, "--Mdir", str(mdir), *[f"-I{d}" for d in sorted({f.parent for f in files})],
               *map(str, files)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            tail = "\n".join((r.stdout + r.stderr).strip().splitlines()[-20:])
            raise DesignError(f"ext module {decl.name}: verilator failed\n$ {' '.join(cmd)}\n{tail}")
        _check_ports(decl, _model_ports(mdir / f"{pre}.h"))
        (mdir / f"{decl.name}.hpp").write_text(adapter, encoding="utf-8")
        stamp.write_text(h.hexdigest())
    srcs = sorted(mdir.glob(f"{pre}*.cpp"))
    srcs += [root / "include" / n for n in _RUNTIME]
    return srcs, [mdir, root / "include", root / "include" / "vltstd"]


def generate_all(roots: Iterable[str | Path], out_dir: Path) -> tuple[list[Path], list[Path]]:
    """Generate adapters for every Verilog-only ext manifest under roots."""
    srcs: list[Path] = []
    dirs: list[Path] = []
    for root in (Path(r) for r in roots):
        if not root.is_dir():
            continue
        for manifest in sorted(root.rglob("*.toml")):
            try:
                decl = parse_manifest(manifest)
            except Exception:  # noqa: BLE001 - non-ext TOML files are skipped
                continue
            if not decl.cpp_auto:
                continue
            s, d = generate(manifest, out_dir / "ext_vl")
            srcs.extend(p for p in s if p not in srcs)
            dirs.extend(p for p in d if p not in dirs)
    return srcs, dirs
