/*
 * tests/standalone_libdino_stub.c
 *
 * Minimal POSIX/window/epoll host shim compiled ONLY in standalone CI (`-DDF_STANDALONE_SHIM`)
 * when `Geramy/dinoforge-firefox` is built outside a full `DinoForgeOS` checkout.
 * Inside `DinoForgeOS`, tests link directly against `runtime/sdk/libdino/src/{firefox_posix,window_client}.c`.
 */
#ifdef DF_STANDALONE_SHIM
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#define DF_WIN_FLAG_BGR8 1u

typedef struct DfWindowHandle {
    uint32_t window_id, layer_id, surface_vmo, event_channel, present_channel, gpu_device_id;
    uint32_t width, height, stride_pixels, scale_milli, flags, form_factor;
} DfWindowHandle;

typedef struct DfWindowEvent {
    uint32_t kind, window_id, a, b, mods, _pad;
    uint64_t timestamp_ns;
} DfWindowEvent;

typedef struct DfWindowPresent {
    uint32_t window_id, layer_id, dmg_x, dmg_y, dmg_w, dmg_h, loom_gpu_submitted, frame_seq;
} DfWindowPresent;

typedef union df_epoll_data { void* ptr; int fd; uint32_t u32; uint64_t u64; } df_epoll_data_t;
typedef struct df_epoll_event { uint32_t events; uint32_t _pad; df_epoll_data_t data; } df_epoll_event_t;
typedef uint32_t df_pthread_key_t;
typedef struct { volatile uint32_t state; uint32_t _pad; } df_pthread_mutex_t;
typedef struct { volatile uint32_t seq; uint32_t _pad; } df_pthread_cond_t;
typedef struct { volatile uint32_t state; } df_pthread_once_t;
typedef struct { int64_t tv_sec; int64_t tv_nsec; } df_timespec_t;
typedef struct { uint8_t ipv4[4]; uint16_t port; uint16_t family; } df_addrinfo_t;

