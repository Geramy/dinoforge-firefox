/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "primpl.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* DinoForgeOS kernel syscall numbers (runtime/abi/src/syscall.rs) */
#define DF_SYS_NET_DNS   91L
#define DF_SYS_GETRANDOM 121L

static inline long df_md_syscall3(long nr, long a0, long a1, long a2)
{
#if defined(__aarch64__)
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    __asm__ __volatile__(
        "svc #0"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2)
        : "memory", "cc"
    );
    return x0;
#elif defined(__x86_64__)
    long ret;
    __asm__ __volatile__(
        "syscall"
        : "=a"(ret)
        : "a"(nr), "D"(a0), "S"(a1), "d"(a2)
        : "rcx", "r11", "memory"
    );
    return ret;
#else
#error "Unsupported DinoForgeOS architecture"
#endif
}

void _MD_EarlyInit(void)
{
}

PRWord *_MD_HomeGCRegisters(PRThread *t, int isCurrent, int *np)
{
    (void)t;
    (void)isCurrent;
    *np = 0;
    return NULL;
}

void _MD_CleanupBeforeExit(void)
{
}

size_t _MD_DINOFORGE_GetRandom(void *buf, size_t maxbytes)
{
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    if (!dst || maxbytes == 0) {
        return 0;
    }

    while (done < maxbytes) {
        size_t chunk = maxbytes - done;
        if (chunk > 4096) {
            chunk = 4096;
        }
        long got = df_md_syscall3(
            DF_SYS_GETRANDOM,
            (long)(uintptr_t)(dst + done),
            (long)chunk,
            0L);
        if (got > 0) {
            done += (size_t)got;
            continue;
        }
        break;
    }

    if (done == 0) {
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) {
            while (done < maxbytes) {
                ssize_t r = read(fd, dst + done, maxbytes - done);
                if (r <= 0) {
                    break;
                }
                done += (size_t)r;
            }
            close(fd);
        }
    }

    return done;
}

static size_t df_dns_build_a_query(uint16_t txid, const char *hostname,
                                   uint8_t *out, size_t out_cap)
{
    if (!hostname || !*hostname || out_cap < 18) {
        return 0;
    }
    out[0] = (uint8_t)(txid >> 8);
    out[1] = (uint8_t)(txid & 0xff);
    out[2] = 0x01; /* RD = 1 */
    out[3] = 0x00;
    out[4] = 0x00; out[5] = 0x01; /* QDCOUNT = 1 */
    out[6] = 0x00; out[7] = 0x00;
    out[8] = 0x00; out[9] = 0x00;
    out[10] = 0x00; out[11] = 0x00;

    size_t pos = 12;
    const char *p = hostname;
    while (*p) {
        if (*p == '.') {
            p++;
            continue;
        }
        const char *dot = strchr(p, '.');
        size_t llen = dot ? (size_t)(dot - p) : strlen(p);
        if (llen == 0 || llen > 63 || pos + 1 + llen + 5 > out_cap) {
            return 0;
        }
        out[pos++] = (uint8_t)llen;
        memcpy(out + pos, p, llen);
        pos += llen;
        p += llen;
        if (*p == '.') {
            p++;
        }
    }
    out[pos++] = 0x00;
    out[pos++] = 0x00; out[pos++] = 0x01; /* QTYPE = A */
    out[pos++] = 0x00; out[pos++] = 0x01; /* QCLASS = IN */
    return pos;
}

static size_t df_dns_skip_name(const uint8_t *pkt, size_t len, size_t pos)
{
    size_t guard = 0;
    while (pos < len && guard++ < 128) {
        uint8_t c = pkt[pos];
        if (c == 0) {
            return pos + 1;
        }
        if ((c & 0xC0) == 0xC0) {
            return (pos + 2 <= len) ? (pos + 2) : 0;
        }
        if ((c & 0xC0) != 0) {
            return 0;
        }
        pos += 1 + (size_t)c;
    }
    return 0;
}

static int df_dns_parse_a_response(const uint8_t *pkt, size_t len,
                                   uint16_t expected_txid, PRUint32 *out_ipv4_be)
{
    if (len < 12) {
        return 0;
    }
    uint16_t txid = (uint16_t)((pkt[0] << 8) | pkt[1]);
    if (txid != expected_txid) {
        return 0;
    }
    uint16_t flags = (uint16_t)((pkt[2] << 8) | pkt[3]);
    if ((flags & 0x8000U) == 0 || (flags & 0x000FU) != 0) {
        return 0;
    }
    uint16_t qdcount = (uint16_t)((pkt[4] << 8) | pkt[5]);
    uint16_t ancount = (uint16_t)((pkt[6] << 8) | pkt[7]);
    if (ancount == 0) {
        return 0;
    }
    size_t pos = 12;
    for (uint16_t i = 0; i < qdcount; i++) {
        pos = df_dns_skip_name(pkt, len, pos);
        if (pos == 0 || pos + 4 > len) {
            return 0;
        }
        pos += 4;
    }
    for (uint16_t i = 0; i < ancount; i++) {
        pos = df_dns_skip_name(pkt, len, pos);
        if (pos == 0 || pos + 10 > len) {
            return 0;
        }
        uint16_t rtype = (uint16_t)((pkt[pos] << 8) | pkt[pos + 1]);
        uint16_t rclass = (uint16_t)((pkt[pos + 2] << 8) | pkt[pos + 3]);
        uint16_t rdlen = (uint16_t)((pkt[pos + 8] << 8) | pkt[pos + 9]);
        pos += 10;
        if (pos + rdlen > len) {
            return 0;
        }
        if (rtype == 1 && rclass == 1 && rdlen == 4) {
            uint32_t be = 0;
            memcpy(&be, pkt + pos, 4);
            *out_ipv4_be = be;
            return 1;
        }
        pos += rdlen;
    }
    return 0;
}

