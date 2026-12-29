/*
 * ports/firefox/tests/test_widget_qemu.cpp
 *
 * Live QEMU C++20 verification binary for DinoForgeOS Gecko `widget/dinoforge/`:
 *  - Dynamically linked against musl (`libc.so`), LLVM `libc++` (`libc++.so.1`),
 *    `libc++abi.so.1`, `libunwind.so.1`, and `/lib/ld-dino.so`.
 *  - Links `widget/dinoforge/` C++20 sources + `runtime/sdk/libdino/src/window_client.c`
 *    + `libwebrender_loom.a` (all 14 `.loom` shaders compiled via `wr_loom_compile_full_shaders()`).
 *  - Connects to `/services/sessiond` (`/run/loom-compositor.sock`), opens a real
 *    `DfWindowHandle`, renders WebRender-on-Loom frames into shared `surface_vmo`,
 *    drives `nsDinoforgeAppShell` on `df_epoll` + `df_eventfd` + `event_channel`
 *    (zero busy-spin), processes live QMP mouse click, keyboard typing, and
 *    maximize/resize events from `sessiond`, plus verifies wheel scroll, IME/Swype
 *    commit, HW keyboard OSK suppression, OSK avoidance, clipboard UTF-8 set/get,
 *    and HiDPI DPI scaling.
 */
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "CompositorWidgetDinoforge.h"
#include "nsAppShell.h"
#include "nsClipboard.h"
#include "nsLookAndFeel.h"
#include "nsScreenManager.h"
#include "nsWindow.h"

using namespace mozilla::widget::dinoforge;

namespace {

struct LiveProbe {
    uint32_t mouse_moves{0};
    uint32_t mouse_clicks{0};
    uint32_t key_chars{0};
    uint32_t key_enters{0};
    uint32_t resizes{0};
    std::string typed;
};

void on_window_event(const GeckoInputEvent& ev, void* user_data) {
    auto* probe = static_cast<LiveProbe*>(user_data);
    switch (ev.kind) {
        case InputKind::MouseMove:
            probe->mouse_moves++;
            break;
        case InputKind::MouseButton:
            if (ev.y_or_pressed != 0u) {
                probe->mouse_clicks++;
            }
            break;
        case InputKind::KeyChar:
            probe->key_chars++;
            if (ev.x_or_char >= 0x20u && ev.x_or_char < 0x7Fu) {
                probe->typed.push_back(static_cast<char>(ev.x_or_char));
            }
            break;
        case InputKind::KeyEnter:
            probe->key_enters++;
            break;
        case InputKind::Resize:
            probe->resizes++;
            break;
        default:
            break;
    }
}

bool render_browser_frame(DinoforgeWindow& win, const std::string& url_text, bool clicked) {
    auto& surf = win.Surface();
    const uint32_t w = win.Width();
    const uint32_t h = win.Height();
    if (!surf.BeginFrame()) return false;
    if (!surf.PushClear(0xFF0C1528u)) return false;
    if (!surf.PushGradient(0, 0, w, 56u, 0xFF162442u, 0xFF0F1B33u, true)) return false;
    if (!surf.PushBoxShadow(16, 10, w > 32u ? w - 32u : 32u, 36u, 10u, 6u, 0x80000000u, false)) {
        return false;
    }
    if (!surf.PushRoundedRect(16, 10, w > 32u ? w - 32u : 32u, 36u, 10u, 0xFF1E293Bu)) {
        return false;
    }
    if (!surf.PushTextRun(28, 22, 2u, 0xFFF8FAFCu, url_text.c_str(), static_cast<uint32_t>(url_text.size()))) {
        return false;
    }
    const uint32_t card_color = clicked ? 0xFF38BDF8u : 0xFF34D399u;
    if (!surf.PushRoundedRect(24, 76, w > 48u ? w - 48u : 48u, h > 100u ? h - 100u : 40u, 14u, 0xFF13203Au)) {
        return false;
    }
    if (!surf.PushQuad(40, 96, 180u, 48u, card_color, true)) return false;
    if (!surf.PushOpacity(40, 156, 220u, 36u, 180u, 0xFF7C3AEDu)) return false;
    if (!surf.EndFrame()) return false;
    return win.FlushToCompositor();
}

void appshell_wakeup_task(void* arg) {
    auto* count = static_cast<int*>(arg);
    (*count)++;
}

} // namespace

