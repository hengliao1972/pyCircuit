#!/usr/bin/env python3
"""Checks for the two-stage PGO support in build_cpp_manifest.py.

G0 only: the unit tests drive the tool with a stub compiler, and
`test_two_stage_smoke` compiles a two-translation-unit program with the host
g++ when one is available.
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).resolve().parent / "build_cpp_manifest.py"
GXX = shutil.which("g++")

STUB_COMPILER = """#!/bin/bash
if [ "$1" = "-dM" ]; then
  echo "#define __GNUC__ 11"
  echo "#define __GNUG__ 11"
  exit 0
fi
if [ "$1" = "--version" ]; then
  echo "g++ (GCC) 11.4.0"
  exit 0
fi
out=""
prev=""
for arg in "$@"; do
  if [ "$prev" = "-o" ]; then out="$arg"; fi
  prev="$arg"
done
if [ -n "$out" ]; then : > "$out"; fi
exit 0
"""

CLANG_STUB = """#!/bin/bash
if [ "$1" = "-dM" ]; then
  echo "#define __clang__ 1"
  exit 0
fi
if [ "$1" = "--version" ]; then
  echo "clang version 19.1.0"
  exit 0
fi
exit 0
"""

RECORDER = """#!/bin/bash
echo "CXX $*" >> "$CXXLOG"
exec {gxx} "$@"
"""


def _manifest(root: Path, sources: list[Path], standard: str = "c++17") -> Path:
    path = root / "cpp_compile_manifest.json"
    path.write_text(json.dumps({
        "cxx_standard": standard,
        "include_dirs": [],
        "sources": [{"path": str(s)} for s in sources],
        "runtime": {},
    }), encoding="utf-8")
    return path


def _run(args: list[object], env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, str(TOOL), *map(str, args)],
                          capture_output=True, text=True, env=env)


def _sources(root: Path) -> list[Path]:
    a = root / "a.cpp"
    b = root / "b.cpp"
    a.write_text("int helper();\nint main() { return helper() == 45 ? 0 : 1; }\n", encoding="utf-8")
    b.write_text("int helper() { int s = 0; for (int i = 0; i < 10; ++i) s += i; return s; }\n",
                 encoding="utf-8")
    return [a, b]


def _gcda_files(profile_dir: Path, obj_dir: Path, names: list[str]) -> None:
    for name in names:
        obj = obj_dir / name
        gcda = Path(str(profile_dir) + str(obj.with_suffix(".gcda")))
        gcda.parent.mkdir(parents=True, exist_ok=True)
        gcda.write_bytes(b"")


class StubCompilerTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.addCleanup(self._tmp.cleanup)
        self.cxx = self.root / "stub_cxx.sh"
        self.cxx.write_text(STUB_COMPILER, encoding="utf-8")
        self.cxx.chmod(0o755)
        self.sources = _sources(self.root)
        self.manifest = _manifest(self.root, self.sources)
        self.pgo = self.root / "pgo"

    def _generate(self, *extra: object, env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
        return _run(["--manifest", self.manifest, "--out", self.root / "bin_gen",
                     "--obj-dir", self.root / "obj", "--cxx", self.cxx, "--jobs", "1",
                     "--extra-include", self.root, "--pgo-generate", self.pgo, *extra], env=env)

    def _use(self, *extra: object, env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
        return _run(["--manifest", self.manifest, "--out", self.root / "bin_use",
                     "--cxx", self.cxx, "--jobs", "1",
                     "--extra-include", self.root, "--pgo-use", self.pgo, *extra], env=env)

    def test_generate_records_profile_identity(self) -> None:
        result = self._generate()
        self.assertEqual(result.returncode, 0, result.stderr)
        marker = json.loads((self.pgo / "pyc_pgo.json").read_text(encoding="utf-8"))
        self.assertEqual(marker["obj_dir"], str((self.root / "obj").resolve()))
        self.assertIn("GCC", marker["compiler"])
        for key in ("flags", "includes", "tu_sha256", "manifest_sha256"):
            self.assertTrue(marker[key], key)

    def test_use_requires_profile_data(self) -> None:
        self.assertEqual(self._generate().returncode, 0)
        result = self._use()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no profile data", result.stderr)

    def test_use_reports_missing_translation_units(self) -> None:
        self.assertEqual(self._generate().returncode, 0)
        _gcda_files(self.pgo, Path(json.loads((self.pgo / "pyc_pgo.json").read_text())["obj_dir"]),
                    ["a.cpp.o"])
        result = self._use()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing profile for b.cpp.o", result.stderr)
        self.assertIn("--pgo-allow-partial", result.stderr)
        partial = self._use("--pgo-allow-partial")
        self.assertEqual(partial.returncode, 0, partial.stderr)
        self.assertIn("pgo: 1/2 profile files", partial.stderr)

    def test_use_flags(self) -> None:
        self.assertEqual(self._generate().returncode, 0)
        _gcda_files(self.pgo, Path(json.loads((self.pgo / "pyc_pgo.json").read_text())["obj_dir"]),
                    ["a.cpp.o", "b.cpp.o"])
        log = self.root / "cxx.log"
        env = dict(os.environ, CXXLOG=str(log))
        recorder = self.root / "recorder.sh"
        recorder.write_text(RECORDER.format(gxx=self.cxx), encoding="utf-8")
        recorder.chmod(0o755)
        result = self._use("--cxx", recorder, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("pgo: 2/2 profile files", result.stderr)
        calls = log.read_text(encoding="utf-8")
        self.assertIn("-fprofile-use=" + str(self.pgo), calls)
        self.assertIn("-fprofile-correction", calls)
        self.assertIn("-Wmissing-profile", calls)
        self.assertIn("-Werror=missing-profile", calls)

    def test_identity_mismatch_rejected(self) -> None:
        self.assertEqual(self._generate().returncode, 0)
        marker_path = self.pgo / "pyc_pgo.json"
        marker = json.loads(marker_path.read_text())
        _gcda_files(self.pgo, Path(marker["obj_dir"]), ["a.cpp.o", "b.cpp.o"])
        marker["flags"] = "-std=c++20 -O2"
        marker_path.write_text(json.dumps(marker), encoding="utf-8")
        result = self._use()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("different code or flags", result.stderr)
        forced = self._use("--pgo-force")
        self.assertEqual(forced.returncode, 0, forced.stderr)

    def test_marker_missing_rejected(self) -> None:
        self.pgo.mkdir()
        result = self._use()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing PGO profile metadata", result.stderr)

    def test_obj_dir_mismatch_rejected(self) -> None:
        self.assertEqual(self._generate().returncode, 0)
        marker = json.loads((self.pgo / "pyc_pgo.json").read_text())
        _gcda_files(self.pgo, Path(marker["obj_dir"]), ["a.cpp.o", "b.cpp.o"])
        result = _run(["--manifest", self.manifest, "--out", self.root / "bin_use",
                       "--obj-dir", self.root / "other_obj", "--cxx", self.cxx, "--jobs", "1",
                       "--pgo-use", self.pgo])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("generated with --obj-dir", result.stderr)

    def test_stale_profile_dir_rejected(self) -> None:
        self.assertEqual(self._generate().returncode, 0)
        marker = json.loads((self.pgo / "pyc_pgo.json").read_text())
        _gcda_files(self.pgo, Path(marker["obj_dir"]), ["a.cpp.o"])
        again = self._generate()
        self.assertNotEqual(again.returncode, 0)
        self.assertIn("already exists", again.stderr)
        self.assertEqual(self._generate("--pgo-force").returncode, 0)

    def test_parallel_train_flag(self) -> None:
        log = self.root / "cxx.log"
        env = dict(os.environ, CXXLOG=str(log))
        recorder = self.root / "recorder.sh"
        recorder.write_text(RECORDER.format(gxx=self.cxx), encoding="utf-8")
        recorder.chmod(0o755)
        self.assertEqual(self._generate("--cxx", recorder, "--pgo-parallel-train", env=env).returncode, 0)
        self.assertIn("-fprofile-update=atomic", log.read_text(encoding="utf-8"))

    def test_lto_flags_and_identity(self) -> None:
        log = self.root / "cxx.log"
        env = dict(os.environ, CXXLOG=str(log))
        recorder = self.root / "recorder.sh"
        recorder.write_text(RECORDER.format(gxx=self.cxx), encoding="utf-8")
        recorder.chmod(0o755)
        built = _run(["--manifest", self.manifest, "--out", self.root / "bin_lto",
                      "--obj-dir", self.root / "obj_lto", "--cxx", recorder, "--jobs", "1",
                      "--lto", "--extra-include", self.root], env=env)
        self.assertEqual(built.returncode, 0, built.stderr)
        calls = log.read_text(encoding="utf-8").splitlines()
        self.assertTrue(any("-flto" in line and " -c " in line for line in calls), calls)
        self.assertTrue(any("-flto" in line and " -c " not in line for line in calls), calls)

        self.assertEqual(self._generate().returncode, 0)
        marker = json.loads((self.pgo / "pyc_pgo.json").read_text())
        self.assertEqual(marker["lto"], "off")
        _gcda_files(self.pgo, Path(marker["obj_dir"]), ["a.cpp.o", "b.cpp.o"])
        mismatch = self._use("--lto")
        self.assertNotEqual(mismatch.returncode, 0)
        self.assertIn("different code or flags", mismatch.stderr)
        forced = self._use("--lto", "--pgo-force")
        self.assertEqual(forced.returncode, 0, forced.stderr)

    def test_object_name_collision(self) -> None:
        first = self.root / "m1" / "same.cpp"
        second = self.root / "m2" / "same.cpp"
        for path in (first, second):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("int f1() { return 1; }\n" if path is first else "int f2() { return 1; }\n",
                            encoding="utf-8")
        target = self.root / "collision"
        target.mkdir()
        manifest = _manifest(target, [first, second])
        result = _run(["--manifest", manifest, "--out", self.root / "bin_collision",
                       "--cxx", self.cxx, "--jobs", "1"])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("object name collision", result.stderr)


class ContractTest(unittest.TestCase):
    def test_mutual_exclusion(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._manifest = _manifest(root, _sources(root))
            result = _run(["--manifest", self._manifest, "--out", root / "bin",
                           "--pgo-generate", root / "gen", "--pgo-use", root / "use"])
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("mutually exclusive", result.stderr)

    def test_clang_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest = _manifest(root, _sources(root))
            cxx = root / "clang_stub.sh"
            cxx.write_text(CLANG_STUB, encoding="utf-8")
            cxx.chmod(0o755)
            result = _run(["--manifest", manifest, "--out", root / "bin", "--cxx", cxx,
                           "--jobs", "1", "--pgo-generate", root / "pgo"])
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("GCC-only", result.stderr)
            self.assertIn("--cxx g++", result.stderr)


@unittest.skipUnless(GXX, "g++ not available")
class RealCompilerTest(unittest.TestCase):
    def test_two_stage_smoke(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            a = root / "main.cpp"
            b = root / "helper.cpp"
            a.write_text("""#include <cstdio>
