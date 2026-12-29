/*
 * Real Upstream NSPR + NSS TLS 1.3 HTTPS Client Verification for DinoForgeOS
 *
 * Exercises:
 *   1. Dynamic linking via /lib/ld-dino.so against libnspr4.so, libplc4.so,
 *      libplds4.so, libnss3.so, libssl3.so, libnssutil3.so, libsoftokn3.so,
 *      libfreebl3.so, and musl libc.so.
 *   2. Real CSPRNG entropy via freebl -> getentropy() / DF_SYS_GETRANDOM.
 *   3. Real X.509 root CA trust loading from /etc/ssl/certs/ca-certificates.crt.
 *   4. Live RFC 1035 DNS resolution (example.com) + TCP connect + TLS 1.3
 *      handshake + strict X.509 certificate chain & hostname verification.
 *   5. Verified HTTPS GET / response from https://example.com.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nspr.h"
#include "plbase64.h"
#include "prnetdb.h"
#include "nss.h"
#include "pk11pub.h"
#include "cert.h"
#include "certdb.h"
#include "ssl.h"
#include "sslproto.h"
#include "secerr.h"

static int load_ca_bundle_pem(const char *path, CERTCertificate **out_certs, int max_certs)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[nss_tls13_test] ERROR: failed to open CA bundle '%s'\n", path);
        return -1;
    }

    char line[512];
    char b64_buf[16384];
    size_t b64_len = 0;
    int in_cert = 0;
    int loaded = 0;

    CERTCertDBHandle *certdb = CERT_GetDefaultCertDB();
    if (!certdb) {
        fprintf(stderr, "[nss_tls13_test] ERROR: CERT_GetDefaultCertDB() returned NULL\n");
        fclose(f);
        return -1;
    }

    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "-----BEGIN CERTIFICATE-----", 27) == 0) {
            in_cert = 1;
            b64_len = 0;
            continue;
        }
        if (strncmp(line, "-----END CERTIFICATE-----", 25) == 0) {
            if (in_cert && b64_len > 0 && loaded < max_certs) {
                b64_buf[b64_len] = '\0';
                unsigned char der_buf[12288];
                char *decoded = PL_Base64Decode(b64_buf, (PRUint32)b64_len, (char *)der_buf);
                if (decoded) {
                    size_t pad = 0;
                    if (b64_len >= 1 && b64_buf[b64_len - 1] == '=') pad++;
                    if (b64_len >= 2 && b64_buf[b64_len - 2] == '=') pad++;
                    PRUint32 der_len = (PRUint32)((b64_len / 4) * 3 - pad);

                    if (der_len > 0 && der_len <= sizeof(der_buf)) {
                        SECItem der_item;
                        der_item.type = siDERCertBuffer;
                        der_item.data = der_buf;
                        der_item.len = der_len;
                        CERTCertificate *cert = CERT_NewTempCertificate(
                            certdb, &der_item, NULL, PR_FALSE, PR_TRUE);
                        if (cert) {
                            CERTCertTrust trust;
                            memset(&trust, 0, sizeof(trust));
                            trust.sslFlags = CERTDB_TRUSTED_CA | CERTDB_VALID_CA;
                            trust.emailFlags = CERTDB_TRUSTED_CA | CERTDB_VALID_CA;
                            trust.objectSigningFlags = CERTDB_TRUSTED_CA | CERTDB_VALID_CA;
                            if (CERT_ChangeCertTrust(certdb, cert, &trust) == SECSuccess) {
                                out_certs[loaded++] = cert;
                            } else {
                                CERT_DestroyCertificate(cert);
                            }
                        }
                    }
                }
            }
            in_cert = 0;
            b64_len = 0;
            continue;
        }
        if (in_cert) {
            size_t i;
            for (i = 0; line[i] != '\0'; i++) {
                char c = line[i];
                if (c != '\r' && c != '\n' && c != ' ' && c != '\t') {
                    if (b64_len + 1 < sizeof(b64_buf)) {
                        b64_buf[b64_len++] = c;
                    }
                }
            }
        }
    }

    fclose(f);
    return loaded;
}

static void free_ca_certs(CERTCertificate **certs, int count)
{
    for (int i = 0; i < count; i++) {
        if (certs[i]) {
            CERT_DestroyCertificate(certs[i]);
            certs[i] = NULL;
        }
    }
}

int main(int argc, char **argv)
{
    /* Note: kernel TaskSpawn (used by /init shell) may pass args starting at argv[0],
     * whereas TaskSpawnEx / posix_spawn passes program name in argv[0]. */
    int arg_off = 0;
    if (argc >= 1 && argv[0] &&
        (strchr(argv[0], '/') != NULL || strstr(argv[0], "nss_tls13_test") != NULL)) {
        arg_off = 1;
    }
    const char *host = (argc > arg_off && argv[arg_off] && argv[arg_off][0])
        ? argv[arg_off]
        : "example.com";
    const PRUint16 port = (argc > arg_off + 1 && argv[arg_off + 1] && argv[arg_off + 1][0])
        ? (PRUint16)atoi(argv[arg_off + 1])
        : 443;
    const char *ca_path = "/etc/ssl/certs/ca-certificates.crt";
    static CERTCertificate *ca_certs[512];
    int ca_count = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    printf("[nss_tls13_test] Initializing NSPR + NSS (target=https://%s:%u)...\n",
           host, (unsigned)port);
    PR_Init(PR_USER_THREAD, PR_PRIORITY_NORMAL, 0);
    printf("[nss_tls13_test] PR_Init OK; calling NSS_NoDB_Init...\n");

    if (NSS_NoDB_Init(NULL) != SECSuccess) {
        fprintf(stderr, "[nss_tls13_test] ERROR: NSS_NoDB_Init failed (err=%d)\n",
                (int)PR_GetError());
        PR_Cleanup();
        return 1;
    }
    printf("[nss_tls13_test] NSS_NoDB_Init OK\n");

    /* Exercise real CSPRNG via freebl -> getentropy() / DF_SYS_GETRANDOM */
    unsigned char rnd[32];
    if (PK11_GenerateRandom(rnd, sizeof(rnd)) != SECSuccess) {
        fprintf(stderr, "[nss_tls13_test] ERROR: PK11_GenerateRandom failed (err=%d)\n",
                (int)PR_GetError());
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }
    printf("[nss_tls13_test] CSPRNG OK (sample=%02x%02x%02x%02x...)\n",
           rnd[0], rnd[1], rnd[2], rnd[3]);

    /* Load real Mozilla Root CA Bundle from DinoFS */
    ca_count = load_ca_bundle_pem(ca_path, ca_certs, 512);
    if (ca_count < 50) {
        fprintf(stderr, "[nss_tls13_test] ERROR: expected >=50 trusted CAs from %s, got %d\n",
                ca_path, ca_count);
        free_ca_certs(ca_certs, ca_count > 0 ? ca_count : 0);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }
    printf("[nss_tls13_test] Loaded %d trusted X.509 root CAs from %s\n", ca_count, ca_path);

    /* Resolve hostname via NSPR -> DF_SYS_NET_DNS */
    PRAddrInfo *ai = PR_GetAddrInfoByName(host, PR_AF_INET, PR_AI_ADDRCONFIG);
    if (!ai) {
        fprintf(stderr, "[nss_tls13_test] ERROR: PR_GetAddrInfoByName(%s) failed (err=%d, oserr=%d)\n",
                host, (int)PR_GetError(), (int)PR_GetOSError());
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    PRNetAddr addr;
    void *iter = PR_EnumerateAddrInfo(NULL, ai, port, &addr);
    if (!iter) {
        fprintf(stderr, "[nss_tls13_test] ERROR: PR_EnumerateAddrInfo(%s) returned no addresses\n",
                host);
        PR_FreeAddrInfo(ai);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }
    char ip_str[64] = {0};
    PR_NetAddrToString(&addr, ip_str, sizeof(ip_str));
    printf("[nss_tls13_test] DNS %s -> %s:%u\n", host, ip_str, (unsigned)port);
    PR_FreeAddrInfo(ai);

    /* Open TCP socket and connect */
    PRFileDesc *tcp_fd = PR_OpenTCPSocket(PR_AF_INET);
    if (!tcp_fd) {
        fprintf(stderr, "[nss_tls13_test] ERROR: PR_OpenTCPSocket failed (err=%d)\n",
                (int)PR_GetError());
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    if (PR_Connect(tcp_fd, &addr, PR_SecondsToInterval(15)) != PR_SUCCESS) {
        fprintf(stderr, "[nss_tls13_test] ERROR: PR_Connect(%s:%u) failed (err=%d, oserr=%d)\n",
                ip_str, (unsigned)port, (int)PR_GetError(), (int)PR_GetOSError());
        PR_Close(tcp_fd);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }
    printf("[nss_tls13_test] TCP connected to %s:%u\n", ip_str, (unsigned)port);

    /* Import into NSS libssl3 with strict TLS 1.3 + X.509 cert & hostname verification */
    PRFileDesc *ssl_fd = SSL_ImportFD(NULL, tcp_fd);
    if (!ssl_fd) {
        fprintf(stderr, "[nss_tls13_test] ERROR: SSL_ImportFD failed (err=%d)\n",
                (int)PR_GetError());
        PR_Close(tcp_fd);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    SSLVersionRange vrange;
    vrange.min = SSL_LIBRARY_VERSION_TLS_1_2;
    vrange.max = SSL_LIBRARY_VERSION_TLS_1_3;
    if (SSL_VersionRangeSet(ssl_fd, &vrange) != SECSuccess) {
        fprintf(stderr, "[nss_tls13_test] ERROR: SSL_VersionRangeSet failed (err=%d)\n",
                (int)PR_GetError());
        PR_Close(ssl_fd);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    if (SSL_SetURL(ssl_fd, host) != SECSuccess) {
        fprintf(stderr, "[nss_tls13_test] ERROR: SSL_SetURL failed (err=%d)\n",
                (int)PR_GetError());
        PR_Close(ssl_fd);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    if (SSL_ResetHandshake(ssl_fd, PR_FALSE) != SECSuccess) {
        fprintf(stderr, "[nss_tls13_test] ERROR: SSL_ResetHandshake failed (err=%d)\n",
                (int)PR_GetError());
        PR_Close(ssl_fd);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    printf("[nss_tls13_test] Running TLS 1.3 handshake + X.509 chain verification...\n");
    if (SSL_ForceHandshake(ssl_fd) != SECSuccess) {
        PRErrorCode err = PR_GetError();
        fprintf(stderr, "[nss_tls13_test] ERROR: TLS handshake/verification failed (err=%d, oserr=%d)\n",
                (int)err, (int)PR_GetOSError());
        PR_Close(ssl_fd);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    SSLChannelInfo chan_info;
    SSLCipherSuiteInfo cs_info;
    memset(&chan_info, 0, sizeof(chan_info));
    memset(&cs_info, 0, sizeof(cs_info));
    if (SSL_GetChannelInfo(ssl_fd, &chan_info, sizeof(chan_info)) != SECSuccess ||
        SSL_GetCipherSuiteInfo(chan_info.cipherSuite, &cs_info, sizeof(cs_info)) != SECSuccess) {
        fprintf(stderr, "[nss_tls13_test] ERROR: failed to query TLS channel info\n");
        PR_Close(ssl_fd);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    if (chan_info.protocolVersion < SSL_LIBRARY_VERSION_TLS_1_3) {
        fprintf(stderr, "[nss_tls13_test] ERROR: negotiated protocol 0x%04x < TLS 1.3\n",
                (unsigned)chan_info.protocolVersion);
        PR_Close(ssl_fd);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    CERTCertificate *peer_cert = SSL_PeerCertificate(ssl_fd);
    char *subj = peer_cert ? CERT_NameToAscii(&peer_cert->subject) : NULL;
    char *issuer = peer_cert ? CERT_NameToAscii(&peer_cert->issuer) : NULL;
    printf("[nss_tls13_test] TLS 1.3 VERIFIED! version=0x%04x cipher=%s keyBits=%u\n",
           (unsigned)chan_info.protocolVersion,
           cs_info.cipherSuiteName,
           (unsigned)cs_info.effectiveKeyBits);
    printf("[nss_tls13_test] Peer Subject: %s\n", subj ? subj : "(none)");
    printf("[nss_tls13_test] Peer Issuer : %s\n", issuer ? issuer : "(none)");
    if (subj) PORT_Free(subj);
    if (issuer) PORT_Free(issuer);
    if (peer_cert) CERT_DestroyCertificate(peer_cert);

    /* Send HTTP/1.1 GET request over TLS 1.3 */
    char req[512];
    int req_len = snprintf(
        req, sizeof(req),
        "GET / HTTP/1.1\r\n"
        "Host: %s\r\n"
        "User-Agent: DinoForgeOS-NSS/3.101\r\n"
        "Accept: text/html\r\n"
        "Connection: close\r\n\r\n",
        host);

    PRInt32 sent = PR_Write(ssl_fd, req, req_len);
    if (sent != req_len) {
        fprintf(stderr, "[nss_tls13_test] ERROR: PR_Write sent %d/%d (err=%d)\n",
                (int)sent, req_len, (int)PR_GetError());
        PR_Close(ssl_fd);
        free_ca_certs(ca_certs, ca_count);
        NSS_Shutdown();
        PR_Cleanup();
        return 1;
    }

    char resp[8192];
    size_t total = 0;
    while (total + 1 < sizeof(resp)) {
        PRInt32 n = PR_Read(ssl_fd, resp + total, (PRInt32)(sizeof(resp) - 1 - total));
        if (n <= 0) {
            break;
        }
        total += (size_t)n;
    }
    resp[total] = '\0';

    printf("[nss_tls13_test] Received %zu bytes over TLS 1.3:\n", total);
    printf("----- BEGIN HTTPS RESPONSE -----\n%s\n----- END HTTPS RESPONSE -----\n", resp);

    int ok = (strstr(resp, "200 OK") != NULL || strstr(resp, "HTTP/1.1 200") != NULL) &&
             (strstr(resp, "Example Domain") != NULL || strstr(resp, "<html") != NULL || strstr(resp, "<!doctype html") != NULL);

    PR_Close(ssl_fd);
    free_ca_certs(ca_certs, ca_count);
    NSS_Shutdown();
    PR_Cleanup();

    if (!ok) {
        fprintf(stderr, "[nss_tls13_test] ERROR: unexpected HTTPS response body\n");
        return 1;
    }

    printf("[nss_tls13_test] TLS13_HTTPS_EXAMPLE_COM_VERIFIED\n");
    return 0;
}
