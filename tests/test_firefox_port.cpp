/*
 * Host verification suite for DinoForge Firefox (`ports/firefox/`):
 *  1. SpiderMonkey W^X JIT memory discipline + futex pthreads/TLS + monotonic clock/CSPRNG/DNS/IPC
 *  2. `DfWindowHandle` attachment + shared pixel mapping + Loom GPU shader pass + dirty-rect present
 *  3. `nsDinoforgeAppShell` epoll/eventfd wakeup + IPDL socketpair + shell input dispatch
 *     (mouse, touch, Swype stroke, keyboard, OSK keyboard avoidance, focus, resize, close)
 *  4. `cubeb_dinoforge` native audio-universal PCM stream (float32 stereo + s16le mono, volume/mute/drain)
 */
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#if !defined(DF_STANDALONE_SHIM) && defined(__has_include)
#if __has_include(<dinoforge/firefox_posix.h>)
#include <dinoforge/firefox_posix.h>
#endif
#endif

#include "nsDinoforgeAppShell.h"
#include "nsDinoforgeWidget.h"
#include "cubeb_dinoforge.h"

#ifdef DF_STANDALONE_SHIM
extern "C" {
#define PROT_NONE   0x0
#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define PROT_EXEC   0x4
#define MAP_PRIVATE   0x02
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED    ((void*)(intptr_t)-1)
#define _SC_PAGESIZE  30
#define DF_CLOCK_MONOTONIC 1
#define DF_AF_UNIX        1
#define DF_SOCK_SEQPACKET 5
#define DF_SOCK_NONBLOCK  0x00800
#define DF_EPOLLIN        0x001u

typedef uint32_t df_pthread_key_t;
typedef struct { volatile uint32_t state; uint32_t _pad; } df_pthread_mutex_t;
typedef struct { volatile uint32_t seq; uint32_t _pad; } df_pthread_cond_t;
typedef struct { volatile uint32_t state; } df_pthread_once_t;
#define DF_PTHREAD_MUTEX_INITIALIZER { 0u, 0u }
#define DF_PTHREAD_COND_INITIALIZER  { 0u, 0u }
#define DF_PTHREAD_ONCE_INIT         { 0u }
typedef struct { int64_t tv_sec; int64_t tv_nsec; } df_timespec_t;
typedef struct { uint8_t ipv4[4]; uint16_t port; uint16_t family; } df_addrinfo_t;

void* df_mmap(void* addr, size_t len, int prot, int flags, int fd, int64_t offset);
int   df_munmap(void* addr, size_t len);
int   df_mprotect(void* addr, size_t len, int prot);
long  df_sysconf(int name);
int   df_pthread_mutex_lock(df_pthread_mutex_t* m);
int   df_pthread_mutex_trylock(df_pthread_mutex_t* m);
int   df_pthread_mutex_unlock(df_pthread_mutex_t* m);
int   df_pthread_mutex_destroy(df_pthread_mutex_t* m);
int   df_pthread_cond_signal(df_pthread_cond_t* c);
int   df_pthread_cond_broadcast(df_pthread_cond_t* c);
int   df_pthread_once(df_pthread_once_t* once, void (*init_fn)(void));
int   df_pthread_key_create(df_pthread_key_t* key, void (*destructor)(void*));
int   df_pthread_key_delete(df_pthread_key_t key);
int   df_pthread_setspecific(df_pthread_key_t key, const void* value);
void* df_pthread_getspecific(df_pthread_key_t key);
int   df_clock_gettime(int clk_id, df_timespec_t* tp);
int64_t df_getrandom(void* buf, size_t buflen, unsigned int flags);
int   df_resolve_ipv4(const char* hostname, uint16_t port, df_addrinfo_t* out);
int   df_ipc_channel_create(uint32_t* out_cap);
int64_t df_ipc_channel_send(uint32_t cap, const void* data, size_t len);
int   df_socketpair(int domain, int type, int protocol, int sv[2]);
int64_t df_sp_send(int fd, const void* buf, size_t len);
int64_t df_sp_recv(int fd, void* buf, size_t len);
int   df_sp_close(int fd);
}
#endif

static int g_once_counter = 0;
static void test_once_init() { g_once_counter++; }

struct TaskProbe {
    int runs;
};

static void test_appshell_task(void* arg) {
    auto* p = static_cast<TaskProbe*>(arg);
    p->runs++;
}

struct IpdlProbe {
    int  msgs;
    char last[32];
};

