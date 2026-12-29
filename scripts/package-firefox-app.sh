#!/usr/bin/env bash
# package-firefox-app.sh — Stage /apps/firefox + runtime libs + SSL CA bundle into ports/firefox/out/<arch>/.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PORT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="$(cd "${PORT_ROOT}/../.." && pwd)"

ARCH="${1:-}"
if [[ "${ARCH}" == "--arch" ]]; then
  ARCH="${2:?missing arch}"
fi

if [[ "${ARCH}" != "aarch64" && "${ARCH}" != "x86_64" ]]; then
  echo "Usage: $0 <aarch64|x86_64>" >&2
  exit 1
fi

OBJ_DIR="${REPO_ROOT}/target/firefox-obj-${ARCH}"
DIST_PKG="${OBJ_DIR}/dist/firefox"
SYSROOT="${REPO_ROOT}/runtime/sdk/sysroot/${ARCH}"
OUT_ROOT="${PORT_ROOT}/out/${ARCH}"
APP_DIR="${OUT_ROOT}/apps/firefox"
LIB_DIR="${OUT_ROOT}/lib"
SSL_DIR="${OUT_ROOT}/etc/ssl/certs"
FONT_SRC="${REPO_ROOT}/target/firefox-src/toolkit/components/pdfjs/content/web/standard_fonts"
MONO_FONT="${REPO_ROOT}/target/firefox-src/layout/reftests/fonts/DejaVuSansMono.otf"

if [[ ! -f "${DIST_PKG}/firefox" || ! -f "${DIST_PKG}/libxul.so" ]]; then
  echo "Missing packaged build in ${DIST_PKG}; run ./mach package first." >&2
  exit 1
fi

rm -rf "${OUT_ROOT}"
mkdir -p "${APP_DIR}/browser/fonts" "${APP_DIR}/browser/defaults/preferences" "${APP_DIR}/fonts" "${OUT_ROOT}/usr/share/fonts" "${LIB_DIR}" "${SSL_DIR}"

# 1. Core Firefox executable (already stripped with .dinoforge.app section) & packed omnijar
cp -f "${DIST_PKG}/firefox" "${APP_DIR}/firefox"
chmod 755 "${APP_DIR}/firefox"
for f in application.ini platform.ini dependentlibs.list omni.ja \
         libxul.so libgkcodecs.so liblgpllibs.so libmozsqlite3.so \
         libipcclientcerts.so libmozavcodec.so libmozavutil.so; do
  if [[ -f "${DIST_PKG}/${f}" ]]; then
    cp -f "${DIST_PKG}/${f}" "${APP_DIR}/${f}"
  fi
done
cp -f "${DIST_PKG}/browser/omni.ja" "${APP_DIR}/browser/omni.ja"
if [[ -d "${DIST_PKG}/gmp-clearkey" ]]; then
  cp -Rf "${DIST_PKG}/gmp-clearkey" "${APP_DIR}/"
fi

# 2. App manifest & bundled open-source Liberation Sans fonts
cp -f "${PORT_ROOT}/app/manifest.toml" "${APP_DIR}/manifest.toml"
if [[ -d "${FONT_SRC}" ]]; then
  cp -f "${FONT_SRC}"/LiberationSans-*.ttf "${APP_DIR}/fonts/"
  cp -f "${FONT_SRC}"/LiberationSans-*.ttf "${APP_DIR}/browser/fonts/"
fi
if [[ -f "${MONO_FONT}" ]]; then
  cp -f "${MONO_FONT}" "${APP_DIR}/fonts/"
  cp -f "${MONO_FONT}" "${APP_DIR}/browser/fonts/"
  cp -f "${MONO_FONT}" "${OUT_ROOT}/usr/share/fonts/"
fi

