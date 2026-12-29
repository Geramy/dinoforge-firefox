# DinoForgeOS NSPR & NSS Port (`ports/firefox/nspr-nss`)

Cross-compiled upstream Mozilla **NSPR** (`nsprpub/`) and **NSS 3.101.4** (`security/nss/`, TLS 1.3) for `aarch64-unknown-dinoforge` and `x86_64-unknown-dinoforge`, targeting the `musl` v1.2.5 + `/lib/ld-dino.so` + LLVM `compiler-rt` sysroot.

## Architecture

- **NSPR (`nsprpub`)**:
  - `overlay/nsprpub/pr/include/md/_dinoforge.cfg` & `_dinoforge.h`: 64-bit little-endian definitions, compiler atomic builtins (`__sync_*`), `dlopen`/`dlsym`/`dladdr` via `/lib/ld-dino.so`, `poll()`/`select()`, 64-bit `off_t`, and `_PR_PTHREADS`.
  - `overlay/nsprpub/pr/src/md/unix/dinoforge.c`:
    - `_MD_DINOFORGE_GetRandom`: directly invokes `DF_SYS_GETRANDOM` (`syscall 121`, kernel ChaCha20 + hardware CSPRNG) with `/dev/urandom` fallback.
    - `_MD_DINOFORGE_DnsLookup`: resolves numeric IPv4 literals, `localhost`, and live RFC 1035 DNS hostnames via `DF_SYS_NET_DNS` (`syscall 91`).
  - Non-blocking `connect()` handling (`EAGAIN` -> `pt_Continue` / `PR_IN_PROGRESS_ERROR`) in `ptio.c` and `unix_errors.c`.

- **NSS (`security/nss`)**:
  - `overlay/security/nss/coreconf/DinoForge.mk`: cross-compilation rules with `-nostdlib -shared`, `DT_RELR`, `GNU_HASH`, `RELRO`, `-z,now`, `-z,noexecstack`, `-z,defs`, `-ftls-model=initial-exec`, and vendored `zlib` + `sqlite3`.
  - `freebl` (`libfreebl3.so`): uses `SEED_ONLY_DEV_URANDOM` + `getentropy()` (`DF_SYS_GETRANDOM`) in `unix_urandom.c` (zero fake crypto), with safe `getauxval(AT_HWCAP)` / CPUID feature detection in `blinit.c`.
  - `softoken` (`libsoftokn3.so` + `libsqlite3.so`), `nssutil3` (`libnssutil3.so`), `nss3` (`libnss3.so`), `smime3` (`libsmime3.so`), `ssl3` (`libssl3.so`, TLS 1.3), and Mozilla built-in roots (`libnssckbi.so`).
  - Mozilla Root CA PEM bundle staged at `runtime/sdk/sysroot/etc/ssl/certs/ca-certificates.crt` (`/etc/ssl/certs/ca-certificates.crt` in DinoFS).

## Build & Test

```bash
# 1. Cross-compile NSPR + NSS + CA bundle into runtime/sdk/sysroot/{aarch64,x86_64}
./ports/firefox/nspr-nss/scripts/build-nspr-nss.sh all

# 2. Build dynamic TLS 1.3 HTTPS client test binary (/bin/nss_tls13_test)
./ports/firefox/nspr-nss/scripts/build-tests.sh all
```
