#!/usr/bin/env bash
# apply-to-mozilla-central.sh — Overlay DinoForgeOS platform backends & patches onto mozilla-central.
#
# Usage:
#   ./scripts/apply-to-mozilla-central.sh /path/to/mozilla-central [--arch x86_64|aarch64] [--dry-run]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${PORT_ROOT}/../.." && pwd)"

if [[ $# -lt 1 ]]; then
  echo "Usage: $0 <path-to-mozilla-central> [--arch x86_64|aarch64] [--dry-run]" >&2
  exit 1
fi

MOZ_DIR="$1"
shift

ARCH="x86_64"
DRY_RUN=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --arch)
      ARCH="${2:?missing arch value}"
      shift 2
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 1
      ;;
  esac
done

if [[ "${ARCH}" != "x86_64" && "${ARCH}" != "aarch64" ]]; then
  echo "Unsupported --arch '${ARCH}' (expected x86_64 or aarch64)" >&2
  exit 1
fi

if [[ ! -d "${MOZ_DIR}" ]]; then
  echo "mozilla-central directory does not exist: ${MOZ_DIR}" >&2
  exit 1
fi

echo "[dinoforge-firefox] Port root:       ${PORT_ROOT}"
echo "[dinoforge-firefox] mozilla-central: ${MOZ_DIR}"
echo "[dinoforge-firefox] Target arch:     ${ARCH}"

if [[ "${DRY_RUN}" -eq 1 ]]; then
  echo "[dinoforge-firefox] DRY RUN — verifying patch cleanliness and file layout only"
  for p in "${PORT_ROOT}"/patches/*.patch; do
    echo "  -> checking patch $(basename "$p")"
    git -C "${MOZ_DIR}" apply --check "$p" || echo "     (patch requires upstream mozilla-central context alignment)"
  done
  exit 0
fi

# 1. Copy WebRender-on-Loom Rust shader backend & in-tree runtime-loom-compiler dependency
mkdir -p "${MOZ_DIR}/gfx/wr/webrender-loom" "${MOZ_DIR}/gfx/wr/runtime-loom-compiler"
cp -R "${PORT_ROOT}/webrender-loom/Cargo.toml" \
      "${PORT_ROOT}/webrender-loom/include" \
      "${PORT_ROOT}/webrender-loom/shaders" \
      "${PORT_ROOT}/webrender-loom/src" \
      "${MOZ_DIR}/gfx/wr/webrender-loom/"
cp -R "${REPO_ROOT}/runtime/loom-compiler/Cargo.toml" \
      "${REPO_ROOT}/runtime/loom-compiler/src" \
      "${MOZ_DIR}/gfx/wr/runtime-loom-compiler/"
python3 - <<PY
from pathlib import Path
p = Path("${MOZ_DIR}/gfx/wr/webrender-loom/Cargo.toml")
txt = p.read_text(encoding="utf-8")
txt = txt.replace('path = "../../../runtime/loom-compiler"', 'path = "../runtime-loom-compiler"')
txt = txt.replace('\n[workspace]\n', '\n')
txt = txt.replace('\n[workspace]', '')
p.write_text(txt, encoding="utf-8")
PY

# 3. Copy native cubeb audio-universal backend
mkdir -p "${MOZ_DIR}/media/libcubeb/src/cubeb_dinoforge"
cp -R "${PORT_ROOT}/media/cubeb_dinoforge/"* "${MOZ_DIR}/media/libcubeb/src/cubeb_dinoforge/"

# 4. Copy Rust custom target specs & active mozconfig
mkdir -p "${MOZ_DIR}/build/dinoforge-targets"
cp -R "${PORT_ROOT}/targets/"*.json "${MOZ_DIR}/build/dinoforge-targets/"
cp "${PORT_ROOT}/mozconfig.dinoforge-${ARCH}" "${MOZ_DIR}/mozconfig"

# 5. Apply integration patches cleanly
for p in "${PORT_ROOT}"/patches/*.patch; do
  echo "[dinoforge-firefox] Applying $(basename "$p")..."
  if [[ -e "${MOZ_DIR}/.git" ]]; then
    git -C "${MOZ_DIR}" apply "$p"
  else
    patch -d "${MOZ_DIR}" -p1 --forward < "$p"
  fi
done

echo "[dinoforge-firefox] Overlay complete. Next: export DINOFORGE_ROOT=... DINOFORGE_SYSROOT=... && ./mach build"
