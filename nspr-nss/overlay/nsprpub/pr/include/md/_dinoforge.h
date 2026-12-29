/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef nspr_dinoforge_defs_h___
#define nspr_dinoforge_defs_h___

#include "prthread.h"

#define PR_LINKER_ARCH "dinoforge"
#define _PR_SI_SYSNAME "DINOFORGE"
#if defined(__x86_64__)
#define _PR_SI_ARCHITECTURE "x86-64"
#elif defined(__aarch64__)
#define _PR_SI_ARCHITECTURE "aarch64"
#else
#error "Unsupported DinoForgeOS CPU architecture"
#endif

#define PR_DLL_SUFFIX ".so"

#define _PR_VMBASE 0x30000000
#define _PR_STACK_VMBASE 0x50000000
#define _MD_DEFAULT_STACK_SIZE 65536L
#define _MD_MMAP_FLAGS MAP_PRIVATE

#if defined(__aarch64__)
#define _MD_MINIMUM_STACK_SIZE 0x20000
#endif

#undef HAVE_STACK_GROWING_UP

/*
 * DinoForgeOS ld-dino.so + musl provides dlopen/dlsym/dlclose/dlerror/dladdr.
 * Avoid dlopen(NULL) + dlclose(h) on main executable (prmem.c / prlink.c)
 * since main_handle refcount in ld-dino is not bumped by dlopen(NULL).
 */
#define HAVE_DLL
#define USE_DLFCN
#define NO_DLOPEN_NULL 1
#ifndef HAVE_DLADDR
#define HAVE_DLADDR 1
#endif

/*
 * Compiler atomic builtins work natively on aarch64 and x86_64
 */
#define _PR_HAVE_ATOMIC_OPS
#define _MD_INIT_ATOMIC()
#define _MD_ATOMIC_INCREMENT(ptr) __sync_add_and_fetch(ptr, 1)
#define _MD_ATOMIC_DECREMENT(ptr) __sync_sub_and_fetch(ptr, 1)
#define _MD_ATOMIC_ADD(ptr, i) __sync_add_and_fetch(ptr, i)
#define _MD_ATOMIC_SET(ptr, nv) __sync_lock_test_and_set(ptr, nv)

#define USE_SETJMP
#define HAVE_SOCKLEN_T 1
#define _PR_POLL_AVAILABLE
#undef _PR_USE_POLL
#define _PR_STAT_HAS_ONLY_ST_ATIME
#define _PR_HAVE_LARGE_OFF_T
#define _PR_INET6
#define _PR_HAVE_INET_NTOP
#define _PR_HAVE_POSIX_SEMAPHORE

/*
 * PR_GetHostByName uses DinoForgeOS kernel RFC 1035 DNS (DF_SYS_NET_DNS = 91)
 * + numeric IPv4 parsing in _MD_DINOFORGE_DnsLookup, so PR_GetAddrInfoByName
 * delegates cleanly via PRAddrInfoFB without depending on glibc NSS modules.
 */
#undef _PR_HAVE_GETADDRINFO
#undef _PR_HAVE_GETHOST_R
#undef _PR_HAVE_GETHOST_R_INT

#ifdef _PR_PTHREADS
extern void _MD_CleanupBeforeExit(void);
#define _MD_CLEANUP_BEFORE_EXIT _MD_CleanupBeforeExit
#else
#error "DinoForgeOS NSPR requires _PR_PTHREADS"
#endif

extern void _MD_EarlyInit(void);
#define _MD_EARLY_INIT _MD_EarlyInit
#define _MD_FINAL_INIT _PR_UnixInit
#define _PR_HAVE_CLOCK_MONOTONIC

extern size_t _MD_DINOFORGE_GetRandom(void *buf, size_t maxbytes);
extern PRStatus _MD_DINOFORGE_DnsLookup(const char *hostname, PRUint32 *out_ipv4_be);

#include <poll.h>
#include <sys/select.h>
#include <sys/time.h>
extern int _MD_DINOFORGE_Poll(struct pollfd *fds, nfds_t nfds, int timeout_ms);
extern void _MD_DINOFORGE_GetTimeOfDay(struct timeval *tv);
#define _MD_SELECT select
#define _MD_POLL _MD_DINOFORGE_Poll

/* For writev() */
#include <sys/uio.h>

#endif /* nspr_dinoforge_defs_h___ */