int helper();
int main() { std::printf("%d\\n", helper()); return 0; }
""", encoding="utf-8")
            b.write_text("""int helper() {
  int s = 0;
  for (int i = 0; i < 10; ++i) s += i;
  return s;
}
""", encoding="utf-8")
            manifest = _manifest(root, [a, b])
            base = ["--manifest", manifest, "--obj-dir", root / "obj", "--cxx", GXX, "--jobs", "1"]

            def build(out: str, *extra: object) -> subprocess.CompletedProcess:
                return _run([*base, "--out", root / out, *extra])

            def run(binary: Path) -> str:
                done = subprocess.run([str(binary)], capture_output=True, text=True)
                self.assertEqual(done.returncode, 0, done.stderr)
                return done.stdout.strip()

            self.assertEqual(build("bin_plain").returncode, 0)
            self.assertEqual(run(root / "bin_plain"), "45")

            self.assertEqual(build("bin_gen", "--pgo-generate", root / "pgo").returncode, 0)
            self.assertEqual(run(root / "bin_gen"), "45")

            used = build("bin_use", "--pgo-use", root / "pgo")
            self.assertEqual(used.returncode, 0, used.stderr)
            self.assertIn("pgo: 2/2 profile files", used.stderr)
            self.assertEqual(run(root / "bin_use"), "45")

            empty = build("bin_bad", "--pgo-use", root / "empty")
            self.assertNotEqual(empty.returncode, 0)

    def test_default_flags_unchanged(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest = _manifest(root, _sources(root))
            log = root / "cxx.log"
            recorder = root / "recorder.sh"
            recorder.write_text(RECORDER.format(gxx=GXX), encoding="utf-8")
            recorder.chmod(0o755)
            env = dict(os.environ, CXXLOG=str(log))
            result = _run(["--manifest", manifest, "--out", root / "bin", "--obj-dir", root / "obj",
                           "--cxx", recorder, "--jobs", "1"], env=env)
            self.assertEqual(result.returncode, 0, result.stderr)
            calls = log.read_text(encoding="utf-8")
            self.assertNotIn("-fprofile", calls)
            self.assertIn("-std=c++17", calls)
            self.assertIn("-O2", calls)
            self.assertIn("-DNDEBUG", calls)


if __name__ == "__main__":
    unittest.main()