int main() {
    std::printf("[widget-qemu] Starting DinoForgeOS widget/dinoforge QEMU E2E suite\n");
    std::fflush(stdout);

    /* 1. ScreenManager & LookAndFeel verification */
    DinoforgeScreenInfo screen_info;
    assert(screen_info.Width() >= 640u && screen_info.Height() >= 400u);
    DinoforgeLookAndFeel laf;
    laf.BindBootFormFactor(screen_info.FormFactor());
    const auto dark_pal = laf.Palette(true);
    const auto light_pal = laf.Palette(false);
    assert(dark_pal.window_bg_rgba != light_pal.window_bg_rgba);
    assert(dark_pal.titlebar_radius_px == 20u);
    std::printf(
        "[widget-qemu] 1/5 Screen=%ux%u scale_milli=%u form=%u dpi=%.1f\n",
        screen_info.Width(),
        screen_info.Height(),
        screen_info.ScaleMilli(),
        screen_info.FormFactor(),
        static_cast<double>(screen_info.Dpi())
    );
    std::fflush(stdout);

    /* 2. Open real DfWindowHandle via sessiond + compile all 14 WebRender-Loom shaders */
    DinoforgeWindow win(640u, 400u, 2u, LoomTargetIsa::AmdRdna35);
    if (!win.Create(screen_info.FormFactor(), "Firefox Gecko-Loom")) {
        std::fprintf(stderr, "[widget-qemu] FAIL: win.Create() failed\n");
        return 1;
    }
    assert(win.Surface().IsAttached());
    assert(win.Surface().Pixels() != nullptr);
    assert(win.Surface().CompiledShaderCount() == 14);
    assert(win.SetTitle("Firefox - DinoForgeOS"));

    LiveProbe probe{};
    win.SetEventObserver(on_window_event, &probe);

    assert(render_browser_frame(win, "https://dinoforge.os", false));
    const uint32_t crc_initial = win.Surface().FrameChecksumCrc32c();
    assert(crc_initial != 0u);
    assert(win.Surface().FramesPresented() == 1u);
    std::printf(
        "[widget-qemu] 2/5 Window wid=%u layer=%u shaders=%d crc0=0x%08X\n",
        win.Surface().Handle().window_id,
        win.Surface().Handle().layer_id,
        win.Surface().CompiledShaderCount(),
        crc_initial
    );
    std::fflush(stdout);

    /* 3. Attach to nsDinoforgeAppShell (df_epoll + df_eventfd + event_channel) */
    nsDinoforgeAppShell shell;
    assert(shell.Init());
    assert(shell.AttachWindow(&win));

    int task_runs = 0;
    assert(shell.PostTask(appshell_wakeup_task, &task_runs));
    const uint32_t first_pump = shell.ProcessNextNativeEvent(200);
    assert(first_pump >= 1u && task_runs == 1);

    std::printf("[widget-qemu] READY wid=%u\n", win.Surface().Handle().window_id);
    std::fflush(stdout);

    /* 4. Wait via blocking df_epoll_wait (zero busy-spin) for live QMP click + keys + resize */
    for (int iter = 0; iter < 450; ++iter) {
        shell.ProcessNextNativeEvent(100);
        if (probe.mouse_clicks > 0u && !probe.typed.empty() && probe.resizes > 0u) {
            break;
        }
    }

    assert(probe.mouse_clicks > 0u);
    assert(!probe.typed.empty());
    assert(probe.resizes > 0u);
    assert(win.IsHardwareKeyboardActive());
    assert(win.IsOskSuppressed());

    /* Re-render after live QMP events & resize, verifying frame pixel checksum changes */
    assert(render_browser_frame(win, std::string("https://") + probe.typed, true));
    const uint32_t crc_after_input = win.Surface().FrameChecksumCrc32c();
    assert(crc_after_input != 0u && crc_after_input != crc_initial);
    std::printf(
        "[widget-qemu] 3/5 Live QMP HID + epoll: clicks=%u keys=%u typed='%s' resizes=%u (%ux%u) crc1=0x%08X\n",
        probe.mouse_clicks,
        probe.key_chars,
        probe.typed.c_str(),
        probe.resizes,
        win.Width(),
        win.Height(),
        crc_after_input
    );
    std::fflush(stdout);

    /* 5. Verify Wheel scroll, IME/Swype preedit+commit, OSK avoidance, Clipboard, and HiDPI DPI */
    GeckoInputEvent wheel_ev{};
    wheel_ev.kind = InputKind::Wheel;
    wheel_ev.delta_y = -240;
    assert(win.DispatchInput(wheel_ev));
    assert(win.ScrollDeltaY() == -240 && win.WheelEvents() == 1u);

    GeckoInputEvent touch_ev{};
    touch_ev.kind = InputKind::TouchDown;
    touch_ev.x_or_char = 100u;
    touch_ev.y_or_pressed = 200u;
    assert(win.DispatchInput(touch_ev));

    GeckoInputEvent osk_ev{};
    osk_ev.kind = InputKind::OskHeight;
    osk_ev.x_or_char = 180u;
    osk_ev.y_or_pressed = 1u;
    assert(win.DispatchInput(osk_ev));
    win.SetFocusedInputRect(32u, win.Height() - 40u, 240u, 32u);
    assert(win.OskAvoidanceScrollOffsetY() > 0u);
    win.HideOsk();
    assert(win.OskHeightPx() == 0u);

    GeckoInputEvent preedit{};
    preedit.kind = InputKind::ImePreedit;
    std::memcpy(preedit.text_utf8, "geck", 4);
    preedit.text_len = 4u;
    assert(win.DispatchInput(preedit));
    assert(win.IsComposing());

    GeckoInputEvent commit{};
    commit.kind = InputKind::ImeCommit;
    std::memcpy(commit.text_utf8, "gecko", 5);
    commit.text_len = 5u;
    assert(win.DispatchInput(commit));
    assert(!win.IsComposing() && win.ImeCommitCount() == 1u);

    DinoforgeClipboard clip;
    assert(clip.SetText("DinoForge-Gecko-Clipboard-UTF8", 30));
    std::string clip_val;
    assert(clip.GetText(clip_val));
    assert(clip_val == "DinoForge-Gecko-Clipboard-UTF8");
    assert(clip.HasMatchingFlavor("text/unicode"));

    win.ApplyDpiChange(2000u);
    assert(win.ScaleMilli() == 2000u && std::fabs(win.Dpi() - 192.0f) < 0.1f);

    std::printf(
        "[widget-qemu] 4/5 Wheel=%d IME_commits=%u Clip='%s' HiDPI=%.1f\n",
        win.ScrollDeltaY(),
        win.ImeCommitCount(),
        clip_val.c_str(),
        static_cast<double>(win.Dpi())
    );
    std::printf("[widget-qemu] 5/5 WIDGET_QEMU_VERIFIED\n");
    std::fflush(stdout);

    /* Keep window alive briefly so QMP screendump captures the rendered live frame */
    shell.ProcessNextNativeEvent(1500);
    shell.Shutdown();
    win.Surface().Detach();
    return 0;
}
