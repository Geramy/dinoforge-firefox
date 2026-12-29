#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${PORT_DIR}/../../.." && pwd)"
TESTS_SRC="${PORT_DIR}/tests"
SYSROOT_BASE="${REPO_ROOT}/runtime/sdk/sysroot"
OUT_BASE="${REPO_ROOT}/target/nspr-nss-tests"

LLVM_BIN="${DINOFORGE_LLVM_BIN:-/opt/homebrew/opt/llvm@21/bin}"
if [[ ! -x "${LLVM_BIN}/clang" ]]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
fi
CLANG_BIN="${LLVM_BIN}/clang"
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
    mkdir -p "${out}/bin"

    local clang_res_inc
    clang_res_inc="$("${CLANG_BIN}" -print-resource-dir)/include"

    local cc_common=(
        "${CLANG_BIN}"
        "--target=${arch}-unknown-linux-musl"
        "--ld-path=${LD_LLD_BIN}"
        "-O2" "-fPIC" ${arch_flags} "-Wall" "-Wextra" "-Werror"
        "-U__linux__" "-U__linux" "-Ulinux" "-D__dinoforge__" "-D__DINOFORGE_OS__"
        "-nostdinc" "-isystem" "${inc}" "-isystem" "${clang_res_inc}" "-I${inc}/nspr" "-I${inc}/nss"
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

    echo "[nspr-nss-tests:${arch}] Compiling nss_tls13_test..."
    "${cc_common[@]}" -c "${TESTS_SRC}/nss_tls13_test.c" -o "${out}/nss_tls13_test.o"
    "${cc_common[@]}" "${exe_ldflags[@]}" \
        "${lib}/crti.o" "${lib}/Scrt1.o" "${out}/nss_tls13_test.o" \
        "-L${lib}" -lssl3 -lnss3 -lnssutil3 -lplc4 -lplds4 -lnspr4 \
        "${lib}/libc.so" "${lib}/ld-dino.so" "${lib}/libclang_rt.builtins.a" "${lib}/crtn.o" \
        -o "${out}/bin/nss_tls13_test"

    "${READELF_BIN}" -l -d "${out}/bin/nss_tls13_test" | grep -E "INTERP|Requesting|NEEDED|RELR|GNU_HASH|RELRO"

    local rootfs="${REPO_ROOT}/target/forge/qemu-${arch}/rootfs"
    if [[ -d "${rootfs}" ]]; then
        mkdir -p "${rootfs}/bin" "${rootfs}/lib" "${rootfs}/etc/ssl/certs"
        cp "${out}/bin/nss_tls13_test" "${rootfs}/bin/nss_tls13_test"
        for so in \
            ld-dino.so libc.so \
            libnspr4.so libplc4.so libplds4.so \
            libsqlite3.so libnssutil3.so libfreebl3.so libsoftokn3.so \
            libnss3.so libsmime3.so libssl3.so libnssckbi.so; do
            cp "${lib}/${so}" "${rootfs}/lib/${so}"
        done
        cp "${SYSROOT_BASE}/etc/ssl/certs/ca-certificates.crt" "${rootfs}/etc/ssl/certs/ca-certificates.crt"
        echo "[nspr-nss-tests:${arch}] Staged nss_tls13_test + NSPR/NSS .so + CA bundle into ${rootfs}"
    fi
}

ARCH_ARG="${1:-all}"
case "${ARCH_ARG}" in
    aarch64|x86_64) build_arch "${ARCH_ARG}" ;;
    all) build_arch aarch64; build_arch x86_64 ;;
    *) echo "Usage: $0 [aarch64|x86_64|all]" >&2; exit 1 ;;
esac