/*
 * Blocking poll() wrapper for DinoForgeOS.
 *
 * Delegates directly to musl poll(fds, nfds, timeout_ms) -> DF_SYS_EPOLL_WAIT
 * so the kernel parks the task in BlockedEpoll with timer-tick deadline wakeup
 * and hardware IRQ/network wakeups instead of busy-polling on short slices.
 */
int _MD_DINOFORGE_Poll(struct pollfd *fds, nfds_t nfds, int timeout_ms)
{
    return poll(fds, nfds, timeout_ms);
}

static PRStatus df_dns_udp_query(const char *hostname, PRUint32 *out_ipv4_be)
{
    static const char *const dns_servers[] = { "10.0.2.3", "1.1.1.1", "8.8.8.8" };
    uint8_t txid_bytes[2] = { 0xD1, 0x40 };
    (void)_MD_DINOFORGE_GetRandom(txid_bytes, sizeof(txid_bytes));
    uint16_t txid = (uint16_t)((txid_bytes[0] << 8) | txid_bytes[1]);

    uint8_t query[300];
    size_t qlen = df_dns_build_a_query(txid, hostname, query, sizeof(query));
    if (qlen == 0) {
        return PR_FAILURE;
    }

    for (size_t s = 0; s < sizeof(dns_servers) / sizeof(dns_servers[0]); s++) {
        int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        if (fd < 0) {
            continue;
        }
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(53);
        inet_pton(AF_INET, dns_servers[s], &sa.sin_addr);

        if (connect(fd, (const struct sockaddr *)&sa, sizeof(sa)) == 0) {
            if (send(fd, query, qlen, 0) == (ssize_t)qlen) {
                for (int attempt = 0; attempt < 2; attempt++) {
                    struct pollfd pfd;
                    pfd.fd = fd;
                    pfd.events = POLLIN;
                    pfd.revents = 0;
                    int pr = _MD_DINOFORGE_Poll(&pfd, 1, 1500);
                    if (pr > 0 && (pfd.revents & POLLIN)) {
                        uint8_t resp[512];
                        ssize_t nr = recv(fd, resp, sizeof(resp), 0);
                        if (nr > 0 && df_dns_parse_a_response(resp, (size_t)nr, txid, out_ipv4_be)) {
                            close(fd);
                            return PR_SUCCESS;
                        }
                    }
                    if (attempt == 0) {
                        (void)send(fd, query, qlen, 0);
                    }
                }
            }
        }
        close(fd);
    }
    return PR_FAILURE;
}

PRStatus _MD_DINOFORGE_DnsLookup(const char *hostname, PRUint32 *out_ipv4_be)
{
    if (!hostname || !*hostname || !out_ipv4_be) {
        return PR_FAILURE;
    }

    struct in_addr ina;
    if (inet_pton(AF_INET, hostname, &ina) == 1) {
        *out_ipv4_be = (PRUint32)ina.s_addr;
        return PR_SUCCESS;
    }

    if (strcmp(hostname, "localhost") == 0 ||
        strcmp(hostname, "localhost.localdomain") == 0) {
        *out_ipv4_be = htonl(0x7f000001U);
        return PR_SUCCESS;
    }

    size_t hlen = strlen(hostname);
    if (hlen == 0 || hlen > 255) {
        return PR_FAILURE;
    }

    /* Fast path: kernel DF_SYS_NET_DNS (also primes ARP cache for 10.0.2.3). */
    long r = df_md_syscall3(
        DF_SYS_NET_DNS,
        (long)(uintptr_t)hostname,
        (long)hlen,
        0L);
    if (r >= 0) {
        *out_ipv4_be = htonl((uint32_t)(unsigned long)r);
        return PR_SUCCESS;
    }

    /* Fallback: real non-blocking RFC 1035 UDP DNS query via poll()+epoll_wait */
    return df_dns_udp_query(hostname, out_ipv4_be);
}

