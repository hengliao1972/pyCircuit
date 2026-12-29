#!/usr/bin/env bash
set -euo pipefail

PYC_ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"

pyc_log() {
  echo "[pyc] $*"
}

pyc_warn() {
  echo "[pyc][warn] $*" >&2
}

pyc_die() {
  echo "[pyc][error] $*" >&2
  exit 1
}

# Number of parallel case workers (default 1 = serial). Gate scripts accept
# PYC_CASE_JOBS to run independent cases concurrently on multi-core runners.
pyc_case_jobs() {
  local jobs="${PYC_CASE_JOBS:-1}"
  if ! [[ "${jobs}" =~ ^[0-9]+$ ]] || [[ "${jobs}" -lt 1 ]]; then
    jobs=1
  fi
  echo "${jobs}"
}

# Run <fn> once per non-empty stdin line (the line is passed as $1), using up to
# PYC_CASE_JOBS workers. Each call runs in its own subshell so a pyc_die inside
# <fn> only fails that case; returns non-zero if any call failed.
# With PYC_CASE_JOBS=1 the calls run serially in the current shell.
pyc_parallel_for_each_line() {
  local fn="$1"
  local jobs
  jobs="$(pyc_case_jobs)"
  local line=""
  local rc=0
  if [[ "${jobs}" -le 1 ]]; then
    while IFS= read -r line; do
      [[ -n "${line}" ]] || continue
      "${fn}" "${line}" || rc=1
    done
    return "${rc}"
  fi

  local pids=()
  local running=0
  while IFS= read -r line; do
    [[ -n "${line}" ]] || continue
    while [[ "${running}" -ge "${jobs}" ]]; do
      sleep 0.2
      running="$(jobs -rp | wc -l | tr -d ' ')"
    done
    "${fn}" "${line}" &
    pids[${#pids[@]}]=$!
    running=$((running + 1))
  done
  local pid=""
  for pid in ${pids[@]+"${pids[@]}"}; do
    wait "${pid}" || rc=1
  done
  return "${rc}"
}

pyc_toolchain_root() {
  if [[ -n "${PYC_TOOLCHAIN_ROOT:-}" && -d "${PYC_TOOLCHAIN_ROOT}" ]]; then
    echo "${PYC_TOOLCHAIN_ROOT}"
    return 0
  fi

  if [[ -n "${PYCC:-}" && -x "${PYCC}" ]]; then
    local pycc_dir
    pycc_dir="$(cd -- "$(dirname -- "${PYCC}")" && pwd)"
    if [[ "$(basename -- "${pycc_dir}")" == "bin" ]]; then
      echo "$(cd -- "${pycc_dir}/.." && pwd)"
      return 0
    fi
  fi

  local candidates=(
    "${PYC_ROOT_DIR}/.pycircuit_out/toolchain/install"
    "${PYC_ROOT_DIR}/dist/pycircuit"
  )
  local c=""
  for c in "${candidates[@]}"; do
    if [[ -x "${c}/bin/pycc" || -x "${c}/bin/pycc.exe" ]]; then
      echo "${c}"
      return 0
    fi
  done

  return 1
}

pyc_find_pycc() {
  if [[ -n "${PYCC:-}" && -x "${PYCC}" ]]; then
    if root="$(pyc_toolchain_root 2>/dev/null)"; then
      export PYC_TOOLCHAIN_ROOT="${root}"
    fi
    return 0
  fi

  local exe_suffix=""
  case "$(uname -s 2>/dev/null || true)" in
    MINGW*|MSYS*|CYGWIN*) exe_suffix=".exe";;
  esac

  local toolchain_root=""
  if toolchain_root="$(pyc_toolchain_root 2>/dev/null)"; then
    if [[ -x "${toolchain_root}/bin/pycc${exe_suffix}" ]]; then
      export PYC_TOOLCHAIN_ROOT="${toolchain_root}"
      export PYCC="${toolchain_root}/bin/pycc${exe_suffix}"
      return 0
    fi
    if [[ -x "${toolchain_root}/bin/pycc" ]]; then
      export PYC_TOOLCHAIN_ROOT="${toolchain_root}"
      export PYCC="${toolchain_root}/bin/pycc"
      return 0
    fi
  fi

  local candidates=(
    # Preferred install-tree locations.
    "${PYC_ROOT_DIR}/.pycircuit_out/toolchain/install/bin/pycc${exe_suffix}"
    "${PYC_ROOT_DIR}/dist/pycircuit/bin/pycc${exe_suffix}"
    # Legacy build-tree locations.
    "${PYC_ROOT_DIR}/compiler/mlir/build2/bin/pycc${exe_suffix}"
    "${PYC_ROOT_DIR}/build/bin/pycc${exe_suffix}"
    "${PYC_ROOT_DIR}/compiler/mlir/build/bin/pycc${exe_suffix}"
    "${PYC_ROOT_DIR}/build-top/bin/pycc${exe_suffix}"
    # Also allow non-suffixed names in case the environment provides them.
    "${PYC_ROOT_DIR}/.pycircuit_out/toolchain/install/bin/pycc"
    "${PYC_ROOT_DIR}/dist/pycircuit/bin/pycc"
    "${PYC_ROOT_DIR}/compiler/mlir/build2/bin/pycc"
    "${PYC_ROOT_DIR}/build/bin/pycc"
    "${PYC_ROOT_DIR}/compiler/mlir/build/bin/pycc"
    "${PYC_ROOT_DIR}/build-top/bin/pycc"
  )

  # Pick the newest executable among the common build locations. This avoids
  # accidentally grabbing an older `pycc` from a stale build directory.
  local best=""
  local best_mtime=0
  for c in "${candidates[@]}"; do
    if [[ -x "${c}" ]]; then
      local mtime=0
      if mtime="$(stat -f %m "${c}" 2>/dev/null)"; then
        :
      elif mtime="$(stat -c %Y "${c}" 2>/dev/null)"; then
        :
      else
        mtime=0
      fi
      if (( mtime > best_mtime )); then
        best="${c}"
        best_mtime="${mtime}"
      fi
    fi
  done
  if [[ -n "${best}" ]]; then
    export PYCC="${best}"
    if root="$(pyc_toolchain_root 2>/dev/null)"; then
      export PYC_TOOLCHAIN_ROOT="${root}"
    fi
    return 0
  fi

  if command -v pycc >/dev/null 2>&1; then
    export PYCC
    PYCC="$(command -v pycc)"
    if root="$(pyc_toolchain_root 2>/dev/null)"; then
      export PYC_TOOLCHAIN_ROOT="${root}"
    fi
    return 0
  fi

  if command -v pycc.exe >/dev/null 2>&1; then
    export PYCC
    PYCC="$(command -v pycc.exe)"
    if root="$(pyc_toolchain_root 2>/dev/null)"; then
      export PYC_TOOLCHAIN_ROOT="${root}"
    fi
    return 0
  fi

  pyc_die "missing pycc (set PYCC=... or build it with: flows/scripts/pyc build)"
}

pyc_pythonpath() {
  if [[ "${PYC_USE_INSTALLED_PYTHON_PACKAGE:-0}" == "1" ]]; then
    echo "${PYC_PYTHONPATH:-}"
    return 0
  fi

  if [[ -n "${PYC_PYTHONPATH:-}" ]]; then
    echo "${PYC_PYTHONPATH}"
    return 0
  fi

  # Prefer editable install (`pip install -e .`), but fall back to PYTHONPATH for
  # repo-local runs.  iplib/ is the standard IP library (RegFile, FIFO, Cache, …).
  echo "${PYC_ROOT_DIR}/compiler/frontend:${PYC_ROOT_DIR}/designs:${PYC_ROOT_DIR}"
}

pyc_out_root() {
  echo "${PYC_ROOT_DIR}/.pycircuit_out"
}
