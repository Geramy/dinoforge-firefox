#pragma once
/*
 * ports/firefox/widget/dinoforge/nsLookAndFeel.h
 *
 * DinoForgeOS Liquid Glass LookAndFeel & Boot-Resolved Form Factor metrics.
 * Per `AGENTS.md` Rule 8, form factor (`desktop` / `tablet` / `phone`) is resolved
 * strictly from boot/machine profile (`/config/devices.toml` / `DfWindowHandle::form_factor`)
 * with zero runtime form-factor switcher.
 */
#include "CompositorWidgetDinoforge.h"

#include <stdint.h>

namespace mozilla::widget::dinoforge {

struct LiquidGlassPalette {
    uint32_t window_bg_rgba;
    uint32_t window_text_rgba;
    uint32_t glass_panel_rgba;
    uint32_t glass_border_rgba;
    uint32_t field_bg_rgba;
    uint32_t field_text_rgba;
    uint32_t accent_rgba;
    uint32_t accent_text_rgba;
    uint32_t button_face_rgba;
    uint32_t button_text_rgba;
    uint32_t titlebar_radius_px;
    uint32_t scrollbar_size_px;
};

class DinoforgeLookAndFeel {
public:
    DinoforgeLookAndFeel();

    /// Resolves boot-time form factor (`0=Desktop, 1=Tablet, 2=Phone`) from `config/devices.toml`
    /// or attached `DfWindowHandle` (never exposed as a runtime switcher).
    uint32_t BootFormFactor() const noexcept { return mBootFormFactor; }
    void BindBootFormFactor(uint32_t form_factor) noexcept;

    bool IsDarkSchemePreferred() const noexcept { return mDarkPreferred; }
    void SetDarkSchemePreferred(bool dark) noexcept { mDarkPreferred = dark; }

    LiquidGlassPalette Palette(bool dark) const noexcept;
    bool TouchSupported() const noexcept { return mBootFormFactor != DF_FORM_DESKTOP; }
    bool UseOverlayScrollbars() const noexcept { return true; }
    int32_t CaretBlinkTimeMs() const noexcept { return 530; }

private:
    uint32_t mBootFormFactor;
    bool     mDarkPreferred;
};

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "nsXPLookAndFeel.h"

class nsLookAndFeel final : public nsXPLookAndFeel {
public:
    nsLookAndFeel();
    ~nsLookAndFeel() override = default;

    void NativeInit() final;
    void RefreshImpl() override;
    nsresult NativeGetInt(IntID aID, int32_t& aResult) override;
    nsresult NativeGetFloat(FloatID aID, float& aResult) override;
    nsresult NativeGetColor(ColorID aID, ColorScheme aScheme, nscolor& aResult) override;
    bool NativeGetFont(FontID aID, nsString& aFontName, gfxFontStyle& aFontStyle) override;

    char16_t GetPasswordCharacterImpl() override;
    bool GetEchoPasswordImpl() override;
    bool GetDefaultDrawInTitlebar() override { return true; }

private:
    mozilla::widget::dinoforge::DinoforgeLookAndFeel mTheme;
};
#endif
