/*
 * ports/firefox/widget/dinoforge/nsScreenManager.cpp
 *
 * Implements DinoForgeOS display resolution, HiDPI scaling, and form-factor probing.
 */
#include "nsScreenManager.h"

#include <cstring>

#if defined(__dinoforge__) && !defined(DF_STANDALONE_SHIM) && !defined(DF_HOST_TEST)
#include <dinoforge/abi.h>
#define DF_SCREEN_USE_SYSCALLS 1
#endif

namespace mozilla::widget::dinoforge {

namespace {

uint32_t default_scale_for_form(uint32_t ff) noexcept {
    if (ff == DF_FORM_PHONE) return 2000u;
    if (ff == DF_FORM_TABLET) return 1500u;
    return 1000u;
}

float dpi_for_scale(uint32_t scale_milli) noexcept {
    const uint32_t s = (scale_milli != 0u) ? scale_milli : 1000u;
    return 96.0f * (static_cast<float>(s) / 1000.0f);
}

#ifdef DF_SCREEN_USE_SYSCALLS
struct KernelGfxInfoAbi {
    uint32_t width;
    uint32_t height;
    uint32_t pitch_pixels;
    uint32_t is_bgr;
    uint32_t backend_kind;
    uint32_t _pad;
    uint64_t fb_phys;
};

uint32_t probe_boot_form_factor_from_fs() noexcept {
    static const char path[] = "config/devices.toml";
    const df_ssize_t fd = df_syscall6(
        DF_SYS_FS_OPEN,
        reinterpret_cast<uint64_t>(path),
        sizeof(path) - 1u,
        DF_O_READ,
        0, 0, 0
    );
    if (fd < 0) return DF_FORM_DESKTOP;
    char buf[512]{};
    const df_ssize_t n = df_syscall6(
        DF_SYS_FS_READ,
        static_cast<uint64_t>(fd),
        reinterpret_cast<uint64_t>(buf),
        sizeof(buf) - 1u,
        0, 0, 0
    );
    df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(fd), 0, 0, 0, 0, 0);
    if (n <= 0) return DF_FORM_DESKTOP;
    if (std::strstr(buf, "form_factor = \"phone\"") != nullptr) return DF_FORM_PHONE;
    if (std::strstr(buf, "form_factor = \"tablet\"") != nullptr) return DF_FORM_TABLET;
    return DF_FORM_DESKTOP;
}
#endif

} // namespace

DinoforgeScreenInfo::DinoforgeScreenInfo()
    : mPrimary{1280u, 800u, 1000u, DF_FORM_DESKTOP, 24u, 96.0f} {
    RefreshFromSystem();
}

bool DinoforgeScreenInfo::RefreshFromSystem() {
#ifdef DF_SCREEN_USE_SYSCALLS
    KernelGfxInfoAbi info{};
    const df_ssize_t rc = df_syscall6(
        DF_SYS_GFX_INFO,
        reinterpret_cast<uint64_t>(&info),
        0, 0, 0, 0, 0
    );
    const uint32_t ff = probe_boot_form_factor_from_fs();
    mPrimary.form_factor = ff;
    mPrimary.scale_milli = default_scale_for_form(ff);
    mPrimary.dpi = dpi_for_scale(mPrimary.scale_milli);
    mPrimary.color_depth = 24u;
    if (rc == 0 && info.width >= 320u && info.height >= 200u) {
        mPrimary.width = info.width;
        mPrimary.height = info.height;
        return true;
    }
    return false;
#else
    mPrimary.width = 1280u;
    mPrimary.height = 800u;
    mPrimary.form_factor = DF_FORM_DESKTOP;
    mPrimary.scale_milli = 1000u;
    mPrimary.color_depth = 24u;
    mPrimary.dpi = 96.0f;
    return true;
#endif
}

void DinoforgeScreenInfo::UpdateFromHandle(const DfWindowHandle& handle) noexcept {
    if (handle.width > 0u && handle.height > 0u) {
        mPrimary.width = handle.width;
        mPrimary.height = handle.height;
    }
    mPrimary.form_factor = handle.form_factor;
    mPrimary.scale_milli = (handle.scale_milli != 0u)
        ? handle.scale_milli
        : default_scale_for_form(handle.form_factor);
    mPrimary.dpi = dpi_for_scale(mPrimary.scale_milli);
}

void DinoforgeScreenInfo::UpdateGeometry(uint32_t width, uint32_t height, uint32_t scale_milli) noexcept {
    if (width > 0u && height > 0u) {
        mPrimary.width = width;
        mPrimary.height = height;
    }
    if (scale_milli > 0u) {
        mPrimary.scale_milli = scale_milli;
        mPrimary.dpi = dpi_for_scale(scale_milli);
    }
}

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "mozilla/RefPtr.h"
#include "mozilla/widget/Screen.h"
#include "nsTArray.h"

namespace mozilla::widget {

DinoforgeScreenHelper::DinoforgeScreenHelper() {
    RefreshScreens();
}

/* static */
void DinoforgeScreenHelper::RefreshScreens() {
    dinoforge::DinoforgeScreenInfo info;
    const auto& m = info.Primary();
    LayoutDeviceIntRect rect(0, 0, static_cast<int32_t>(m.width), static_cast<int32_t>(m.height));
    DesktopToLayoutDeviceScale deskScale(info.CssToDeviceScale());
    CSSToLayoutDeviceScale cssScale(info.CssToDeviceScale());

    AutoTArray<RefPtr<Screen>, 1> screenList;
    auto screen = MakeRefPtr<Screen>(
        rect,
        rect,
        m.color_depth,
        m.color_depth,
        0,
        deskScale,
        cssScale,
        m.dpi,
        Screen::IsPseudoDisplay::No,
        Screen::IsHDR::No
    );
    screenList.AppendElement(screen.forget());
    ScreenManager::Refresh(std::move(screenList));
}

} // namespace mozilla::widget
#endif
