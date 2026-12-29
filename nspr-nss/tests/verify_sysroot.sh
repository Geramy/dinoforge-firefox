#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"
SYSROOT_ROOT="${REPO_ROOT}/runtime/sdk/sysroot"

READELF="$(command -v llvm-readelf || echo /opt/homebrew/opt/llvm@21/bin/llvm-readelf)"
if [[ ! -x "${READELF}" ]]; then
    echo "ERROR: llvm-readelf not found" >&2
    exit 1
fi

DSOS=(
    libnspr4.so
    libplc4.so
    libplds4.so
    libsqlite3.so
    libnssutil3.so
    libfreebl3.so
    libsoftokn3.so
    libnss3.so
    libsmime3.so
    libssl3.so
    libnssckbi.so
)

NSPR_HEADERS=(
    prinit.h
    prio.h
    prnetdb.h
    prthread.h
    prcpucfg.h
    md/_dinoforge.cfg
)

NSS_HEADERS=(
    nss.h
    ssl.h
    sslt.h
    cert.h
    pk11pub.h
    secerr.h
)

for arch in aarch64 x86_64; do
    prefix="${SYSROOT_ROOT}/${arch}"
    echo "[verify] Checking ${arch} sysroot at ${prefix}..."

    if [[ "${arch}" == "aarch64" ]]; then
        expected_machine="AArch64"
    else
        expected_machine="Advanced Micro Devices X86-64"
    fi

    if find "${prefix}/include/nspr" "${prefix}/include/nss" -type l | grep -q .; then
        echo "ERROR: non-dereferenced symlinks found under ${prefix}/include" >&2
        exit 1
    fi
    for hdr in "${NSPR_HEADERS[@]}"; do
        [[ -f "${prefix}/include/nspr/${hdr}" ]] || {
            echo "ERROR: missing ${prefix}/include/nspr/${hdr}" >&2
            exit 1
        }
    done
    for hdr in "${NSS_HEADERS[@]}"; do
        [[ -f "${prefix}/include/nss/${hdr}" ]] || {
            echo "ERROR: missing ${prefix}/include/nss/${hdr}" >&2
            exit 1
        }
    done

    for dso in "${DSOS[@]}"; do
        path="${prefix}/lib/${dso}"
        [[ -f "${path}" ]] || {
            echo "ERROR: missing ${path}" >&2
            exit 1
        }
        hdr_out="$("${READELF}" -h -d -l "${path}")"
        echo "${hdr_out}" | grep -q "Machine:.*${expected_machine}" || {
            echo "ERROR: ${path} wrong ELF Machine (expected ${expected_machine})" >&2
            exit 1
        }
        echo "${hdr_out}" | grep -q "SONAME.*\[${dso}\]" || {
            echo "ERROR: ${path} missing SONAME [${dso}]" >&2
            exit 1
        }
        echo "${hdr_out}" | grep -q "GNU_RELRO" || {
            echo "ERROR: ${path} missing GNU_RELRO" >&2
            exit 1
        }
        echo "${hdr_out}" | grep -q "(GNU_HASH)" || {
            echo "ERROR: ${path} missing GNU_HASH" >&2
            exit 1
        }
        echo "${hdr_out}" | grep -q "(RELR)" || {
            echo "ERROR: ${path} missing DT_RELR" >&2
            exit 1
        }
    done

    ca_arch="${prefix}/etc/ssl/certs/ca-certificates.crt"
    [[ -f "${ca_arch}" ]] || {
        echo "ERROR: missing ${ca_arch}" >&2
        exit 1
    }
    for pc in nspr.pc nss.pc; do
        [[ -f "${prefix}/lib/pkgconfig/${pc}" ]] || {
            echo "ERROR: missing ${prefix}/lib/pkgconfig/${pc}" >&2
            exit 1
        }
    done
    if command -v pkg-config >/dev/null 2>&1; then
        PKG_CONFIG_LIBDIR="${prefix}/lib/pkgconfig" pkg-config --exists --print-errors "nspr >= 4.35" "nss >= 3.100"
    fi
    echo "[verify] ${arch}: 11 DSOs (RELR + GNU_HASH + GNU_RELRO + SONAME) + headers + pkgconfig + CA bundle OK"
done

CA_GLOBAL="${SYSROOT_ROOT}/etc/ssl/certs/ca-certificates.crt"
[[ -f "${CA_GLOBAL}" ]] || {
    echo "ERROR: missing ${CA_GLOBAL}" >&2
    exit 1
}
CA_COUNT="$(grep -c "BEGIN CERTIFICATE" "${CA_GLOBAL}")"
if [[ "${CA_COUNT}" -lt 50 ]]; then
    echo "ERROR: CA bundle has too few certificates (${CA_COUNT})" >&2
    exit 1
fi
if ! openssl crl2pkcs7 -nocrl -certfile "${CA_GLOBAL}" | openssl pkcs7 -print_certs -noout | grep -q "CN=DinoForgeOS Root CA"; then
    echo "ERROR: ${CA_GLOBAL} missing CN=DinoForgeOS Root CA" >&2
    exit 1
fi
echo "[verify] Root CA bundle ${CA_GLOBAL}: ${CA_COUNT} certificates (incl. DinoForgeOS Root CA) OK"

CERTS_DIR="${REPO_ROOT}/config/certs"
for crt in \
    dinoforge-root-ca.crt \
    dinoforge-tier0-kernel-ca.crt \
    dinoforge-tier1-driver-ca.crt \
    dinoforge-tier2-system-ca.crt \
    dinoforge-tier3-pkg-ca.crt \
    dinoforge-tier4-tls-ca.crt; do
    [[ -f "${CERTS_DIR}/${crt}" ]] || {
        echo "ERROR: missing public PKI cert ${CERTS_DIR}/${crt}" >&2
        exit 1
    }
done
if grep -rn "PRIVATE KEY" "${CERTS_DIR}"; then
    echo "ERROR: private key material found in ${CERTS_DIR}" >&2
    exit 1
fi
if [[ -f "${CERTS_DIR}/policies.json" ]]; then
    python3 -m json.tool "${CERTS_DIR}/policies.json" >/dev/null
fi
echo "[verify] Public 5-tier PKI certs + policies.json OK (zero private keys)"

if grep -rnE '/[U]sers/|/[h]ome/[^/]+/' \
    "${REPO_ROOT}/ports/firefox/nspr-nss" \
    "${REPO_ROOT}/ports/firefox/patches/0005-nspr-nss-dinoforge.patch"; then
    echo "ERROR: hardcoded personal user path found in committed port files" >&2
    exit 1
fi
echo "[verify] Zero hardcoded user paths in port files OK"
