#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
SM_DIR="$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(CDPATH= cd -- "$SM_DIR/../../.." && pwd)"

MOZILLA_CENTRAL="${MOZILLA_CENTRAL:-$HOME/src/mozilla-central}"
WORKTREE="${WORKTREE:-$REPO_ROOT/target/sm-worktree}"
OUT_DIR="$SM_DIR/out"

if [ -x "/opt/homebrew/opt/llvm@21/bin/clang" ]; then
  LLVM_BIN="/opt/homebrew/opt/llvm@21/bin"
elif [ -x "/opt/homebrew/opt/llvm/bin/clang" ]; then
  LLVM_BIN="/opt/homebrew/opt/llvm/bin"
else
  LLVM_BIN="$(dirname -- "$(command -v clang)")"
fi

if command -v rustup >/dev/null 2>&1; then
  REAL_RUSTC="$(rustup which rustc)"
  REAL_CARGO="$(rustup which cargo)"
  REAL_RUSTDOC="$(rustup which rustdoc)"
else
  REAL_RUSTC="$(command -v rustc)"
  REAL_CARGO="$(command -v cargo)"
  REAL_RUSTDOC="$(command -v rustdoc)"
fi

HOST_RUST_SYSROOT="$("$REAL_RUSTC" --print sysroot)"
HOST_RUST_TRIPLE="$("$REAL_RUSTC" -vV | awk '/^host:/ {print $2}')"

ensure_worktree() {
  if [ ! -d "$WORKTREE/js/src" ]; then
    echo "==> Creating isolated SpiderMonkey worktree at $WORKTREE"
    git -C "$MOZILLA_CENTRAL" worktree add --detach "$WORKTREE" HEAD
    PATCH_FILE="$REPO_ROOT/ports/firefox/patches/0007-spidermonkey-dinoforge.patch"
    if [ -f "$PATCH_FILE" ]; then
      git -C "$WORKTREE" apply "$PATCH_FILE"
    fi
  fi
}

stage_rust_sysroots() {
  local mode arch src dst
  for mode in abort unwind; do
    dst="$REPO_ROOT/target/sm-rust-sysroot/$mode"
    rm -rf "$dst"
    mkdir -p "$dst/lib/rustlib"
    ln -sfn "$HOST_RUST_SYSROOT/lib/rustlib/$HOST_RUST_TRIPLE" "$dst/lib/rustlib/$HOST_RUST_TRIPLE"

    for arch in aarch64 x86_64; do
      src="$REPO_ROOT/target/rust-std-build/${arch}-panic_${mode}/target/${arch}-unknown-dinoforge/release/build"
      if [ ! -d "$src" ]; then
        echo "ERROR: Missing prebuilt Rust std at $src (run ports/rust-dinoforge/scripts/build-std.sh)" >&2
        exit 1
      fi
      mkdir -p "$dst/lib/rustlib/${arch}-unknown-dinoforge/lib"
      find "$src" -type f \( -name '*.rlib' -o -name '*.rmeta' \) -exec cp -f {} "$dst/lib/rustlib/${arch}-unknown-dinoforge/lib/" \;
    done
  done
}

build_arch() {
  local arch="$1"
  local objdir="$REPO_ROOT/target/sm-obj-$arch"
  local target_triple="${arch}-unknown-dinoforge"
  local host_triple
  host_triple="$(uname -m)-apple-darwin"
  if [ "$(uname -m)" = "arm64" ]; then
    host_triple="aarch64-apple-darwin"
  fi

  mkdir -p "$objdir" "$OUT_DIR/$arch"

  echo "==> Configuring SpiderMonkey ($target_triple) in $objdir"
  (
    cd "$objdir"
    export CC="$SM_DIR/bin/dinoforge-cc-$arch"
    export CXX="$SM_DIR/bin/dinoforge-cxx-$arch"
    export HOST_CC="$LLVM_BIN/clang"
    export HOST_CXX="$LLVM_BIN/clang++"
    export AR="$LLVM_BIN/llvm-ar"
    export RANLIB="$LLVM_BIN/llvm-ranlib"
    export NM="$LLVM_BIN/llvm-nm"
    export STRIP="$LLVM_BIN/llvm-strip"
    export OBJDUMP="$LLVM_BIN/llvm-objdump"
    export READELF="$LLVM_BIN/llvm-readelf"
    export DINOFORGE_REAL_RUSTC="$REAL_RUSTC"
    export RUSTC="$SM_DIR/bin/dinoforge-rustc"
    export CARGO="$REAL_CARGO"
    export RUSTDOC="$REAL_RUSTDOC"
    export RUST_TARGET_PATH="$REPO_ROOT/ports/firefox/targets"
    export MOZ_NO_RESET_PATH=1
    export MOZBUILD_STATE_PATH="${MOZBUILD_STATE_PATH:-$REPO_ROOT/target/sm-mozbuild}"
    if [ -x "/opt/homebrew/bin/cbindgen" ] && [ -z "${CBINDGEN:-}" ]; then
      export CBINDGEN="/opt/homebrew/bin/cbindgen"
    fi
    mkdir -p "$MOZBUILD_STATE_PATH"
    if [ -z "${PYTHON3:-}" ]; then
      for py in python3.11 python3.12 python3.10 python3; do
        if command -v "$py" >/dev/null 2>&1; then
          PYTHON3="$(command -v "$py")"
          break
        fi
      done
    fi
    export PYTHON3

    "$WORKTREE/js/src/configure" \
      --host="$host_triple" \
      --target="$target_triple" \
      --enable-project=js \
      --disable-shared-js \
      --enable-jit \
      --enable-wasm-simd \
      --enable-optimize="-O2" \
      --disable-debug \
      --disable-tests \
      --with-intl-api \
      --without-system-zlib \
      --disable-nspr-build \
      --disable-jemalloc

    local jobs
    jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc)"
    echo "==> Building SpiderMonkey ($target_triple) with -j$jobs"
    make -j"$jobs"
  )

  cp -f "$objdir/dist/bin/js" "$OUT_DIR/$arch/js"
  "$LLVM_BIN/llvm-strip" --strip-debug "$OUT_DIR/$arch/js"
  chmod +x "$OUT_DIR/$arch/js"
  "$LLVM_BIN/llvm-readelf" -h -l -d "$OUT_DIR/$arch/js" | sed -n '1,80p'
}

ensure_worktree
stage_rust_sysroots

REQ_ARCH="${1:-all}"
case "$REQ_ARCH" in
  aarch64|x86_64)
    build_arch "$REQ_ARCH"
    ;;
  all)
    build_arch aarch64
    build_arch x86_64
    ;;
  *)
    echo "usage: $0 [aarch64|x86_64|all]" >&2
    exit 2
    ;;
esac
