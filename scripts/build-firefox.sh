#!/usr/bin/env bash
# build-firefox.sh — Build & package upstream mozilla-central Firefox for DinoForgeOS.
#
# Usage:
#   ./ports/firefox/scripts/build-firefox.sh [--arch aarch64|x86_64|all] [--no-package]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${PORT_ROOT}/../.." && pwd)"

ARCH="all"
DO_PKG=1

while [[ $# -gt 0 ]]; do
  case "$1" in
    --arch)
      ARCH="${2:?missing arch}"
      shift 2
      ;;
    --no-package)
      DO_PKG=0
      shift
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 1
      ;;
  esac
done

SRC_DIR="${DINOFORGE_MOZILLA_SRC:-${REPO_ROOT}/target/firefox-src}"
UPSTREAM_SRC="${MOZILLA_CENTRAL_DIR:-${HOME}/src/mozilla-central}"

if [[ ! -d "${SRC_DIR}" ]]; then
  if [[ ! -d "${UPSTREAM_SRC}" ]]; then
    echo "Missing mozilla-central source at ${UPSTREAM_SRC} or ${SRC_DIR}" >&2
    exit 1
  fi
  git -C "${UPSTREAM_SRC}" worktree add --detach "${SRC_DIR}" HEAD
  "${SCRIPT_DIR}/apply-to-mozilla-central.sh" "${SRC_DIR}" --arch aarch64
fi

PYTHON_BIN="${MACH_PYTHON:-$(command -v python3.11 || command -v python3)}"
export DINOFORGE_ROOT="${REPO_ROOT}"
export DINOFORGE_SYSROOT="${REPO_ROOT}/runtime/sdk/sysroot"
export MOZBUILD_STATE_PATH="${REPO_ROOT}/target/firefox-mozbuild"
export MOZ_DISABLE_PSUTIL=1
export PATH="/opt/homebrew/opt/llvm@21/bin:/opt/homebrew/bin:${HOME}/.cargo/bin:${PATH}"
export DINOFORGE_REAL_RUSTC="${DINOFORGE_REAL_RUSTC:-$(rustup which rustc)}"
export CARGO="${CARGO:-$(rustup which cargo)}"
export HOST_CC="${HOST_CC:-clang}"
export HOST_CXX="${HOST_CXX:-clang++}"

build_one() {
  local target_arch="$1"
  echo "[build-firefox] Building Mozilla Firefox for ${target_arch}-unknown-dinoforge..."
  export MOZCONFIG="${PORT_ROOT}/mozconfig.dinoforge-${target_arch}"
  (
    cd "${SRC_DIR}"
    "${PYTHON_BIN}" ./mach --no-interactive build -j8
    "${PYTHON_BIN}" ./mach --no-interactive package
  )
  if [[ "${DO_PKG}" -eq 1 ]]; then
    "${SCRIPT_DIR}/package-firefox-app.sh" "${target_arch}"
  fi
}

if [[ "${ARCH}" == "all" ]]; then
  build_one aarch64
  build_one x86_64
elif [[ "${ARCH}" == "aarch64" || "${ARCH}" == "x86_64" ]]; then
  build_one "${ARCH}"
else
  echo "Unsupported --arch '${ARCH}' (expected aarch64, x86_64, or all)" >&2
  exit 1
fi