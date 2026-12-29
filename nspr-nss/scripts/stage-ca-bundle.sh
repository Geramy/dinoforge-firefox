#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"
SYSROOT_BASE="${REPO_ROOT}/runtime/sdk/sysroot"
OUT_CRT="${SYSROOT_BASE}/etc/ssl/certs/ca-certificates.crt"

# Real Mozilla Root CA bundle sources (prefer Homebrew ca-certificates, fallback to NSS certdata.txt)
HOMEBREW_CACERT="/opt/homebrew/opt/ca-certificates/share/ca-certificates/cacert.pem"
MC_CERTDATA="${DINOFORGE_UPSTREAM:-${HOME}/src}/mozilla-central/security/nss/lib/ckfw/builtins/certdata.txt"

mkdir -p "$(dirname "${OUT_CRT}")"

DINO_ROOT_CA="${REPO_ROOT}/config/certs/dinoforge-root-ca.crt"

if [[ -f "${HOMEBREW_CACERT}" ]]; then
    cp "${HOMEBREW_CACERT}" "${OUT_CRT}"
elif [[ -f "/etc/ssl/cert.pem" ]]; then
    cp "/etc/ssl/cert.pem" "${OUT_CRT}"
elif [[ -f "${MC_CERTDATA}" ]]; then
    echo "ERROR: No pre-extracted PEM bundle found; convert ${MC_CERTDATA} or install ca-certificates." >&2
    exit 1
else
    echo "ERROR: Could not locate Mozilla root CA PEM bundle." >&2
    exit 1
fi

if [[ -f "${DINO_ROOT_CA}" ]]; then
    {
        printf '\n# DinoForgeOS Root CA\n'
        cat "${DINO_ROOT_CA}"
    } >> "${OUT_CRT}"
else
    echo "ERROR: Missing DinoForgeOS public Root CA at ${DINO_ROOT_CA}" >&2
    exit 1
fi

chmod 0644 "${OUT_CRT}"
CERT_COUNT="$(grep -c "BEGIN CERTIFICATE" "${OUT_CRT}" || true)"
if [[ "${CERT_COUNT}" -lt 50 ]]; then
    echo "ERROR: ${OUT_CRT} only contains ${CERT_COUNT} certificates; refusing invalid bundle." >&2
    exit 1
fi

# Also mirror into per-arch sysroot etc/ssl/certs/ for cross-build convenience
for arch in aarch64 x86_64; do
    if [[ -d "${SYSROOT_BASE}/${arch}" ]]; then
        mkdir -p "${SYSROOT_BASE}/${arch}/etc/ssl/certs"
        cp "${OUT_CRT}" "${SYSROOT_BASE}/${arch}/etc/ssl/certs/ca-certificates.crt"
        chmod 0644 "${SYSROOT_BASE}/${arch}/etc/ssl/certs/ca-certificates.crt"
    fi
done

echo "[ca-bundle] Staged ${OUT_CRT} (${CERT_COUNT} real root CA certificates, $(wc -c < "${OUT_CRT}" | tr -d ' ') bytes)"
