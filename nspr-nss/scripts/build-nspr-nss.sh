#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${PORT_DIR}/../../.." && pwd)"
OVERLAY_DIR="${PORT_DIR}/overlay"
PATCH_FILE="${REPO_ROOT}/ports/firefox/patches/0005-nspr-nss-dinoforge.patch"

UPSTREAM_MC="${DINOFORGE_UPSTREAM:-${HOME}/src}/mozilla-central"
SYSROOT_BASE="${REPO_ROOT}/runtime/sdk/sysroot"
WORK_BASE="${REPO_ROOT}/target/nspr-nss-work"

LLVM_BIN="${DINOFORGE_LLVM_BIN:-/opt/homebrew/opt/llvm@21/bin}"
if [[ ! -x "${LLVM_BIN}/clang" ]]; then
    LLVM_BIN="/opt/homebrew/opt/llvm/bin"
fi
CLANG_BIN="${LLVM_BIN}/clang"
CLANGXX_BIN="${LLVM_BIN}/clang++"
AR_BIN="${LLVM_BIN}/llvm-ar"
RANLIB_BIN="${LLVM_BIN}/llvm-ranlib"
READELF_BIN="${LLVM_BIN}/llvm-readelf"
LD_LLD_BIN="${DINOFORGE_LD_LLD:-/opt/homebrew/bin/ld.lld}"
if [[ ! -x "${LD_LLD_BIN}" && -x "${LLVM_BIN}/ld.lld" ]]; then
    LD_LLD_BIN="${LLVM_BIN}/ld.lld"
fi

if [[ ! -d "${UPSTREAM_MC}/nsprpub" || ! -d "${UPSTREAM_MC}/security/nss" ]]; then
    echo "ERROR: Upstream mozilla-central not found at ${UPSTREAM_MC}" >&2
    echo "Set DINOFORGE_UPSTREAM or clone mozilla-central to \$HOME/src/mozilla-central" >&2
    exit 1
fi

NCPU="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"