/* --- W^X mmap / mprotect --- */
void* df_mmap(void* addr, size_t len, int prot, int flags, int fd, int64_t offset) {
    if ((prot & (0x2 | 0x4)) == (0x2 | 0x4)) return (void*)(intptr_t)-1;
    (void)flags; (void)fd; (void)offset;
    int hp = 0;
    if (prot & 0x1) hp |= PROT_READ;
    if (prot & 0x2) hp |= PROT_WRITE;
    if (prot & 0x4) hp |= PROT_EXEC;
    return mmap(addr, len, hp, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}
int df_munmap(void* addr, size_t len) { return munmap(addr, len); }
int df_mprotect(void* addr, size_t len, int prot) {
    if ((prot & (0x2 | 0x4)) == (0x2 | 0x4)) return -1;
    int hp = 0;
    if (prot & 0x1) hp |= PROT_READ;
    if (prot & 0x2) hp |= PROT_WRITE;
    if (prot & 0x4) hp |= PROT_EXEC;
    return mprotect(addr, len, hp);
}
long df_sysconf(int name) { (void)name; return 4096; }

/* --- Pthreads / TLS --- */
static const void* g_tls[32];
int df_pthread_mutex_lock(df_pthread_mutex_t* m) { if (m->state) return -1; m->state = 1; return 0; }
int df_pthread_mutex_trylock(df_pthread_mutex_t* m) { return df_pthread_mutex_lock(m); }
int df_pthread_mutex_unlock(df_pthread_mutex_t* m) { m->state = 0; return 0; }
int df_pthread_mutex_destroy(df_pthread_mutex_t* m) { m->state = 0; return 0; }
int df_pthread_cond_signal(df_pthread_cond_t* c) { c->seq++; return 0; }
int df_pthread_cond_broadcast(df_pthread_cond_t* c) { c->seq++; return 0; }
int df_pthread_once(df_pthread_once_t* once, void (*init_fn)(void)) {
    if (once->state == 0) { once->state = 2; init_fn(); }
    return 0;
}
int df_pthread_key_create(df_pthread_key_t* key, void (*d)(void*)) { (void)d; *key = 1; return 0; }
int df_pthread_key_delete(df_pthread_key_t key) { g_tls[key & 31] = NULL; return 0; }
int df_pthread_setspecific(df_pthread_key_t key, const void* val) { g_tls[key & 31] = val; return 0; }
void* df_pthread_getspecific(df_pthread_key_t key) { return (void*)g_tls[key & 31]; }

/* --- Clock / CSPRNG / DNS / IPC --- */
int df_clock_gettime(int clk_id, df_timespec_t* tp) {
    (void)clk_id;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    tp->tv_sec = ts.tv_sec; tp->tv_nsec = ts.tv_nsec;
    return 0;
}
int64_t df_getrandom(void* buf, size_t buflen, unsigned int flags) {
    (void)flags;
    uint8_t* p = (uint8_t*)buf;
    for (size_t i = 0; i < buflen; ++i) p[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    return (int64_t)buflen;
}
int df_resolve_ipv4(const char* host, uint16_t port, df_addrinfo_t* out) {
    (void)host;
    out->ipv4[0] = 10; out->ipv4[1] = 0; out->ipv4[2] = 2; out->ipv4[3] = 100;
    out->port = port; out->family = 2;
    return 0;
}
int df_ipc_channel_create(uint32_t* out_cap) { *out_cap = 1; return 0; }
int64_t df_ipc_channel_send(uint32_t cap, const void* data, size_t len) { (void)cap; (void)data; return (int64_t)len; }

/* --- Window Handle Host Ring --- */
static struct {
    int in_use;
    DfWindowHandle h;
    uint32_t* pixels;
    DfWindowEvent evs[64];
    uint32_t ev_head, ev_tail, ev_cnt;
    DfWindowPresent pres[64];
    uint32_t p_head, p_tail, p_cnt;
} g_win;

int df_window_create_handle(uint32_t w, uint32_t h, uint32_t layer_id, uint32_t ff, DfWindowHandle* out) {
    memset(&g_win, 0, sizeof(g_win));
    g_win.in_use = 1;
    g_win.h.window_id = 1; g_win.h.layer_id = layer_id; g_win.h.surface_vmo = 1;
    g_win.h.event_channel = 2; g_win.h.present_channel = 3;
    g_win.h.width = w; g_win.h.height = h; g_win.h.stride_pixels = w;
    g_win.h.scale_milli = (ff == 2u) ? 2000u : ((ff == 1u) ? 1500u : 1000u);
    g_win.h.flags = DF_WIN_FLAG_BGR8 | 4u; g_win.h.form_factor = ff;
    g_win.pixels = (uint32_t*)calloc((size_t)w * h, sizeof(uint32_t));
    *out = g_win.h;
    return g_win.pixels ? 0 : -1;
}
int df_window_open(const char* title, uint32_t w, uint32_t h, uint32_t ff, DfWindowHandle* out) {
    (void)title;
    return df_window_create_handle(w, h, 2u, ff, out);
}
int df_window_set_title(const DfWindowHandle* h, const char* title) {
    (void)title;
    return (h && g_win.in_use && h->window_id == g_win.h.window_id) ? 0 : -9;
}
uint32_t* df_window_map_pixels(const DfWindowHandle* h) { (void)h; return g_win.pixels; }
int df_window_unmap_pixels(const DfWindowHandle* h, uint32_t* px) { (void)h; (void)px; return 0; }
int df_window_present_damage(const DfWindowHandle* h, const uint32_t* px, uint32_t x, uint32_t y, uint32_t w, uint32_t hgt, uint32_t seq, uint32_t gpu) {
    (void)px;
    if (g_win.p_cnt >= 64) return -1;
    DfWindowPresent p = { h->window_id, h->layer_id, x, y, w, hgt, gpu, seq };
    g_win.pres[g_win.p_tail] = p;
    g_win.p_tail = (g_win.p_tail + 1u) & 63u;
    g_win.p_cnt++;
    return 0;
}
int df_window_push_event(const DfWindowHandle* h, const DfWindowEvent* ev) {
    (void)h;
    if (g_win.ev_cnt >= 64) return -1;
    g_win.evs[g_win.ev_tail] = *ev;
    g_win.ev_tail = (g_win.ev_tail + 1u) & 63u;
    g_win.ev_cnt++;
    return 0;
}
int df_window_poll_event(const DfWindowHandle* h, DfWindowEvent* out) {
    (void)h;
    if (g_win.ev_cnt == 0) return 0;
    *out = g_win.evs[g_win.ev_head];
    g_win.ev_head = (g_win.ev_head + 1u) & 63u;
    g_win.ev_cnt--;
    return 1;
}
int df_window_poll_present(const DfWindowHandle* h, DfWindowPresent* out) {
    (void)h;
    if (g_win.p_cnt == 0) return 0;
    *out = g_win.pres[g_win.p_head];
    g_win.p_head = (g_win.p_head + 1u) & 63u;
    g_win.p_cnt--;
    return 1;
}
int df_window_close(DfWindowHandle* h) { (void)h; free(g_win.pixels); g_win.pixels = NULL; g_win.in_use = 0; return 0; }

/* --- Minimal epoll + eventfd + socketpair --- */
static uint64_t g_efd_val = 0;
static uint8_t  g_sp_buf[256];
static size_t   g_sp_len = 0;
static int      g_ep_fds[8];
static int      g_ep_cnt = 0;

int df_eventfd(uint32_t initval, int flags) { (void)flags; g_efd_val = initval; return 100; }
int df_eventfd_write(int efd, uint64_t value) { (void)efd; g_efd_val += value; return 0; }
int df_eventfd_read(int efd, uint64_t* out) { (void)efd; *out = g_efd_val; g_efd_val = 0; return 0; }
int df_eventfd_close(int efd) { (void)efd; g_efd_val = 0; return 0; }

int df_socketpair(int d, int t, int p, int sv[2]) { (void)d; (void)t; (void)p; sv[0] = 200; sv[1] = 201; g_sp_len = 0; return 0; }
int64_t df_sp_send(int fd, const void* buf, size_t len) {
    (void)fd;
    if (len > sizeof(g_sp_buf)) len = sizeof(g_sp_buf);
    memcpy(g_sp_buf, buf, len);
    g_sp_len = len;
    return (int64_t)len;
}
int64_t df_sp_recv(int fd, void* buf, size_t len) {
    (void)fd;
    if (g_sp_len == 0) return 0;
    size_t n = (len < g_sp_len) ? len : g_sp_len;
    memcpy(buf, g_sp_buf, n);
    g_sp_len = 0;
    return (int64_t)n;
}
int df_sp_close(int fd) { (void)fd; return 0; }

int df_epoll_create1(int flags) { (void)flags; g_ep_cnt = 0; return 50; }
int df_epoll_ctl(int epfd, int op, int fd, const df_epoll_event_t* ev) {
    (void)epfd; (void)ev;
    if (op == 1 && g_ep_cnt < 8) g_ep_fds[g_ep_cnt++] = fd;
    if (op == 2) {
        for (int i = 0; i < g_ep_cnt; ++i) {
            if (g_ep_fds[i] == fd) { g_ep_fds[i] = g_ep_fds[--g_ep_cnt]; break; }
        }
    }
    return 0;
}
int df_epoll_wait(int epfd, df_epoll_event_t* events, int maxevents, int timeout_ms) {
    (void)epfd; (void)timeout_ms;
    int n = 0;
    for (int i = 0; i < g_ep_cnt && n < maxevents; ++i) {
        int fd = g_ep_fds[i];
        if ((fd == 100 && g_efd_val > 0) || (fd == 200 && g_sp_len > 0)) {
            events[n].events = 0x001u;
            events[n].data.fd = fd;
            n++;
        }
    }
    return n;
}
int df_epoll_close(int epfd) { (void)epfd; g_ep_cnt = 0; return 0; }
#endif