/*
 * RFC 4330 SNTP wall-clock synchronization for DinoForgeOS.
 *
 * DinoForgeOS kernel exposes only monotonic boot nanoseconds via
 * DF_SYS_CLOCK_NOW_NS, while musl CLOCK_REALTIME anchors epoch at 2026-01-01.
 * Synchronize PR_Now() against live SNTP (162.159.200.1:123 / 216.239.35.0:123)
 * and advance smoothly using CLOCK_MONOTONIC so NSS X.509 certificate
 * notBefore/notAfter validation evaluates real UTC time.
 */
static pthread_mutex_t g_sntp_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sntp_synced = 0;
static int g_sntp_tried = 0;
static time_t g_sntp_last_try_mono = 0;
static int64_t g_sntp_utc_sec = 0;
static int64_t g_sntp_utc_usec = 0;
static time_t g_sntp_mono_sec = 0;
static long g_sntp_mono_nsec = 0;

static int df_sntp_fetch_utc(int64_t *out_utc_sec, int64_t *out_utc_usec)
{
    static const char *const ntp_servers[] = {
        "162.159.200.1", /* time.cloudflare.com */
        "216.239.35.0"   /* time.google.com */
    };
    static const uint64_t NTP_UNIX_OFFSET = 2208988800ULL;

    for (size_t i = 0; i < sizeof(ntp_servers) / sizeof(ntp_servers[0]); i++) {
        int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        if (fd < 0) {
            continue;
        }
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(123);
        inet_pton(AF_INET, ntp_servers[i], &sa.sin_addr);

        uint8_t req[48];
        memset(req, 0, sizeof(req));
        req[0] = 0x1b; /* LI=0, VN=3, Mode=3 (client) */

        if (connect(fd, (const struct sockaddr *)&sa, sizeof(sa)) == 0 &&
            send(fd, req, sizeof(req), 0) == (ssize_t)sizeof(req)) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            if (_MD_DINOFORGE_Poll(&pfd, 1, 600) > 0 && (pfd.revents & POLLIN)) {
                uint8_t resp[48];
                ssize_t nr = recv(fd, resp, sizeof(resp), 0);
                if (nr >= 48 && (resp[0] & 0x07U) == 4U && resp[1] != 0) {
                    uint32_t tx_sec = ((uint32_t)resp[40] << 24) |
                                      ((uint32_t)resp[41] << 16) |
                                      ((uint32_t)resp[42] << 8) |
                                      (uint32_t)resp[43];
                    uint32_t tx_frac = ((uint32_t)resp[44] << 24) |
                                       ((uint32_t)resp[45] << 16) |
                                       ((uint32_t)resp[46] << 8) |
                                       (uint32_t)resp[47];
                    if ((uint64_t)tx_sec > NTP_UNIX_OFFSET + 1700000000ULL) {
                        *out_utc_sec = (int64_t)((uint64_t)tx_sec - NTP_UNIX_OFFSET);
                        *out_utc_usec = (int64_t)(((uint64_t)tx_frac * 1000000ULL) >> 32);
                        close(fd);
                        return 1;
                    }
                }
            }
        }
        close(fd);
    }
    return 0;
}

void _MD_DINOFORGE_GetTimeOfDay(struct timeval *tv)
{
    if (!tv) {
        return;
    }

    struct timespec mono;
    clock_gettime(CLOCK_MONOTONIC, &mono);

    pthread_mutex_lock(&g_sntp_mu);
    if (g_sntp_synced) {
        int64_t delta_ns = ((int64_t)mono.tv_sec - (int64_t)g_sntp_mono_sec) * 1000000000LL +
                           ((int64_t)mono.tv_nsec - (int64_t)g_sntp_mono_nsec);
        int64_t total_us = g_sntp_utc_sec * 1000000LL + g_sntp_utc_usec + (delta_ns / 1000LL);
        pthread_mutex_unlock(&g_sntp_mu);
        tv->tv_sec = (time_t)(total_us / 1000000LL);
        tv->tv_usec = (suseconds_t)(total_us % 1000000LL);
        return;
    }

    int should_try = !g_sntp_tried || (mono.tv_sec - g_sntp_last_try_mono >= 2);
    if (should_try) {
        g_sntp_tried = 1;
        g_sntp_last_try_mono = mono.tv_sec;
    }
    pthread_mutex_unlock(&g_sntp_mu);

    if (should_try) {
        int64_t utc_sec = 0;
        int64_t utc_usec = 0;
        if (df_sntp_fetch_utc(&utc_sec, &utc_usec)) {
            struct timespec mono_after;
            clock_gettime(CLOCK_MONOTONIC, &mono_after);
            pthread_mutex_lock(&g_sntp_mu);
            g_sntp_utc_sec = utc_sec;
            g_sntp_utc_usec = utc_usec;
            g_sntp_mono_sec = mono_after.tv_sec;
            g_sntp_mono_nsec = mono_after.tv_nsec;
            g_sntp_synced = 1;
            pthread_mutex_unlock(&g_sntp_mu);
            tv->tv_sec = (time_t)utc_sec;
            tv->tv_usec = (suseconds_t)utc_usec;
            return;
        }
    }

    gettimeofday(tv, NULL);
}
