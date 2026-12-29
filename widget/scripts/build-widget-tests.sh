#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WIDGET_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
FIREFOX_PORT_DIR="$(cd "${WIDGET_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${FIREFOX_PORT_DIR}/../.." && pwd)"

WIDGET_SRC="${WIDGET_DIR}/dinoforge"
WEBRENDER_DIR="${FIREFOX_PORT_DIR}/webrender-loom"
TESTS_SRC="${FIREFOX_PORT_DIR}/tests"
LIBDINO_DIR="${REPO_ROOT}/runtime/sdk/libdino"
SYSROOT_BASE="${REPO_ROOT}/runtime/sdk/sysroot"
RUST_PORT_DIR="${REPO_ROOT}/ports/rust-dinoforge"
WR_TARGET_DIR="${REPO_ROOT}/target/gkq4-wr-build"
OUT_BASE="${REPO_ROOT}/target/gkq4-widget-tests"

LLVM_BIN="${DINOFORGE_LLVM_BIN:-/opt/homebrew/opt/llvm@21/bin}"
if [[ ! -x "${LLVM_BIN}/clang++" ]]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
fi
CC_BIN="${LLVM_BIN}/clang"
CXX_BIN="${LLVM_BIN}/clang++"
READELF_BIN="${LLVM_BIN}/llvm-readelf"
LD_LLD_BIN="${DINOFORGE_LD_LLD:-/opt/homebrew/bin/ld.lld}"
if [[ ! -x "${LD_LLD_BIN}" && -x "${LLVM_BIN}/ld.lld" ]]; then
    LD_LLD_BIN="${LLVM_BIN}/ld.lld"
fi

if [[ ! -d "${REPO_ROOT}/target/rust-dinoforge-sysroot/lib/rustlib/src/rust/library/vendor" ]]; then
    "${RUST_PORT_DIR}/scripts/prepare-sysroot.sh"
fi

build_arch() {
    local arch="$1"
    local sysroot="${SYSROOT_BASE}/${arch}"
    local inc="${sysroot}/include"
    local lib="${sysroot}/lib"
    local out="${OUT_BASE}/${arch}"
    local target_json="${RUST_PORT_DIR}/targets/${arch}-unknown-dinoforge.json"
    local vendor_dir="${REPO_ROOT}/target/rust-dinoforge-sysroot/lib/rustlib/src/rust/library/vendor"
    local wr_lib="${WR_TARGET_DIR}/${arch}-unknown-dinoforge/release/libwebrender_loom.a"

    local arch_flags=""
    case "${arch}" in
        aarch64) arch_flags="-march=armv8-a -ftls-model=initial-exec" ;;
        x86_64)  arch_flags="-march=x86-64-v2 -ftls-model=initial-exec" ;;
        *) echo "Unsupported arch: ${arch}" >&2; exit 1 ;;
    esac

    echo "[widget-tests:${arch}] Building libwebrender_loom.a for ${arch}-unknown-dinoforge..."
    RUSTC="${RUST_PORT_DIR}/bin/dinoforge-rustc" \
    RUSTFLAGS="-D warnings -Cpanic=abort" \
    CARGO_TARGET_AARCH64_UNKNOWN_DINOFORGE_LINKER="${RUST_PORT_DIR}/bin/dinoforge-lld-aarch64" \
    CARGO_TARGET_X86_64_UNKNOWN_DINOFORGE_LINKER="${RUST_PORT_DIR}/bin/dinoforge-lld-x86_64" \
    cargo build \
        --manifest-path "${WEBRENDER_DIR}/Cargo.toml" \
        --target "${target_json}" \
        --target-dir "${WR_TARGET_DIR}" \
        --offline \
        --config "source.crates-io.replace-with='vendored-sources'" \
        --config "source.vendored-sources.directory='${vendor_dir}'" \
        -Z json-target-spec \
        -Z build-std=std,panic_abort \
        --release

    if [[ ! -f "${wr_lib}" ]]; then
        echo "Missing ${wr_lib}" >&2
        exit 1
    fi

    rm -rf "${out}"
    mkdir -p "${out}/bin" "${out}/obj"

    local clang_res_inc
    clang_res_inc="$("${CXX_BIN}" -print-resource-dir)/include"

    local c_common=(
        "${CC_BIN}"
        "--target=${arch}-unknown-linux-musl"
        "--ld-path=${LD_LLD_BIN}"
        "-O2" "-fPIC" ${arch_flags}
        "-Wall" "-Wextra" "-Werror"
        "-U__linux__" "-U__linux" "-Ulinux"
        "-D__dinoforge__" "-D__DINOFORGE_OS__"
        "-nostdinc"
        "-isystem" "${inc}"
        "-isystem" "${clang_res_inc}"
        "-I${LIBDINO_DIR}/include"
        "-I${REPO_ROOT}/runtime/sdk/cpp/include"
        "-Wno-unused-command-line-argument"
    )

    local cxx_common=(
        "${CXX_BIN}"
        "--target=${arch}-unknown-linux-musl"
        "--ld-path=${LD_LLD_BIN}"
        "-O2" "-fPIC" ${arch_flags}
        "-std=c++20"
        "-Wall" "-Wextra" "-Werror"
        "-U__linux__" "-U__linux" "-Ulinux"
        "-D__dinoforge__" "-D__DINOFORGE_OS__" "-D_LIBCPP_HAS_MUSL_LIBC"
        "-DDF_LINK_WEBRENDER_LOOM"
        "-nostdinc++" "-nostdinc"
        "-isystem" "${inc}/c++/v1"
        "-isystem" "${inc}"
        "-isystem" "${clang_res_inc}"
        "-I${LIBDINO_DIR}/include"
        "-I${REPO_ROOT}/runtime/sdk/cpp/include"
        "-I${WIDGET_SRC}"
        "-I${WEBRENDER_DIR}/include"
        "-Wno-unused-command-line-argument"
    )

    local exe_ldflags=(
        "-nostdlib" "-pie"
        "-Wl,--dynamic-linker=/lib/ld-dino.so"
        "-Wl,--hash-style=gnu"
        "-Wl,--pack-dyn-relocs=relr"
        "-Wl,-z,relro"
        "-Wl,-z,now"
        "-Wl,-z,noexecstack"
        "-Wl,-z,max-page-size=4096"
        "-Wl,-rpath,/lib"
    )

    echo "[widget-tests:${arch}] Compiling window_client.c..."
    "${c_common[@]}" -c "${LIBDINO_DIR}/src/window_client.c" -o "${out}/obj/window_client.o"

    for src in CompositorWidgetDinoforge nsWindow nsAppShell nsScreenManager nsClipboard nsLookAndFeel nsWidgetFactory; do
        echo "[widget-tests:${arch}] Compiling ${src}.cpp..."
        "${cxx_common[@]}" -c "${WIDGET_SRC}/${src}.cpp" -o "${out}/obj/${src}.o"
    done

    echo "[widget-tests:${arch}] Compiling test_widget_qemu.cpp..."
    "${cxx_common[@]}" -c "${TESTS_SRC}/test_widget_qemu.cpp" -o "${out}/obj/test_widget_qemu.o"

    echo "[widget-tests:${arch}] Linking test_widget_qemu..."
    "${cxx_common[@]}" "${exe_ldflags[@]}" \
        "${lib}/crti.o" "${lib}/crtbeginS.o" "${lib}/Scrt1.o" \
        "${out}/obj/test_widget_qemu.o" \
        "${out}/obj/CompositorWidgetDinoforge.o" \
        "${out}/obj/nsWindow.o" \
        "${out}/obj/nsAppShell.o" \
        "${out}/obj/nsScreenManager.o" \
        "${out}/obj/nsClipboard.o" \
        "${out}/obj/nsLookAndFeel.o" \
        "${out}/obj/nsWidgetFactory.o" \
        "${out}/obj/window_client.o" \
        "${wr_lib}" \
        "-L${lib}" -lc++ -lc++abi -lunwind \
        "${lib}/libc.so" "${lib}/ld-dino.so" "${lib}/libclang_rt.builtins.a" \
        "${lib}/crtendS.o" "${lib}/crtn.o" \
        -o "${out}/bin/test_widget_qemu"

    "${READELF_BIN}" -l -d "${out}/bin/test_widget_qemu" | grep -E "INTERP|Requesting|NEEDED|RELR|GNU_HASH|RELRO"
}

ARCH_ARG="${1:-all}"
case "${ARCH_ARG}" in
    aarch64|x86_64) build_arch "${ARCH_ARG}" ;;
    all) build_arch aarch64; build_arch x86_64 ;;
    *) echo "Usage: $0 [aarch64|x86_64|all]" >&2; exit 1 ;;
esac