static void test_ipdl_fd_cb(int fd, uint32_t revents, void* arg) {
    assert((revents & DF_EPOLLIN) != 0u);
    auto* p = static_cast<IpdlProbe*>(arg);
    std::memset(p->last, 0, sizeof(p->last));
    int64_t n = df_sp_recv(fd, p->last, sizeof(p->last) - 1u);
    assert(n > 0);
    p->msgs++;
}

struct AudioToneGen {
    uint32_t calls;
    df_cubeb_state_t last_state;
};

static long tone_f32_cb(
    df_cubeb_stream_t* /*stream*/,
    void* user_ptr,
    const void* /*input*/,
    void* output,
    long nframes
) {
    auto* gen = static_cast<AudioToneGen*>(user_ptr);
    gen->calls++;
    auto* out = static_cast<float*>(output);
    for (long i = 0; i < nframes; ++i) {
        out[i * 2]     = 0.5f;
        out[i * 2 + 1] = -0.5f;
    }
    return nframes;
}

static long tone_s16_cb(
    df_cubeb_stream_t* /*stream*/,
    void* user_ptr,
    const void* /*input*/,
    void* output,
    long nframes
) {
    auto* gen = static_cast<AudioToneGen*>(user_ptr);
    gen->calls++;
    auto* out = static_cast<int16_t*>(output);
    for (long i = 0; i < nframes; ++i) {
        out[i] = 10000;
    }
    return nframes;
}

static void audio_state_cb(df_cubeb_stream_t* /*stream*/, void* user_ptr, df_cubeb_state_t st) {
    auto* gen = static_cast<AudioToneGen*>(user_ptr);
    gen->last_state = st;
}

