/*
 * ports/firefox/widget/dinoforge/nsLookAndFeel.cpp
 *
 * Implements Liquid Glass dark/light palette metrics and boot-resolved form factor
 * for Gecko's `nsLookAndFeel` on DinoForgeOS.
 */
#include "nsLookAndFeel.h"

#include <cstring>

#if defined(__dinoforge__) && !defined(DF_STANDALONE_SHIM) && !defined(DF_HOST_TEST)
#include <dinoforge/abi.h>
#define DF_LAF_USE_SYSCALLS 1
#endif

namespace mozilla::widget::dinoforge {

namespace {

uint32_t read_boot_form_factor() noexcept {
#ifdef DF_LAF_USE_SYSCALLS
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
    if (n > 0) {
        if (std::strstr(buf, "form_factor = \"phone\"") != nullptr) return DF_FORM_PHONE;
        if (std::strstr(buf, "form_factor = \"tablet\"") != nullptr) return DF_FORM_TABLET;
    }
#endif
    return DF_FORM_DESKTOP;
}

} // namespace

DinoforgeLookAndFeel::DinoforgeLookAndFeel()
    : mBootFormFactor(read_boot_form_factor()),
      mDarkPreferred(true) {}

void DinoforgeLookAndFeel::BindBootFormFactor(uint32_t form_factor) noexcept {
    if (form_factor <= DF_FORM_PHONE) {
        mBootFormFactor = form_factor;
    }
}

LiquidGlassPalette DinoforgeLookAndFeel::Palette(bool dark) const noexcept {
    if (dark) {
        return LiquidGlassPalette{
            0x0C1528FFu, /* window_bg: deep obsidian glass */
            0xF8FAFCFFu, /* window_text: crisp slate white */
            0x0F172ADEu, /* glass_panel: translucent frosted glass */
            0xFFFFFF18u, /* glass_border: subtle specular rim */
            0x111C33FFu, /* field_bg */
            0xF8FAFCFFu, /* field_text */
            0x38BDF8FFu, /* accent: DinoForge cyan */
            0x06101FFFu, /* accent_text */
            0x1E293BFFu, /* button_face */
            0xE2E8F0FFu, /* button_text */
            20u,         /* titlebar_radius_px */
            10u,         /* scrollbar_size_px */
        };
    }
    return LiquidGlassPalette{
        0xF1F5F9FFu, /* window_bg: frosted daylight */
        0x0F172AFFu, /* window_text */
        0xFFFFFFDCu, /* glass_panel */
        0x0F172A18u, /* glass_border */
        0xFFFFFFFFu, /* field_bg */
        0x0F172AFFu, /* field_text */
        0x0284C7FFu, /* accent */
        0xFFFFFFFFu, /* accent_text */
        0xE2E8F0FFu, /* button_face */
        0x0F172AFFu, /* button_text */
        20u,         /* titlebar_radius_px */
        10u,         /* scrollbar_size_px */
    };
}

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "gfxFont.h"
#include "gfxFontConstants.h"
#include "mozilla/FontPropertyTypes.h"
#include "nsStyleConsts.h"

using namespace mozilla;

namespace {

inline nscolor rgba_to_nscolor(uint32_t rgba) noexcept {
    const uint8_t r = static_cast<uint8_t>((rgba >> 24u) & 0xFFu);
    const uint8_t g = static_cast<uint8_t>((rgba >> 16u) & 0xFFu);
    const uint8_t b = static_cast<uint8_t>((rgba >> 8u) & 0xFFu);
    const uint8_t a = static_cast<uint8_t>(rgba & 0xFFu);
    return NS_RGBA(r, g, b, a);
}

} // namespace

nsLookAndFeel::nsLookAndFeel() = default;

void nsLookAndFeel::NativeInit() {}

void nsLookAndFeel::RefreshImpl() {
    nsXPLookAndFeel::RefreshImpl();
}

nsresult nsLookAndFeel::NativeGetColor(ColorID aID, ColorScheme aScheme, nscolor& aResult) {
    const bool dark = (aScheme == ColorScheme::Dark);
    const auto pal = mTheme.Palette(dark);

    switch (aID) {
        case ColorID::Window:
        case ColorID::Windowframe:
        case ColorID::MozDialog:
        case ColorID::Appworkspace:
            aResult = rgba_to_nscolor(pal.window_bg_rgba);
            return NS_OK;
        case ColorID::Windowtext:
        case ColorID::MozDialogtext:
        case ColorID::Menutext:
        case ColorID::Infotext:
        case ColorID::Captiontext:
            aResult = rgba_to_nscolor(pal.window_text_rgba);
            return NS_OK;
        case ColorID::Field:
        case ColorID::MozCombobox:
            aResult = rgba_to_nscolor(pal.field_bg_rgba);
            return NS_OK;
        case ColorID::Fieldtext:
        case ColorID::MozComboboxtext:
            aResult = rgba_to_nscolor(pal.field_text_rgba);
            return NS_OK;
        case ColorID::Buttonface:
        case ColorID::MozButtonhoverface:
        case ColorID::Threedface:
            aResult = rgba_to_nscolor(pal.button_face_rgba);
            return NS_OK;
        case ColorID::Buttontext:
        case ColorID::MozButtonhovertext:
            aResult = rgba_to_nscolor(pal.button_text_rgba);
            return NS_OK;
        case ColorID::Highlight:
        case ColorID::Selecteditem:
        case ColorID::Accentcolor:
            aResult = rgba_to_nscolor(pal.accent_rgba);
            return NS_OK;
        case ColorID::Highlighttext:
        case ColorID::Selecteditemtext:
        case ColorID::Accentcolortext:
            aResult = rgba_to_nscolor(pal.accent_text_rgba);
            return NS_OK;
        case ColorID::Menu:
        case ColorID::Infobackground:
            aResult = rgba_to_nscolor(pal.glass_panel_rgba);
            return NS_OK;
        case ColorID::Activeborder:
        case ColorID::Buttonhighlight:
            aResult = rgba_to_nscolor(pal.glass_border_rgba);
            return NS_OK;
        default:
            aResult = GetStandinForNativeColor(aID, aScheme);
            return NS_OK;
    }
}

nsresult nsLookAndFeel::NativeGetInt(IntID aID, int32_t& aResult) {
    const auto pal = mTheme.Palette(mTheme.IsDarkSchemePreferred());
    switch (aID) {
        case IntID::CaretBlinkTime:
            aResult = mTheme.CaretBlinkTimeMs();
            return NS_OK;
        case IntID::CaretWidth:
            aResult = 2;
            return NS_OK;
        case IntID::SelectTextfieldsOnKeyFocus:
            aResult = 1;
            return NS_OK;
        case IntID::UseOverlayScrollbars:
        case IntID::AllowOverlayScrollbarsOverlap:
            aResult = mTheme.UseOverlayScrollbars() ? 1 : 0;
            return NS_OK;
        case IntID::SystemScrollbarSize:
            aResult = static_cast<int32_t>(pal.scrollbar_size_px);
            return NS_OK;
        case IntID::TitlebarRadius:
            aResult = static_cast<int32_t>(pal.titlebar_radius_px);
            return NS_OK;
        case IntID::SystemUsesDarkTheme:
            aResult = mTheme.IsDarkSchemePreferred() ? 1 : 0;
            return NS_OK;
        case IntID::TouchDeviceSupportPresent:
            aResult = mTheme.TouchSupported() ? 1 : 0;
            return NS_OK;
        case IntID::PrimaryPointerCapabilities:
        case IntID::AllPointerCapabilities:
            aResult = mTheme.TouchSupported() ? 1 /* Coarse */ : (2 | 4) /* Fine | Hover */;
            return NS_OK;
        case IntID::DragThresholdX:
        case IntID::DragThresholdY:
            aResult = 4;
            return NS_OK;
        case IntID::ScrollArrowStyle:
            aResult = eScrollArrow_None;
            return NS_OK;
        case IntID::ScrollButtonLeftMouseButtonAction:
            aResult = 0;
            return NS_OK;
        case IntID::ScrollButtonMiddleMouseButtonAction:
        case IntID::ScrollButtonRightMouseButtonAction:
            aResult = 3;
            return NS_OK;
        case IntID::WindowsAccentColorInTitlebar:
            return NS_ERROR_NOT_IMPLEMENTED;
        default:
            return NS_ERROR_FAILURE;
    }
}

nsresult nsLookAndFeel::NativeGetFloat(FloatID aID, float& aResult) {
    switch (aID) {
        case FloatID::IMEUnderlineRelativeSize:
            aResult = 1.0f;
            return NS_OK;
        case FloatID::CaretAspectRatio:
            aResult = 0.0f;
            return NS_OK;
        default:
            return NS_ERROR_FAILURE;
    }
}

bool nsLookAndFeel::NativeGetFont(FontID aID, nsString& aFontName, gfxFontStyle& aFontStyle) {
    aFontName.AssignLiteral("sans-serif");
    aFontStyle.style = FontSlantStyle::Normal();
    aFontStyle.weight = FontWeight::Normal();
    aFontStyle.stretch = FontStretch::Normal();
    aFontStyle.size = (mTheme.BootFormFactor() == dinoforge::DF_FORM_PHONE) ? 14.0f : 13.0f;
    aFontStyle.systemFont = true;
    (void)aID;
    return true;
}

char16_t nsLookAndFeel::GetPasswordCharacterImpl() {
    return 0x2022;
}

bool nsLookAndFeel::GetEchoPasswordImpl() {
    return false;
}
#endif
