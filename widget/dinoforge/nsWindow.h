#pragma once
/*
 * ports/firefox/widget/dinoforge/nsWindow.h
 *
 * Native Mozilla Gecko `nsIWidget` / `nsWindow` implementation for DinoForgeOS.
 * Binds Gecko window lifecycle, WebRender-on-Loom presentation, mouse/wheel/touch/keyboard
 * events, IME/Swype composition (`WidgetCompositionEvent`), physical keyboard OSK
 * suppression, OSK keyboard avoidance, and HiDPI resize/DPI changes directly to
 * DinoForgeOS's `DfWindowHandle`.
 *
 * Zero GTK3, X11, Wayland, or DBus dependencies.
 */
#include "CompositorWidgetDinoforge.h"

#include <stddef.h>
#include <stdint.h>
#include <string>

namespace mozilla::widget::dinoforge {

enum class InputKind : uint32_t {
    None         = 0,
    KeyChar      = 1,
    KeyEnter     = 2,
    KeyBackspace = 3,
    MouseMove    = 4,
    MouseButton  = 5,
    TouchDown    = 6,
    TouchMove    = 7,
    TouchUp      = 8,
    TouchPinch   = 9,
    Resize       = 10,
    Focus        = 11,
    Close        = 12,
    OskHeight    = 13,
    Wheel        = 14,
    ImePreedit   = 15,
    ImeCommit    = 16,
    DpiChange    = 17,
};

struct InputRect {
    uint32_t x{0};
    uint32_t y{0};
    uint32_t w{0};
    uint32_t h{0};
};

struct GeckoInputEvent {
    InputKind kind{InputKind::None};
    uint32_t  x_or_char{0};
    uint32_t  y_or_pressed{0};
    int32_t   delta_x{0};
    int32_t   delta_y{0};
    bool      is_left_button{true};
    uint32_t  mods{0};
    uint64_t  timestamp_ns{0};
    char      text_utf8[64]{};
    uint32_t  text_len{0};
};

using WindowEventObserver = void (*)(const GeckoInputEvent& ev, void* user_data);

/// Native DinoForgeOS `nsWindow` counterpart bound directly to a `DfWindowHandle`.
class DinoforgeWindow {
public:
    DinoforgeWindow(
        uint32_t width,
        uint32_t height,
        uint32_t layer_id,
        LoomTargetIsa target_isa = LoomTargetIsa::AmdRdna35
    );

    bool AttachHandle(const DfWindowHandle& handle);
    bool Create(uint32_t form_factor = DF_FORM_DESKTOP, const char* title = nullptr);
    bool SetTitle(const char* title);
    void Resize(uint32_t width, uint32_t height);
    void ApplyDpiChange(uint32_t scale_milli);

    /// Drains all queued `DfWindowEvent`s from DinoForgeOS's shell event channel.
    uint32_t PollShellEvents() noexcept;

    bool DispatchInput(const GeckoInputEvent& ev) noexcept;
    bool FlushToCompositor() noexcept { return mSurface.PresentFrame(); }

    void SetEventObserver(WindowEventObserver observer, void* user_data) noexcept {
        mObserver = observer;
        mObserverData = user_data;
    }

    /// Reports the currently focused HTML/chrome text input rect for OSK avoidance.
    void SetFocusedInputRect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) noexcept;

    /// Dedicated software OSK dismiss action (`AGENTS.md` Rule 8 `Hide` button).
    void HideOsk() noexcept;

    uint32_t Width() const noexcept { return mSurface.Desc().width; }
    uint32_t Height() const noexcept { return mSurface.Desc().height; }
    uint32_t ScaleMilli() const noexcept { return mSurface.Desc().scale_milli; }
    float    Dpi() const noexcept {
        return 96.0f * (static_cast<float>(ScaleMilli()) / 1000.0f);
    }
    uint32_t FormFactor() const noexcept { return mSurface.Desc().form_factor; }

    uint32_t CursorX() const noexcept { return mCursorX; }
    uint32_t CursorY() const noexcept { return mCursorY; }
    uint32_t MouseButtonsMask() const noexcept { return mMouseButtonsMask; }
    int32_t  ScrollDeltaX() const noexcept { return mScrollDeltaX; }
    int32_t  ScrollDeltaY() const noexcept { return mScrollDeltaY; }
    uint32_t WheelEvents() const noexcept { return mWheelEvents; }

    uint32_t EventsDispatched() const noexcept { return mEventsDispatched; }
    uint32_t LastKeyChar() const noexcept { return mLastKeyChar; }
    uint32_t HardwareKeyCount() const noexcept { return mHardwareKeyCount; }
    uint32_t TouchStrokePoints() const noexcept { return mTouchStrokePoints; }
    uint32_t PinchScaleMilli() const noexcept { return mPinchScaleMilli; }

    uint32_t OskHeightPx() const noexcept {
        return (mOskVisible && !mOskSuppressed) ? mRawOskHeightPx : 0u;
    }
    bool     IsOskVisible() const noexcept { return mOskVisible && !mOskSuppressed; }
    bool     IsOskSuppressed() const noexcept { return mOskSuppressed; }
    bool     IsHardwareKeyboardActive() const noexcept { return mHardwareKeyboardActive; }
    uint32_t EffectiveViewportHeight() const noexcept {
        const uint32_t osk = OskHeightPx();
        return (osk < mSurface.Desc().height) ? (mSurface.Desc().height - osk) : 0u;
    }
    uint32_t OskAvoidanceScrollOffsetY() const noexcept;