int main() {
    /* 1. SpiderMonkey JIT W^X memory protection + futex pthreads/TLS + entropy/DNS/IPC */
    void* bad = df_mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(bad == MAP_FAILED);

    void* jit_page = df_mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(jit_page != MAP_FAILED);
    std::memset(jit_page, 0x90, 8192);
    assert(df_mprotect(jit_page, 8192, PROT_READ | PROT_WRITE | PROT_EXEC) < 0);
    assert(df_mprotect(jit_page, 8192, PROT_READ | PROT_EXEC) == 0);
    assert(df_munmap(jit_page, 8192) == 0);
    assert(df_sysconf(_SC_PAGESIZE) == 4096);

    df_pthread_mutex_t mtx = DF_PTHREAD_MUTEX_INITIALIZER;
    assert(df_pthread_mutex_lock(&mtx) == 0);
    assert(df_pthread_mutex_trylock(&mtx) < 0);
    assert(df_pthread_mutex_unlock(&mtx) == 0);
    assert(df_pthread_mutex_destroy(&mtx) == 0);

    df_pthread_cond_t cv = DF_PTHREAD_COND_INITIALIZER;
    assert(df_pthread_cond_signal(&cv) == 0);
    assert(df_pthread_cond_broadcast(&cv) == 0);

    df_pthread_once_t once = DF_PTHREAD_ONCE_INIT;
    assert(df_pthread_once(&once, test_once_init) == 0);
    assert(df_pthread_once(&once, test_once_init) == 0);
    assert(g_once_counter == 1);

    df_pthread_key_t key = 0;
    int sentinel = 42;
    assert(df_pthread_key_create(&key, nullptr) == 0);
    assert(df_pthread_setspecific(key, &sentinel) == 0);
    assert(df_pthread_getspecific(key) == &sentinel);
    assert(df_pthread_key_delete(key) == 0);

    df_timespec_t t0{}, t1{};
    assert(df_clock_gettime(DF_CLOCK_MONOTONIC, &t0) == 0);
    uint8_t rnd[32] = {};
    assert(df_getrandom(rnd, sizeof(rnd), 0) == 32);
    uint32_t rnd_sum = 0;
    for (uint8_t b : rnd) rnd_sum += b;
    assert(rnd_sum > 0);
    assert(df_clock_gettime(DF_CLOCK_MONOTONIC, &t1) == 0);

    df_addrinfo_t ai{};
    assert(df_resolve_ipv4("start.dinoforge.os", 443, &ai) == 0);
    assert(ai.ipv4[0] == 10 && ai.ipv4[1] == 0 && ai.ipv4[2] == 2 && ai.ipv4[3] == 100);
    assert(ai.port == 443);

    uint32_t ch_cap = 0;
    assert(df_ipc_channel_create(&ch_cap) == 0 && ch_cap > 0);
    const char msg[] = "IPDL_HELLO";
    assert(df_ipc_channel_send(ch_cap, msg, sizeof(msg)) == static_cast<int64_t>(sizeof(msg)));

    /* 2. DfWindowHandle attachment + shared pixel mapping + Loom passes + dirty-rect present */
    using namespace mozilla::widget::dinoforge;

    DfWindowHandle shell_handle{};
    assert(df_window_create_handle(640u, 400u, 3u, DF_FORM_PHONE, &shell_handle) == 0);
    assert(shell_handle.width == 640u && shell_handle.height == 400u);
    assert(shell_handle.form_factor == DF_FORM_PHONE);

    DinoforgeWindow win(640u, 400u, 3u, LoomTargetIsa::QcomAdreno830);
    assert(win.AttachHandle(shell_handle));
    assert(win.Surface().IsAttached());
    assert(win.Surface().Pixels() != nullptr);
    assert(win.Surface().CompiledShaderCount() == 14);
    assert(win.SetTitle("DinoForge Firefox Test"));

    // Frame 1: initial full present
    assert(win.FlushToCompositor());
    assert(win.Surface().FramesPresented() == 1u);
    assert(!win.FlushToCompositor()); // zero redraw when clean!

    DfWindowPresent pres1{};
    assert(df_window_poll_present(&shell_handle, &pres1) > 0);
    assert(pres1.dmg_x == 0u && pres1.dmg_y == 0u && pres1.dmg_w == 640u && pres1.dmg_h == 400u);
    assert(pres1.frame_seq == 1u && pres1.loom_gpu_submitted == 1u);

    // Frame 2: Loom GPU gradient toolbar + solid badge partial dirty rect
    assert(win.Surface().DispatchLoomGradientPass(
        0u, 0u, 640u, 48u, 0xFF2050B4u, 0xFF7828C8u, false
    ));
    assert(win.Surface().DispatchLoomSolidPass(16u, 60u, 120u, 40u, 0xFFFF6020u));
    assert(win.Surface().Pixels()[70u * 640u + 30u] == 0xFFFF6020u);
    assert(win.FlushToCompositor());
    assert(win.Surface().FramesPresented() == 2u);

    DfWindowPresent pres2{};
    assert(df_window_poll_present(&shell_handle, &pres2) > 0);
    assert(pres2.dmg_x == 0u && pres2.dmg_y == 0u && pres2.dmg_w == 640u && pres2.dmg_h == 100u);
    assert(pres2.frame_seq == 2u);

    /* 3. nsDinoforgeAppShell epoll/eventfd wakeup + IPDL socketpair + shell event dispatch */
    nsDinoforgeAppShell shell;
    assert(shell.Init());
    assert(shell.AttachWindow(&win));

    TaskProbe task_probe{0};
    assert(shell.PostTask(test_appshell_task, &task_probe));

    int sp[2] = {-1, -1};
    assert(df_socketpair(DF_AF_UNIX, DF_SOCK_SEQPACKET | DF_SOCK_NONBLOCK, 0, sp) == 0);
    IpdlProbe ipdl_probe{0, {}};
    assert(shell.RegisterFd(sp[0], DF_EPOLLIN, test_ipdl_fd_cb, &ipdl_probe));
    const char ipdl_msg[] = "PContent::Nav";
    assert(df_sp_send(sp[1], ipdl_msg, sizeof(ipdl_msg)) == static_cast<int64_t>(sizeof(ipdl_msg)));

    // Push shell input events (mouse, touch/Swype stroke, keyboard, OSK height, focus, resize, close)
    auto push_ev = [&](uint32_t kind, uint32_t a, uint32_t b) {
        DfWindowEvent ev{};
        ev.kind = kind;
        ev.window_id = shell_handle.window_id;
        ev.a = a;
        ev.b = b;
        assert(df_window_push_event(&shell_handle, &ev) == 0);
    };
    push_ev(DF_WIN_EV_MOUSE_MOVE, 120u, 80u);
    push_ev(DF_WIN_EV_TOUCH_DOWN, 200u, 220u);
    push_ev(DF_WIN_EV_TOUCH_MOVE, 240u, 224u);
    push_ev(DF_WIN_EV_TOUCH_MOVE, 290u, 228u);
    push_ev(DF_WIN_EV_TOUCH_UP, 310u, 230u);
    push_ev(DF_WIN_EV_KEY_CHAR, 'd', 0u);
    push_ev(DF_WIN_EV_OSK_HEIGHT, 160u, 0u);
    push_ev(DF_WIN_EV_FOCUS, 1u, 0u);
    push_ev(DF_WIN_EV_RESIZE, 640u, 400u);
    push_ev(DF_WIN_EV_CLOSE, 0u, 0u);

    uint32_t handled = shell.ProcessNextNativeEvent(10);
    assert(handled >= 12u);
    assert(task_probe.runs == 1);
    assert(ipdl_probe.msgs == 1);
    assert(std::strcmp(ipdl_probe.last, "PContent::Nav") == 0);
    assert(shell.WakeupsHandled() >= 1u);
    assert(shell.TasksExecuted() == 1u);
    assert(shell.ShellEventsProcessed() == 10u);

    assert(win.CursorX() == 310u && win.CursorY() == 230u);
    assert(win.TouchStrokePoints() == 3u); // TouchDown + 2 Swype TouchMoves
    assert(win.LastKeyChar() == 'd');
    // HW keyboard event 'd' suppressed OSK; verify OSK avoidance when touch activates OSK
    assert(win.IsHardwareKeyboardActive());
    assert(win.IsOskSuppressed());
    assert(win.OskHeightPx() == 0u);
    GeckoInputEvent touch_wake{};
    touch_wake.kind = InputKind::TouchDown;
    touch_wake.x_or_char = 120u;
    touch_wake.y_or_pressed = 300u;
    assert(win.DispatchInput(touch_wake));
    GeckoInputEvent osk_show{};
    osk_show.kind = InputKind::OskHeight;
    osk_show.x_or_char = 160u;
    osk_show.y_or_pressed = 1u;
    assert(win.DispatchInput(osk_show));
    assert(win.OskHeightPx() == 160u);
    assert(win.EffectiveViewportHeight() == 240u); // 400 - 160 OSK avoidance
    win.SetFocusedInputRect(40u, 280u, 300u, 32u);
    assert(win.OskAvoidanceScrollOffsetY() == 84u); // (280 + 32 + 12) - 240

    // Wheel scroll + IME preedit/commit + Swype word + HiDPI resize/DPI change
    GeckoInputEvent wheel_ev{};
    wheel_ev.kind = InputKind::Wheel;
    wheel_ev.delta_x = 0;
    wheel_ev.delta_y = -120;
    assert(win.DispatchInput(wheel_ev));
    assert(win.ScrollDeltaY() == -120 && win.WheelEvents() == 1u);

    GeckoInputEvent preedit{};
    preedit.kind = InputKind::ImePreedit;
    std::memcpy(preedit.text_utf8, "dino", 4);
    preedit.text_len = 4u;
    assert(win.DispatchInput(preedit));
    assert(win.IsComposing() && win.PreeditText() == "dino");

    GeckoInputEvent commit{};
    commit.kind = InputKind::ImeCommit;
    std::memcpy(commit.text_utf8, "dinoforge", 9);
    commit.text_len = 9u;
    assert(win.DispatchInput(commit));
    assert(!win.IsComposing() && win.ImeCommitCount() == 1u);

    win.ApplyDpiChange(2000u);
    assert(win.ScaleMilli() == 2000u && std::fabs(win.Dpi() - 192.0f) < 0.1f);
    assert(win.IsFocused());
    assert(win.IsCloseRequested());

    // ScreenManager, Clipboard, and LookAndFeel verification
    DinoforgeScreenInfo screen_info;
    screen_info.UpdateFromHandle(shell_handle);
    assert(screen_info.Width() == 640u && screen_info.Height() == 400u);
    assert(screen_info.FormFactor() == DF_FORM_PHONE);

    DinoforgeClipboard clip;
    assert(clip.SetText("https://dinoforge.os/\xF0\x9F\xA6\x95", 25));
    std::string clip_out;
    assert(clip.GetText(clip_out));
    assert(clip_out == "https://dinoforge.os/\xF0\x9F\xA6\x95");
    assert(clip.HasMatchingFlavor("text/unicode"));
    assert(clip.HasMatchingFlavor("text/plain"));

    DinoforgeLookAndFeel laf;
    laf.BindBootFormFactor(shell_handle.form_factor);
    assert(laf.BootFormFactor() == DF_FORM_PHONE);
    assert(laf.TouchSupported());
    auto dark_pal = laf.Palette(true);
    auto light_pal = laf.Palette(false);
    assert(dark_pal.window_bg_rgba != light_pal.window_bg_rgba);
    assert(dark_pal.titlebar_radius_px == 20u);

    assert(shell.UnregisterFd(sp[0]));
    assert(df_sp_close(sp[0]) == 0);
    assert(df_sp_close(sp[1]) == 0);
    shell.Shutdown();

    win.Surface().Detach();
    assert(df_window_close(&shell_handle) == 0);

    /* 4. cubeb_dinoforge audio-universal PCM stream verification (f32 stereo + s16le mono) */
    df_cubeb_context_t* actx = nullptr;
    assert(df_cubeb_init(&actx, "firefox-test") == 0 && actx != nullptr);
    assert(std::strcmp(df_cubeb_get_backend_id(actx), "dinoforge-audio-universal") == 0);

    uint32_t pref_rate = 0u;
    assert(df_cubeb_get_preferred_sample_rate(actx, &pref_rate) == 0 && pref_rate == 48000u);

    df_cubeb_stream_params_t f32_params{DF_CUBEB_SAMPLE_FLOAT32, 48000u, 2u};
    uint32_t min_lat = 0u;
    assert(df_cubeb_get_min_latency(actx, &f32_params, &min_lat) == 0 && min_lat == 256u);

    AudioToneGen f32_gen{0u, DF_CUBEB_STATE_STOPPED};
    df_cubeb_stream_t* f32_stream = nullptr;
    assert(df_cubeb_stream_init(
        actx, &f32_stream, "webaudio", &f32_params, 256u, tone_f32_cb, audio_state_cb, &f32_gen
    ) == 0);
    assert(df_cubeb_stream_start(f32_stream) == 0);
    assert(f32_gen.last_state == DF_CUBEB_STATE_STARTED);
    assert(df_cubeb_stream_set_volume(f32_stream, 0.5f) == 0);

    assert(df_cubeb_stream_pump(f32_stream, 256) == 256);
    assert(f32_gen.calls == 1u);
    assert(df_cubeb_stream_ring_available_bytes(f32_stream) == 256u * 2u * sizeof(float));

    uint32_t cur_lat = 0u;
    assert(df_cubeb_stream_get_latency(f32_stream, &cur_lat) == 0 && cur_lat == 512u);

    std::vector<float> f32_out(512, 0.0f);
    assert(df_cubeb_stream_drain_ring(f32_stream, f32_out.data(), f32_out.size() * sizeof(float))
           == 512u * sizeof(float));
    assert(std::fabs(f32_out[0] - 0.25f) < 1e-5f);
    assert(std::fabs(f32_out[1] + 0.25f) < 1e-5f);

    // Mute test -> zeroes ring samples
    assert(df_cubeb_stream_set_muted(f32_stream, 1) == 0);
    assert(df_cubeb_stream_pump(f32_stream, 64) == 64);
    std::vector<float> muted_out(128, 1.0f);
    assert(df_cubeb_stream_drain_ring(f32_stream, muted_out.data(), muted_out.size() * sizeof(float))
           == 128u * sizeof(float));
    assert(muted_out[0] == 0.0f && muted_out[1] == 0.0f);

    uint64_t pos = 0u;
    assert(df_cubeb_stream_get_position(f32_stream, &pos) == 0 && pos == 320u);
    assert(df_cubeb_stream_stop(f32_stream) == 0);
    assert(df_cubeb_stream_get_state(f32_stream) == DF_CUBEB_STATE_STOPPED);
    df_cubeb_stream_destroy(f32_stream);

    // S16LE mono stream verification
    df_cubeb_stream_params_t s16_params{DF_CUBEB_SAMPLE_S16LE, 48000u, 1u};
    AudioToneGen s16_gen{0u, DF_CUBEB_STATE_STOPPED};
    df_cubeb_stream_t* s16_stream = nullptr;
    assert(df_cubeb_stream_init(
        actx, &s16_stream, "media-s16", &s16_params, 256u, tone_s16_cb, audio_state_cb, &s16_gen
    ) == 0);
    assert(df_cubeb_stream_start(s16_stream) == 0);
    assert(df_cubeb_stream_set_volume(s16_stream, 0.5f) == 0);
    assert(df_cubeb_stream_pump(s16_stream, 128) == 128);
    std::vector<int16_t> s16_out(128, 0);
    assert(df_cubeb_stream_drain_ring(s16_stream, s16_out.data(), s16_out.size() * sizeof(int16_t))
           == 128u * sizeof(int16_t));
    assert(s16_out[0] == 5000);
    df_cubeb_stream_destroy(s16_stream);
    df_cubeb_destroy(actx);

    std::puts("[dinoforge-firefox] ALL DfWindowHandle + WebRender-Loom + AppShell + cubeb + W^X tests PASSED!");
    return 0;
}