build_arch() {
    local arch="$1"
    local sysroot="${SYSROOT_BASE}/${arch}"
    local inc="${sysroot}/include"
    local lib="${sysroot}/lib"
    local target_triple="${arch}-unknown-dinoforge"
    local arch_flags=""
    case "${arch}" in
        aarch64)
            arch_flags="-march=armv8-a -ftls-model=initial-exec"
            ;;
        x86_64)
            arch_flags="-march=x86-64-v2 -ftls-model=initial-exec"
            ;;
        *)
            echo "ERROR: Unsupported architecture '${arch}'" >&2
            exit 1
            ;;
    esac

    if [[ ! -f "${lib}/libc.so" || ! -f "${lib}/ld-dino.so" ]]; then
        echo "ERROR: Sysroot at ${sysroot} missing libc.so or ld-dino.so" >&2
        exit 1
    fi

    local work_dir="${WORK_BASE}/${arch}"
    local nspr_src="${work_dir}/nsprpub"
    local nspr_bld="${work_dir}/nspr-build"
    local nspr_dist="${work_dir}/nspr-dist"
    local nss_src="${work_dir}/security/nss"
    local nss_dist="${work_dir}/security/dist"

    echo "[nspr-nss:${arch}] Preparing isolated workspace at ${work_dir}..."
    rm -rf "${work_dir}"
    mkdir -p "${work_dir}/security" "${nspr_bld}" "${nspr_dist}" "${nss_dist}"
    cp -R "${UPSTREAM_MC}/nsprpub" "${work_dir}/nsprpub"
    cp -R "${UPSTREAM_MC}/security/nss" "${work_dir}/security/nss"

    # Apply DinoForgeOS patch and overlay onto isolated workspace
    patch -N -d "${work_dir}" -p1 -s < "${PATCH_FILE}"
    cp -R "${OVERLAY_DIR}/." "${work_dir}/"

    local clang_res_inc
    clang_res_inc="$("${CLANG_BIN}" -print-resource-dir)/include"

    # Host Clang 21 uses the musl ELF driver (--target=<arch>-unknown-linux-musl) while
    # undefining __linux__ so all platform code selects DinoForgeOS (__dinoforge__ / DINOFORGE).
    local cc_cmd="${CLANG_BIN} --target=${arch}-unknown-linux-musl --ld-path=${LD_LLD_BIN}"
    local cxx_cmd="${CLANGXX_BIN} --target=${arch}-unknown-linux-musl --ld-path=${LD_LLD_BIN}"
    local common_cflags="-O2 -fPIC ${arch_flags} -U__linux__ -U__linux -Ulinux -D__dinoforge__ -D__DINOFORGE_OS__ -nostdinc -isystem ${inc} -isystem ${clang_res_inc} -Wno-unused-command-line-argument"
    local runtime_libs="${lib}/libc.so ${lib}/ld-dino.so ${lib}/libclang_rt.builtins.a"
    local conf_ldflags="-L${lib} -nostdlib -pie -Wl,--dynamic-linker=/lib/ld-dino.so -Wl,--hash-style=gnu -Wl,--pack-dyn-relocs=relr ${lib}/crti.o ${lib}/Scrt1.o ${runtime_libs} ${lib}/crtn.o"
    local dso_ldopts="-nostdlib -shared ${arch_flags} -Wl,-soname,\$(notdir \$@) -Wl,--hash-style=gnu -Wl,--pack-dyn-relocs=relr -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,-z,max-page-size=4096 -Wl,-rpath,/lib -Wl,-z,defs"

    echo "[nspr:${arch}] Configuring upstream nsprpub..."
    (
        cd "${nspr_bld}"
        CC="${cc_cmd}" \
        CXX="${cxx_cmd}" \
        AR="${AR_BIN}" \
        RANLIB="${RANLIB_BIN}" \
        HOST_CC="cc" \
        HOST_CFLAGS="-O2" \
        HOST_LDFLAGS="" \
        CFLAGS="${common_cflags}" \
        CXXFLAGS="${common_cflags}" \
        LDFLAGS="${conf_ldflags}" \
        "${nspr_src}/configure" \
            --target="${target_triple}" \
            --enable-64bit \
            --enable-optimize \
            --disable-debug \
            --with-pthreads \
            --prefix=/usr \
            --includedir="${inc}/nspr" \
            --libdir="${lib}" \
            --with-dist-prefix="${nspr_dist}" \
            --with-dist-includedir="${nspr_dist}/include"
    )

    echo "[nspr:${arch}] Building libnspr4.so, libplc4.so, libplds4.so..."
    make -C "${nspr_bld}/config" -j"${NCPU}" \
        HOST_CC="cc" HOST_CFLAGS="-O2" LDFLAGS=""
    make -C "${nspr_bld}" -j"${NCPU}" \
        HOST_CC="cc" \
        HOST_CFLAGS="-O2" \
        LDFLAGS="" \
        RESOLVE_LINK_SYMBOLS=1 \
        OS_LIBS="${runtime_libs}" \
        DSO_LDOPTS="${dso_ldopts}" \
        export

    echo "[nspr:${arch}] Installing NSPR headers & shared libraries into ${sysroot}..."
    mkdir -p "${inc}/nspr" "${lib}"
    rm -rf "${inc}/nspr/"*
    cp -RL "${nspr_dist}/include/"* "${inc}/nspr/"
    for so in libnspr4.so libplc4.so libplds4.so; do
        cp -L "${nspr_dist}/lib/${so}" "${lib}/${so}"
        chmod 0755 "${lib}/${so}"
    done
    # Also copy into nss_dist/lib so NSS finds them cleanly
    mkdir -p "${nss_dist}/lib" "${nss_dist}/public/nss" "${nss_dist}/private/nss"
    for so in libnspr4.so libplc4.so libplds4.so; do
        cp -L "${lib}/${so}" "${nss_dist}/lib/${so}"
    done

    echo "[nss:${arch}] Building host nsinstall + cross-compiling NSS 3.x (TLS 1.3)..."
    local nss_common_vars=(
        "OS_TARGET=DinoForge"
        "OS_TEST=${arch}"
        "BUILD_OPT=1"
        "USE_64=1"
        "NSDISTMODE=copy"
        "NSS_DISABLE_GTESTS=1"
        "NSS_DISABLE_DBM=1"
        "NSS_ENABLE_WERROR=0"
        "DINOFORGE_SYSROOT_LIB=${lib}"
        "DINOFORGE_SYSROOT_INC=${inc}"
        "DINOFORGE_CLANG_INC=${clang_res_inc}"
        "NSPR_INCLUDE_DIR=${inc}/nspr"
        "NSPR_LIB_DIR=${lib}"
    )
    local nss_make_vars=(
        "${nss_common_vars[@]}"
        "CC=${cc_cmd}"
        "CCC=${cxx_cmd}"
        "AR=${AR_BIN} cr \$@"
        "RANLIB=${RANLIB_BIN}"
        "LD=${LD_LLD_BIN}"
    )

    make -C "${nss_src}/coreconf/nsinstall" "${nss_common_vars[@]}" CC=cc CCC=c++ LD=cc AR="ar cr \$@" RANLIB=ranlib NATIVE_CC=cc NATIVE_FLAGS="-O2" NATIVE_LDFLAGS="" program
    make -C "${nss_src}" "${nss_make_vars[@]}" export
    local nss_jobs="${NCPU}"
    if [[ "${nss_jobs}" -gt 4 ]]; then
        nss_jobs=4
    fi
    make -C "${nss_src}/lib" "${nss_make_vars[@]}" -j"${nss_jobs}" libs

    local nss_obj_dir
    nss_obj_dir="$(echo "${nss_dist}"/DinoForge_*/lib)"
    if [[ ! -d "${nss_obj_dir}" ]]; then
        echo "ERROR: Could not find NSS output lib dir under ${nss_dist}" >&2
        exit 1
    fi

    echo "[nss:${arch}] Installing NSS headers & shared libraries into ${sysroot}..."
    mkdir -p "${inc}/nss"
    rm -rf "${inc}/nss/"*
    if [[ -d "${nss_dist}/public/nss" ]]; then
        cp -RL "${nss_dist}/public/nss/"* "${inc}/nss/"
    fi

    local nss_libs=(
        libsqlite3.so
        libnssutil3.so
        libfreebl3.so
        libsoftokn3.so
        libnss3.so
        libsmime3.so
        libssl3.so
        libnssckbi.so
    )
    for so in "${nss_libs[@]}"; do
        if [[ -f "${nss_obj_dir}/${so}" ]]; then
            cp -L "${nss_obj_dir}/${so}" "${lib}/${so}"
            chmod 0755 "${lib}/${so}"
        else
            echo "ERROR: Expected NSS shared library not built: ${nss_obj_dir}/${so}" >&2
            exit 1
        fi
    done

    "${SCRIPT_DIR}/restage-headers.sh" "${arch}"

    echo "[nspr-nss:${arch}] Verifying ELF hardening (RELR, GNU_HASH, RELRO, NEEDED)..."
    for so in libnspr4.so libplc4.so libplds4.so "${nss_libs[@]}"; do
        echo "  -> ${so} ($(ls -lh "${lib}/${so}" | awk '{print $5}'))"
        "${READELF_BIN}" -l -d "${lib}/${so}" | grep -E "NEEDED|SONAME|RELR|GNU_HASH|RELRO" | sed 's/^/     /'
    done
}

# Stage Mozilla CA bundle first
"${SCRIPT_DIR}/stage-ca-bundle.sh"

ARCH_ARG="${1:-all}"
case "${ARCH_ARG}" in
    aarch64|x86_64)
        build_arch "${ARCH_ARG}"
        ;;
    all)
        build_arch aarch64
        build_arch x86_64
        ;;
    *)
        echo "Usage: $0 [aarch64|x86_64|all]" >&2
        exit 1
        ;;
esac
