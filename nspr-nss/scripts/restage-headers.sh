#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"
WORK_BASE="${WORK_BASE:-${REPO_ROOT}/target/nspr-nss-work}"
SYSROOT_ROOT="${REPO_ROOT}/runtime/sdk/sysroot"

restage_arch() {
    local arch="$1"
    local work="${WORK_BASE}/${arch}"
    local sysroot="${SYSROOT_ROOT}/${arch}"
    local inc="${sysroot}/include"
    local pkgdir="${sysroot}/lib/pkgconfig"

    local nspr_inc="${work}/nspr-dist/include"
    local nss_inc="${work}/security/dist/public/nss"

    if [[ ! -d "${nspr_inc}" ]]; then
        echo "ERROR: missing NSPR staged headers at ${nspr_inc}; run build-nspr-nss.sh ${arch}" >&2
        exit 1
    fi
    if [[ ! -d "${nss_inc}" ]]; then
        echo "ERROR: missing NSS staged headers at ${nss_inc}; run build-nspr-nss.sh ${arch}" >&2
        exit 1
    fi

    mkdir -p "${inc}/nspr" "${inc}/nss" "${pkgdir}"
    rm -rf "${inc}/nspr/"* "${inc}/nss/"*
    cp -RL "${nspr_inc}/"* "${inc}/nspr/"
    cp -RL "${nss_inc}/"* "${inc}/nss/"

    local nspr_ver="4.35.0"
    if [[ -f "${work}/nspr-build/config/nspr.pc" ]]; then
        local parsed_nspr
        parsed_nspr="$(sed -n 's/^Version:[[:space:]]*//p' "${work}/nspr-build/config/nspr.pc" | head -n1)"
        [[ -n "${parsed_nspr}" ]] && nspr_ver="${parsed_nspr}"
    fi

    local nss_ver="3.101.4"
    if [[ -f "${nss_inc}/nss.h" ]]; then
        local parsed_nss
        parsed_nss="$(sed -n 's/^#define[[:space:]]*NSS_VERSION[[:space:]]*"\([^"]*\)".*/\1/p' "${nss_inc}/nss.h" | head -n1)"
        [[ -n "${parsed_nss}" ]] && nss_ver="${parsed_nss}"
    fi

    cat > "${pkgdir}/nspr.pc" <<EOF
prefix=\${pcfiledir}/../..
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include/nspr

Name: NSPR
Description: The Netscape Portable Runtime
Version: ${nspr_ver}
Libs: -L\${libdir} -lplds4 -lplc4 -lnspr4
Cflags: -I\${includedir}
EOF

    cat > "${pkgdir}/nss.pc" <<EOF
prefix=\${pcfiledir}/../..
exec_prefix=\${prefix}
libdir=\${prefix}/lib
includedir=\${prefix}/include/nss

Name: NSS
Description: Network Security Services
Version: ${nss_ver}
Requires: nspr >= ${nspr_ver}
Libs: -L\${libdir} -lssl3 -lsmime3 -lnss3 -lnssutil3
Cflags: -I\${includedir}
EOF

    echo "[restage:${arch}] Restored ${inc}/nspr, ${inc}/nss, and ${pkgdir}/{nspr,nss}.pc (NSPR ${nspr_ver}, NSS ${nss_ver})"
}

ARCH_ARG="${1:-all}"
case "${ARCH_ARG}" in
    aarch64|x86_64)
        restage_arch "${ARCH_ARG}"
        ;;
    all)
        restage_arch aarch64
        restage_arch x86_64
        ;;
    *)
        echo "Usage: $0 [aarch64|x86_64|all]" >&2
        exit 1
        ;;
esac