    bool IsComposing() const noexcept { return mComposing; }
    const std::string& PreeditText() const noexcept { return mPreeditText; }
    const std::string& CommittedText() const noexcept { return mCommittedText; }
    uint32_t ImePreeditCount() const noexcept { return mImePreeditCount; }
    uint32_t ImeCommitCount() const noexcept { return mImeCommitCount; }

    bool IsFocused() const noexcept { return mFocused; }
    bool IsCloseRequested() const noexcept { return mCloseRequested; }
    uint32_t ResizeCount() const noexcept { return mResizeCount; }
    uint32_t DpiChangeCount() const noexcept { return mDpiChangeCount; }

    WebRenderLoomSurface& Surface() noexcept { return mSurface; }
    const WebRenderLoomSurface& Surface() const noexcept { return mSurface; }

private:
    WebRenderLoomSurface mSurface;
    uint32_t             mCursorX;
    uint32_t             mCursorY;
    uint32_t             mMouseButtonsMask;
    int32_t              mScrollDeltaX;
    int32_t              mScrollDeltaY;
    uint32_t             mWheelEvents;
    uint32_t             mEventsDispatched;
    uint32_t             mLastKeyChar;
    uint32_t             mHardwareKeyCount;
    uint32_t             mTouchStrokePoints;
    uint32_t             mPinchScaleMilli;
    uint32_t             mRawOskHeightPx;
    bool                 mOskVisible;
    bool                 mOskSuppressed;
    bool                 mHardwareKeyboardActive;
    InputRect            mFocusedInputRect;
    bool                 mComposing;
    std::string          mPreeditText;
    std::string          mCommittedText;
    uint32_t             mImePreeditCount;
    uint32_t             mImeCommitCount;
    bool                 mFocused;
    bool                 mCloseRequested;
    uint32_t             mResizeCount;
    uint32_t             mDpiChangeCount;
    WindowEventObserver  mObserver;
    void*                mObserverData;
};

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "nsBaseWidget.h"

class nsWindow final : public nsBaseWidget {
public:
    nsWindow();

    NS_INLINE_DECL_REFCOUNTING_INHERITED(nsWindow, nsBaseWidget)

    void* GetNativeData(uint32_t aDataType) override;

    [[nodiscard]] nsresult Create(
        nsIWidget* aParent,
        nsNativeWidget aNativeParent,
        const LayoutDeviceIntRect& aRect,
        mozilla::widget::InitData* aInitData = nullptr) override;
    using nsBaseWidget::Create;

    already_AddRefed<nsIWidget> CreateChild(
        const LayoutDeviceIntRect& aRect,
        mozilla::widget::InitData* aInitData = nullptr,
        bool aForceUseIWidgetParent = false) override;

    nsIWidget* GetTopLevelWidget() override;
    void GetCompositorWidgetInitData(
        mozilla::widget::CompositorWidgetInitData* aInitData) override;

    void Destroy() override;
    void Show(bool aState) override;
    bool IsVisible() const override { return mVisible; }
    void Move(double aX, double aY) override;
    void Resize(double aWidth, double aHeight, bool aRepaint) override;
    void Resize(double aX, double aY, double aWidth, double aHeight,
                bool aRepaint) override;
    nsSizeMode SizeMode() override { return mSizeMode; }
    void SetSizeMode(nsSizeMode aMode) override;
    void Enable(bool aState) override { mEnabled = aState; }
    bool IsEnabled() const override { return mEnabled; }
    void SetFocus(Raise, mozilla::dom::CallerType aCallerType) override;
    void Invalidate(const LayoutDeviceIntRect& aRect) override;
    nsresult SetTitle(const nsAString& aTitle) override;
    LayoutDeviceIntPoint WidgetToScreenOffset() override;
    float GetDPI() override { return mNativeWindow.Dpi(); }
    mozilla::DesktopToLayoutDeviceScale GetDesktopToDeviceScale() override;
    double GetDefaultScaleInternal() override;

    void SetInputContext(const InputContext& aContext,
                         const InputContextAction& aAction) override;
    InputContext GetInputContext() override { return mInputContext; }

    nsresult DispatchEvent(mozilla::WidgetGUIEvent* aEvent,
                           nsEventStatus& aStatus) override;

    mozilla::widget::dinoforge::DinoforgeWindow& NativeWindow() noexcept {
        return mNativeWindow;
    }

    static void OnNativeInputEvent(
        const mozilla::widget::dinoforge::GeckoInputEvent& aEv,
        void* aUserData);

protected:
    ~nsWindow() override;

    void DispatchGeckoInput(const mozilla::widget::dinoforge::GeckoInputEvent& aEv);

    mozilla::widget::dinoforge::DinoforgeWindow mNativeWindow;
    bool                                        mEnabled{true};
    bool                                        mVisible{false};
    bool                                        mDestroyed{false};
    nsIWidget*                                  mTopLevel{nullptr};
    nsSizeMode                                  mSizeMode{nsSizeMode_Normal};
    InputContext                                mInputContext;
};
#endif