cat > "${APP_DIR}/browser/defaults/preferences/zzz-dinoforge.js" <<'EOF'
// DinoForgeOS Firefox runtime defaults (loaded after browser/omni.ja!/defaults/preferences/firefox.js)
pref("gfx.webrender.all", true);
pref("gfx.webrender.enabled", true);
pref("layers.acceleration.force-enabled", true);
pref("browser.shell.checkDefaultBrowser", false);
pref("browser.startup.page", 1);
pref("browser.startup.homepage", "https://example.com");
pref("browser.startup.homepage_override.mstone", "ignore");
pref("startup.homepage_override_url", "");
pref("startup.homepage_welcome_url", "");
pref("browser.aboutwelcome.enabled", false);
pref("datareporting.policy.firstRunURL", "");
pref("datareporting.policy.dataSubmissionPolicyBypassNotification", true);
pref("datareporting.healthreport.uploadEnabled", false);
pref("app.normandy.enabled", false);
pref("app.update.enabled", false);
pref("app.update.auto", false);
pref("network.captive-portal-service.enabled", false);
pref("network.connectivity-service.enabled", false);
pref("network.trr.mode", 0);
pref("browser.tabs.remote.autostart", true);
pref("browser.tabs.remote.autostart.2", true);
pref("fission.autostart", false);
pref("dom.ipc.processPrelaunch.enabled", false);
pref("network.process.enabled", false);
pref("media.rdd-process.enabled", false);
pref("layers.gpu-process.enabled", false);
pref("extensions.webextensions.remote", false);
pref("dom.ipc.processCount", 1);
pref("security.sandbox.content.level", 4);
pref("javascript.options.content_process_write_protect_code", true);
pref("gfx.e10s.font-list.shared", false);
pref("font.name.monospace.x-western", "DejaVu Sans Mono");
pref("font.name.monospace.x-unicode", "DejaVu Sans Mono");
pref("font.name-list.monospace.x-western", "DejaVu Sans Mono");
pref("font.name-list.monospace.x-unicode", "DejaVu Sans Mono");
pref("layout.css.stylo-threads", 1);
pref("toolkit.telemetry.enabled", false);
pref("dom.max_script_run_time", 0);
pref("dom.max_ext_content_script_run_time", 0);
pref("network.http.http3.enabled", false);
pref("network.dns.disableIPv6", true);
pref("network.http.speculative-parallel-limit", 0);
pref("network.prefetch-next", false);
pref("network.dns.disablePrefetch", true);
EOF

# 3. Runtime dynamic linker, musl, libc++, libunwind, NSPR, NSS
for lib in ld-dino.so libc.so libc++.so.1 libc++abi.so.1 libunwind.so.1 \
           libnspr4.so libplc4.so libplds4.so \
           libnss3.so libnssutil3.so libnssckbi.so libfreebl3.so \
           libsoftokn3.so libsmime3.so libssl3.so libsqlite3.so; do
  if [[ -e "${SYSROOT}/lib/${lib}" ]]; then
    cp -Lf "${SYSROOT}/lib/${lib}" "${LIB_DIR}/${lib}"
    chmod 755 "${LIB_DIR}/${lib}"
  fi
done
# Also stage libnspr4.so & libnss3.so copies into /apps/firefox for direct lookup
cp -Lf "${SYSROOT}/lib/libnspr4.so" "${APP_DIR}/libnspr4.so"
cp -Lf "${SYSROOT}/lib/libnss3.so" "${APP_DIR}/libnss3.so"

# 4. SSL CA certificate bundle
cp -f "${REPO_ROOT}/runtime/sdk/sysroot/etc/ssl/certs/ca-certificates.crt" "${SSL_DIR}/ca-certificates.crt"

# 5. Summary & ELF metadata verification
echo "[package-firefox-app] Packaged ${ARCH} into ${OUT_ROOT} (total files: $(find "${OUT_ROOT}" -type f | wc -l | tr -d ' '))"
ls -lh "${APP_DIR}/firefox" "${APP_DIR}/libxul.so" "${APP_DIR}/omni.ja" "${APP_DIR}/browser/omni.ja" "${LIB_DIR}/libnspr4.so" "${LIB_DIR}/libnss3.so"