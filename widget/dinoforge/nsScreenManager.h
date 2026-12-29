#pragma once
/*
 * ports/firefox/widget/dinoforge/nsScreenManager.h
 *
 * DinoForgeOS Gecko ScreenManager / Display Metrics Helper.
 * Queries live display geometry & HiDPI scale from `DF_SYS_GFX_INFO`,
 * `DfWindowHandle`, and boot-compiled `[machine].form_factor`.
 */
#include "CompositorWidgetDinoforge.h"

#include <stdint.h>

namespace mozilla::widget::dinoforge {

struct DisplayMetrics {
    uint32_t width;
    uint32_t height;
    uint32_t scale_milli;
    uint32_t form_factor;
    uint32_t color_depth;
    float    dpi;
};

class DinoforgeScreenInfo {
public:
    DinoforgeScreenInfo();

    /// Queries live display metrics from kernel `DF_SYS_GFX_INFO` + `config/devices.toml`,
    /// falling back cleanly to 1280x800 desktop metrics on host tests.
    bool RefreshFromSystem();

    /// Updates metrics from a live `DfWindowHandle` issued by `sessiond`.
    void UpdateFromHandle(const DfWindowHandle& handle) noexcept;

    /// Updates geometry on live resize / HiDPI DPI change.
    void UpdateGeometry(uint32_t width, uint32_t height, uint32_t scale_milli) noexcept;

    const DisplayMetrics& Primary() const noexcept { return mPrimary; }
    uint32_t Width() const noexcept { return mPrimary.width; }
    uint32_t Height() const noexcept { return mPrimary.height; }
    uint32_t ScaleMilli() const noexcept { return mPrimary.scale_milli; }
    uint32_t FormFactor() const noexcept { return mPrimary.form_factor; }
    float    Dpi() const noexcept { return mPrimary.dpi; }
    double   CssToDeviceScale() const noexcept {
        return static_cast<double>(mPrimary.scale_milli) / 1000.0;
    }

private:
    DisplayMetrics mPrimary;
};

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "mozilla/widget/ScreenManager.h"

namespace mozilla::widget {

class DinoforgeScreenHelper final : public ScreenManager::Helper {
public:
    DinoforgeScreenHelper();
    ~DinoforgeScreenHelper() override = default;

    static void RefreshScreens();
};

} // namespace mozilla::widget
#endif
