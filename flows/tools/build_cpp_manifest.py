#!/usr/bin/env python3
from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
from typing import Any


def _root() -> Path:
    return Path(__file__).resolve().parents[2]


def _load_manifest(path: Path) -> dict[str, Any]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise RuntimeError("manifest must be a JSON object")
    if not isinstance(data.get("sources"), list):
        raise RuntimeError("manifest missing `sources` list")
    return data


def _resolve_dir(base: Path, p: str) -> Path:
    q = Path(p)
    return q if q.is_absolute() else (base / q)


def _need_rebuild(dst: Path, inputs: list[Path]) -> bool:
    if not dst.exists():
        return True
    try:
        t = dst.stat().st_mtime
    except OSError:
        return True
    for src in inputs:
        try:
            if src.stat().st_mtime > t:
                return True
        except OSError:
            return True
    return False


def _run(cmd: list[str]) -> None:
    subprocess.run(cmd, check=True)


def _sha256_text(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _compiler_family(cxx: str) -> str:
    try:
        out = subprocess.run([cxx, "-dM", "-E", "-x", "c++", os.devnull],
                             check=True, capture_output=True, text=True).stdout
    except (OSError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f"cannot probe C++ compiler {cxx!r}: {exc}")
    if "__clang__" in out:
        return "clang"
    return "gcc" if "__GNUC__" in out else ""


def _compiler_version(cxx: str) -> str:
    try:
        out = subprocess.run([cxx, "--version"], check=True, capture_output=True, text=True).stdout
    except (OSError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f"cannot query C++ compiler {cxx!r}: {exc}")
    lines = out.strip().splitlines()
    return lines[0] if lines else ""


def _compile_one(
    cxx: str,
    cflags: list[str],
    include_flags: list[str],
    define_flags: list[str],
    src: Path,
    obj: Path,
) -> None:
    obj.parent.mkdir(parents=True, exist_ok=True)
    cmd = [cxx, *cflags, *include_flags, *define_flags, "-c", str(src), "-o", str(obj)]
    _run(cmd)


def main() -> int:
    ap = argparse.ArgumentParser(description="Compile/link split C++ artifacts from cpp_compile_manifest.json")
    ap.add_argument("--manifest", required=True, help="Path to cpp_compile_manifest.json")
    ap.add_argument("--tb", action="append", default=[], help="Additional C++ translation unit(s) to compile")
    ap.add_argument("--out", required=True, help="Output executable path")
    ap.add_argument("--profile", choices=["dev", "release"], default=os.environ.get("PYC_BUILD_PROFILE", "release"))
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 1)))
    ap.add_argument("--cxx", default=os.environ.get("CXX", "clang++"))
    ap.add_argument("--extra-include", action="append", default=[])
    ap.add_argument("--extra-define", action="append", default=[])
    ap.add_argument("--obj-dir", default="", help="Object directory (default: <manifest-dir>/.objs)")
    ap.add_argument("--pgo-generate", default="", metavar="DIR",
                    help="Instrument all objects and the link for GCC two-stage PGO, writing "
                         "profile data to DIR; forces a full rebuild")
    ap.add_argument("--pgo-use", default="", metavar="DIR",
                    help="Build with the profile recorded in DIR by a --pgo-generate build; "
                         "forces a full rebuild")
    ap.add_argument("--pgo-force", action="store_true",
                    help="Allow --pgo-use with a profile generated for other sources/flags or a "
                         "different object directory, and allow reusing a non-empty profile directory")
    ap.add_argument("--pgo-allow-partial", action="store_true",
                    help="Allow --pgo-use when some objects have no profile file (built unprofiled)")
    ap.add_argument("--lto", action="store_true",
                    help="Compile and link with -flto; the link serializes all translation units "
                         "and takes minutes on large models")
    ap.add_argument("--pgo-parallel-train", action="store_true",
                    help="Add -fprofile-update=atomic to the instrumented build for a "
                         "multi-threaded training run")
    args = ap.parse_args()
    if args.pgo_generate and args.pgo_use:
        raise SystemExit("--pgo-generate and --pgo-use are mutually exclusive")

    manifest_path = Path(args.manifest).resolve()
    if not manifest_path.is_file():
        raise SystemExit(f"missing manifest: {manifest_path}")

    manifest = _load_manifest(manifest_path)
    manifest_dir = manifest_path.parent

    std = str(manifest.get("cxx_standard", "c++17"))
    cflags = [f"-std={std}"]
    if args.profile == "dev":
        cflags += ["-O1"]
    else:
        cflags += ["-O2", "-DNDEBUG"]
    lto_flags = ["-flto"] if args.lto else []
    cflags += lto_flags

    include_dirs: list[Path] = []
    for p in manifest.get("include_dirs", []):
        if not isinstance(p, str):
            continue
        include_dirs.append(_resolve_dir(manifest_dir, p))
    runtime = manifest.get("runtime", {})
    if not isinstance(runtime, dict):
        runtime = {}
    for p in runtime.get("include_dirs", []):
        if not isinstance(p, str):
            continue
        include_dirs.append(_resolve_dir(manifest_dir, p))
    for p in manifest.get("runtime_include_dirs", []):
        if not isinstance(p, str):
            continue
        include_dirs.append(_resolve_dir(manifest_dir, p))
    for p in args.extra_include:
        include_dirs.append(Path(p).resolve())

    include_flags: list[str] = []
    seen_inc: set[str] = set()
    for p in include_dirs:
        sp = str(p)
        if sp in seen_inc:
            continue
        seen_inc.add(sp)
        include_flags += ["-I", sp]

    define_flags: list[str] = []
    for d in manifest.get("compile_defines", []):
        if isinstance(d, str) and d:
            define_flags.append(f"-D{d}")
    for d in args.extra_define:
        if d:
            define_flags.append(f"-D{d}")

    srcs: list[Path] = []
    for ent in manifest.get("sources", []):
        if not isinstance(ent, dict):
            continue
        p = ent.get("path")
        if not isinstance(p, str) or not p:
            continue
        srcs.append(_resolve_dir(manifest_dir, p))
    for p in manifest.get("runtime_sources", []):
        if isinstance(p, str) and p:
            srcs.append(_resolve_dir(manifest_dir, p))

    tbs = [Path(p).resolve() for p in args.tb]
    srcs.extend(tbs)

    if not srcs:
        raise SystemExit("manifest has no source files")

    for s in srcs:
        if not s.is_file():
            raise SystemExit(f"missing source file: {s}")

    out_exe = Path(args.out).resolve()
    obj_dir = Path(args.obj_dir).resolve() if args.obj_dir else (manifest_dir / ".objs")
    pgo_mode = "generate" if args.pgo_generate else ("use" if args.pgo_use else "")
    pgo_dir = Path(args.pgo_generate or args.pgo_use).resolve() if pgo_mode else Path()
    pgo_marker = pgo_dir / "pyc_pgo.json"

    if pgo_mode:
        family = _compiler_family(args.cxx)
        if family == "clang":
            raise SystemExit(
                "two-stage PGO here is GCC-only (-fprofile-generate / -fprofile-use); Clang "
                "needs -fprofile-instr-generate plus `llvm-profdata merge`, which this tool does "
                "not implement. Re-run with --cxx g++ (or set CXX=g++).")
        if family != "gcc":
            raise SystemExit(f"cannot tell whether {args.cxx!r} is GCC; two-stage PGO needs g++")

    pgo_recorded: dict[str, Any] = {}
    if pgo_mode == "use":
        if not pgo_dir.is_dir():
            raise SystemExit(f"--pgo-use profile directory does not exist: {pgo_dir}")
        if pgo_marker.is_file():
            pgo_recorded = json.loads(pgo_marker.read_text(encoding="utf-8"))
            recorded_obj_dir = str(pgo_recorded.get("obj_dir", ""))
            if recorded_obj_dir and args.obj_dir and str(obj_dir) != recorded_obj_dir:
                if not args.pgo_force:
                    raise SystemExit(
                        f"--pgo-use profile was generated with --obj-dir {recorded_obj_dir}, but "
                        f"this build uses {obj_dir}; the .gcda path encodes the object directory, so "
                        f"rebuild with {recorded_obj_dir} or pass --pgo-force")
                print(f"[build_cpp_manifest] pgo: using --obj-dir {obj_dir} for a profile "
                      f"generated in {recorded_obj_dir} (--pgo-force)", file=sys.stderr)
            elif recorded_obj_dir and not args.obj_dir:
                obj_dir = Path(recorded_obj_dir)
        elif not args.pgo_force:
            raise SystemExit(
                f"missing PGO profile metadata: {pgo_marker}; regenerate the profile with "
                f"--pgo-generate, or pass --pgo-force to trust an external profile directory")
    obj_dir.mkdir(parents=True, exist_ok=True)

    objects: list[Path] = []
    compile_jobs: list[tuple[Path, Path]] = []
    obj_names: dict[str, Path] = {}
    repo = _root()
    for src in srcs:
        try:
            rel = src.relative_to(repo)
        except ValueError:
            rel = src.name
        obj_name = str(rel).replace(os.sep, "__").replace("/", "__").replace(":", "_") + ".o"
        seen = obj_names.get(obj_name)
        if seen is not None and seen != src:
            raise SystemExit(
                f"object name collision: {src} and {seen} both map to {obj_name}; "
                f"rename one of them or build it in a separate manifest")
        obj_names[obj_name] = src
        obj = obj_dir / obj_name
        objects.append(obj)
        if pgo_mode or _need_rebuild(obj, [src]):
            compile_jobs.append((src, obj))

    pgo_flags: list[str] = []
    if pgo_mode:
        identity = {
            "obj_dir": str(obj_dir),
            "compiler": _compiler_version(args.cxx),
            "flags": " ".join(cflags + define_flags),
            "lto": "on" if args.lto else "off",
            "includes": " ".join(include_flags),
            "tu_sha256": _sha256_text(
                "\n".join(f"{obj.name} {_sha256_file(src)}" for src, obj in zip(srcs, objects))),
            "manifest_sha256": _sha256_file(manifest_path),
        }
        if pgo_mode == "generate":
            stale = sorted(pgo_dir.glob("**/*.gcda")) if pgo_dir.is_dir() else []
            if stale and not args.pgo_force:
                raise SystemExit(
                    f"profile data already exists under {pgo_dir} ({len(stale)} .gcda files); "
                    f"remove the directory before re-training or pass --pgo-force")
            pgo_dir.mkdir(parents=True, exist_ok=True)
            pgo_marker.write_text(json.dumps(identity, indent=1, sort_keys=True), encoding="utf-8")
            pgo_flags.append(f"-fprofile-generate={pgo_dir}")
            if args.pgo_parallel_train:
                pgo_flags.append("-fprofile-update=atomic")
        else:
            if pgo_recorded:
                mismatched = [k for k, v in identity.items()
                              if k != "obj_dir" and pgo_recorded.get(k) != v]
                if mismatched and not args.pgo_force:
                    details = "\n".join(
                        f"  {k}: profile={pgo_recorded.get(k)!r} build={identity[k]!r}"
                        for k in mismatched)
                    raise SystemExit(
                        "PGO profile was generated for different code or flags:\n"
                        f"{details}\n"
                        "re-train with --pgo-generate on the current sources, or pass --pgo-force")
            pgo_flags.extend([f"-fprofile-use={pgo_dir}", "-fprofile-correction",
                              "-Wmissing-profile", "-Werror=coverage-mismatch"])
            if not args.pgo_allow_partial:
                pgo_flags.append("-Werror=missing-profile")
        cflags.extend(pgo_flags)

    if pgo_mode == "use":
        missing = [o.name for o in objects
                   if not Path(str(pgo_dir) + str(o.with_suffix(".gcda"))).is_file()]
        print(f"[build_cpp_manifest] pgo: {len(objects) - len(missing)}/{len(objects)} "
              f"profile files under {pgo_dir}", file=sys.stderr)
        if missing:
            for name in missing:
                print(f"[build_cpp_manifest] pgo: missing profile for {name}", file=sys.stderr)
            if len(missing) == len(objects):
                raise SystemExit(
                    f"no profile data for {obj_dir} under {pgo_dir}; train the workload with the "
                    f"--pgo-generate build first")
            if not args.pgo_allow_partial:
                raise SystemExit(
                    f"{len(missing)} of {len(objects)} objects have no .gcda under {pgo_dir}; "
                    f"re-train with the same object directory, or pass --pgo-allow-partial")

    if compile_jobs:
        failures = 0
        with ThreadPoolExecutor(max_workers=max(1, int(args.jobs))) as pool:
            futs = {
                pool.submit(_compile_one, args.cxx, cflags, include_flags, define_flags, src, obj): (src, obj)
                for src, obj in compile_jobs
            }
            for fut in as_completed(futs):
                src, _obj = futs[fut]
                try:
                    fut.result()
                except Exception as e:  # noqa: BLE001
                    failures += 1
                    print(f"[build_cpp_manifest] compile failed: {src}: {e}", file=sys.stderr)
        if failures:
            return 1

    inputs_for_link = list(objects)
    if pgo_mode or _need_rebuild(out_exe, inputs_for_link):
        out_exe.parent.mkdir(parents=True, exist_ok=True)
        link_cmd = [args.cxx, *lto_flags, *pgo_flags, *map(str, objects)]
        runtime_library_files: list[str] = []
        for p in runtime.get("library_files", []):
            if isinstance(p, str) and p:
                runtime_library_files.append(str(_resolve_dir(manifest_dir, p)))
        runtime_lib_dirs: list[str] = []
        for p in runtime.get("lib_dirs", []):
            if isinstance(p, str) and p:
                runtime_lib_dirs.append(str(_resolve_dir(manifest_dir, p)))
        runtime_libs: list[str] = []
        for lib in runtime.get("libs", []):
            if isinstance(lib, str) and lib:
                runtime_libs.append(lib)

        if runtime_library_files:
            link_cmd.extend(runtime_library_files)
        else:
            for lib_dir in runtime_lib_dirs:
                link_cmd.extend(["-L", lib_dir])
            for lib in runtime_libs:
                link_cmd.append(lib if lib.startswith("-l") else f"-l{lib}")

        link_cmd.extend(["-o", str(out_exe)])
        _run(link_cmd)

    print(str(out_exe))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())