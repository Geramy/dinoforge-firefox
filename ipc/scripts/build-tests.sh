#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IPC_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
FIREFOX_PORT_DIR="$(cd "${IPC_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${FIREFOX_PORT_DIR}/../.." && pwd)"

CUBEB_DIR="${FIREFOX_PORT_DIR}/media/cubeb_dinoforge"
TESTS_SRC="${FIREFOX_PORT_DIR}/tests"
SYSROOT_BASE="${REPO_ROOT}/runtime/sdk/sysroot"
OUT_BASE="${REPO_ROOT}/target/gecko-ipc-tests"

LLVM_BIN="${DINOFORGE_LLVM_BIN:-/opt/homebrew/opt/llvm@21/bin}"
if [[ ! -x "${LLVM_BIN}/clang++" ]]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
fi
CXX_BIN="${LLVM_BIN}/clang++"
READELF_BIN="${LLVM_BIN}/llvm-readelf"
LD_LLD_BIN="${DINOFORGE_LD_LLD:-/opt/homebrew/bin/ld.lld}"
if [[ ! -x "${LD_LLD_BIN}" && -x "${LLVM_BIN}/ld.lld" ]]; then
    LD_LLD_BIN="${LLVM_BIN}/ld.lld"
fi

build_arch() {
    local arch="$1"
    local sysroot="${SYSROOT_BASE}/${arch}"
    local inc="${sysroot}/include"
    local lib="${sysroot}/lib"
    local out="${OUT_BASE}/${arch}"
    local arch_flags=""
    case "${arch}" in
        aarch64) arch_flags="-march=armv8-a -ftls-model=initial-exec" ;;
        x86_64)  arch_flags="-march=x86-64-v2 -ftls-model=initial-exec" ;;
        *) echo "Unsupported arch: ${arch}" >&2; exit 1 ;;
    esac

    rm -rf "${out}"
    mkdir -p "${out}/bin" "${out}/obj"

    local clang_res_inc
    clang_res_inc="$("${CXX_BIN}" -print-resource-dir)/include"

    local cxx_common=(
        "${CXX_BIN}"
        "--target=${arch}-unknown-linux-musl"
        "--ld-path=${LD_LLD_BIN}"
        "-O2" "-fPIC" ${arch_flags}
        "-std=c++20"
        "-Wall" "-Wextra" "-Werror"
        "-U__linux__" "-U__linux" "-Ulinux"
        "-D__dinoforge__" "-D__DINOFORGE_OS__" "-D_LIBCPP_HAS_MUSL_LIBC"
        "-nostdinc++" "-nostdinc"
        "-isystem" "${inc}/c++/v1"
        "-isystem" "${inc}"
        "-isystem" "${clang_res_inc}"
        "-I${inc}/nspr"
        "-I${REPO_ROOT}/runtime/sdk/cpp/include"
        "-I${IPC_DIR}"
        "-I${CUBEB_DIR}"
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

    echo "[gecko-ipc-tests:${arch}] Compiling df_ipc_chromium.cpp..."
    "${cxx_common[@]}" -c "${IPC_DIR}/df_ipc_chromium.cpp" -o "${out}/obj/df_ipc_chromium.o"

    echo "[gecko-ipc-tests:${arch}] Compiling cubeb_dinoforge.cpp..."
    "${cxx_common[@]}" -c "${CUBEB_DIR}/cubeb_dinoforge.cpp" -o "${out}/obj/cubeb_dinoforge.o"

    echo "[gecko-ipc-tests:${arch}] Compiling test_gecko_ipc_cubeb.cpp..."
    "${cxx_common[@]}" -c "${TESTS_SRC}/test_gecko_ipc_cubeb.cpp" -o "${out}/obj/test_gecko_ipc_cubeb.o"

    echo "[gecko-ipc-tests:${arch}] Linking test_gecko_ipc_cubeb..."
    "${cxx_common[@]}" "${exe_ldflags[@]}" \
        "${lib}/crti.o" "${lib}/crtbeginS.o" "${lib}/Scrt1.o" \
        "${out}/obj/test_gecko_ipc_cubeb.o" \
        "${out}/obj/df_ipc_chromium.o" \
        "${out}/obj/cubeb_dinoforge.o" \
        "-L${lib}" -lnspr4 -lc++ -lc++abi -lunwind \
        "${lib}/libc.so" "${lib}/ld-dino.so" "${lib}/libclang_rt.builtins.a" \
        "${lib}/crtendS.o" "${lib}/crtn.o" \
        -o "${out}/bin/test_gecko_ipc_cubeb"

    "${READELF_BIN}" -l -d "${out}/bin/test_gecko_ipc_cubeb" | grep -E "INTERP|Requesting|NEEDED|RELR|GNU_HASH|RELRO"
}

ARCH_ARG="${1:-all}"
case "${ARCH_ARG}" in
    aarch64|x86_64) build_arch "${ARCH_ARG}" ;;
    all) build_arch aarch64; build_arch x86_64 ;;
    *) echo "Usage: $0 [aarch64|x86_64|all]" >&2; exit 1 ;;
esac
