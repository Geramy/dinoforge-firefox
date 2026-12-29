/*
 * ports/firefox/widget/dinoforge/nsWindow.cpp
 *
 * Implements DinoForgeOS's `DinoforgeWindow` (and upstream Gecko `nsWindow` when
 * `MOZILLA_INTERNAL_API` is defined), routing `DfWindowHandle` events into Gecko
 * mouse, wheel, keyboard, touch, IME/Swype composition, OSK avoidance, and HiDPI
 * resize/DPI-change events.
 */
#include "nsWindow.h"

#include <algorithm>
#include <cstring>

namespace mozilla::widget::dinoforge {

namespace {

InputKind translate_win_event_kind(uint32_t kind) noexcept {
    switch (kind) {
        case DF_WIN_EV_KEY_CHAR:      return InputKind::KeyChar;
        case DF_WIN_EV_KEY_ENTER:     return InputKind::KeyEnter;
        case DF_WIN_EV_KEY_BACKSPACE: return InputKind::KeyBackspace;
        case DF_WIN_EV_MOUSE_MOVE:    return InputKind::MouseMove;
        case DF_WIN_EV_MOUSE_BUTTON:  return InputKind::MouseButton;
        case DF_WIN_EV_TOUCH_DOWN:    return InputKind::TouchDown;
        case DF_WIN_EV_TOUCH_MOVE:    return InputKind::TouchMove;
        case DF_WIN_EV_TOUCH_UP:      return InputKind::TouchUp;
        case DF_WIN_EV_TOUCH_PINCH:   return InputKind::TouchPinch;
        case DF_WIN_EV_RESIZE:        return InputKind::Resize;
        case DF_WIN_EV_FOCUS:         return InputKind::Focus;
        case DF_WIN_EV_CLOSE:         return InputKind::Close;
        case DF_WIN_EV_OSK_HEIGHT:    return InputKind::OskHeight;
        case DF_WIN_EV_WHEEL:         return InputKind::Wheel;
        case DF_WIN_EV_IME_PREEDIT:   return InputKind::ImePreedit;
        case DF_WIN_EV_IME_COMMIT:    return InputKind::ImeCommit;
        case DF_WIN_EV_DPI_CHANGE:    return InputKind::DpiChange;
        default:                      return InputKind::None;
    }
}

void append_codepoint_utf8(std::string& dst, uint32_t cp) {
    if (cp == 0u) return;
    if (cp < 0x80u) {
        dst.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        dst.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        dst.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        dst.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        dst.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        dst.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        dst.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
        dst.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        dst.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        dst.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

} // namespace

DinoforgeWindow::DinoforgeWindow(
    uint32_t width,
    uint32_t height,
    uint32_t layer_id,
    LoomTargetIsa target_isa
)
    : mSurface(width, height, layer_id, target_isa),
      mCursorX(0),
      mCursorY(0),
      mMouseButtonsMask(0),
      mScrollDeltaX(0),
      mScrollDeltaY(0),
      mWheelEvents(0),
      mEventsDispatched(0),
      mLastKeyChar(0),
      mHardwareKeyCount(0),
      mTouchStrokePoints(0),
      mPinchScaleMilli(1000),
      mRawOskHeightPx(0),
      mOskVisible(false),
      mOskSuppressed(false),
      mHardwareKeyboardActive(false),
      mFocusedInputRect{},
      mComposing(false),
      mImePreeditCount(0),
      mImeCommitCount(0),
      mFocused(true),
      mCloseRequested(false),
      mResizeCount(0),
      mDpiChangeCount(0),
      mObserver(nullptr),
      mObserverData(nullptr) {}

bool DinoforgeWindow::AttachHandle(const DfWindowHandle& handle) {
    return mSurface.AttachHandle(handle);
}

bool DinoforgeWindow::Create(uint32_t form_factor, const char* title) {
    return mSurface.AllocateBackbuffer(form_factor, title);
}

bool DinoforgeWindow::SetTitle(const char* title) {
    if (!mSurface.IsAttached()) return false;
    return df_window_set_title(&mSurface.Handle(), title ? title : "") == 0;
}

void DinoforgeWindow::Resize(uint32_t width, uint32_t height) {
    if (width == 0u || height == 0u) return;
    if (mSurface.UpdateGeometry(width, height, 0u)) {
        mResizeCount++;
    }
}

void DinoforgeWindow::ApplyDpiChange(uint32_t scale_milli) {
    if (scale_milli == 0u) return;
    if (mSurface.UpdateGeometry(mSurface.Desc().width, mSurface.Desc().height, scale_milli)) {
        mDpiChangeCount++;
    }
}

void DinoforgeWindow::SetFocusedInputRect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) noexcept {
    mFocusedInputRect = InputRect{x, y, w, h};
}

void DinoforgeWindow::HideOsk() noexcept {
    mOskVisible = false;
    mRawOskHeightPx = 0u;
    if (mSurface.IsAttached()) {
        mSurface.MarkDamage(0u, 0u, mSurface.Desc().width, mSurface.Desc().height);
    }
}

uint32_t DinoforgeWindow::OskAvoidanceScrollOffsetY() const noexcept {
    const uint32_t viewport_h = EffectiveViewportHeight();
    if (!IsOskVisible() || viewport_h == 0u || mFocusedInputRect.h == 0u) {
        return 0u;
    }
    const uint32_t focus_bottom = mFocusedInputRect.y + mFocusedInputRect.h;
    const uint32_t margin = 12u;
    if (focus_bottom + margin > viewport_h) {
        return (focus_bottom + margin) - viewport_h;
    }
    return 0u;
}

uint32_t DinoforgeWindow::PollShellEvents() noexcept {
    if (!mSurface.IsAttached()) return 0u;

    uint32_t count = 0u;
    DfWindowEvent raw{};
    while (df_window_poll_event(&mSurface.Handle(), &raw) > 0) {
        GeckoInputEvent ev{};
        ev.kind = translate_win_event_kind(raw.kind);
        ev.x_or_char = raw.a;
        ev.y_or_pressed = raw.b;
        if (raw.kind == DF_WIN_EV_WHEEL) {
            ev.delta_x = static_cast<int32_t>(raw.a);
            ev.delta_y = static_cast<int32_t>(raw.b);
        }
        ev.is_left_button = (raw.kind == DF_WIN_EV_MOUSE_BUTTON) ? (raw.a == 0u) : true;
        ev.mods = raw.mods;
        ev.timestamp_ns = raw.timestamp_ns;
        if (DispatchInput(ev)) {
            count++;
        }
    }
    return count;
}

bool DinoforgeWindow::DispatchInput(const GeckoInputEvent& ev) noexcept {
    if (ev.kind == InputKind::None) return false;

    switch (ev.kind) {
        case InputKind::MouseMove:
            mCursorX = ev.x_or_char;
            mCursorY = ev.y_or_pressed;
            break;
        case InputKind::MouseButton: {
            const uint32_t bit = ev.is_left_button ? 1u : 2u;
            if (ev.y_or_pressed != 0u) {
                mMouseButtonsMask |= bit;
            } else {
                mMouseButtonsMask &= ~bit;
            }
            break;
        }
        case InputKind::Wheel:
            mScrollDeltaX += ev.delta_x;
            mScrollDeltaY += ev.delta_y;
            mWheelEvents++;
            break;
        case InputKind::TouchDown:
            mCursorX = ev.x_or_char;
            mCursorY = ev.y_or_pressed;
            mTouchStrokePoints = 1u;
            mHardwareKeyboardActive = false;
            mOskSuppressed = false;
            break;
        case InputKind::TouchMove:
            mCursorX = ev.x_or_char;
            mCursorY = ev.y_or_pressed;
            mTouchStrokePoints++;
            break;
        case InputKind::TouchUp:
            mCursorX = ev.x_or_char;
            mCursorY = ev.y_or_pressed;
            break;
        case InputKind::TouchPinch:
            mPinchScaleMilli = (ev.x_or_char != 0u) ? ev.x_or_char : 1000u;
            break;
        case InputKind::KeyChar:
            mLastKeyChar = ev.x_or_char;
            if ((ev.mods & DF_WIN_MOD_SWYPE) != 0u) {
                mHardwareKeyboardActive = false;
                mOskSuppressed = false;
                if (ev.x_or_char == ' ') {
                    if (mComposing) {
                        mCommittedText += mPreeditText;
                        mCommittedText.push_back(' ');
                        mPreeditText.clear();
                        mComposing = false;
                        mImeCommitCount++;
                    } else {
                        mCommittedText.push_back(' ');
                        mImeCommitCount++;
                    }
                } else {
                    mComposing = true;
                    append_codepoint_utf8(mPreeditText, ev.x_or_char);
                    mImePreeditCount++;
                }
            } else {
                /* Physical HID keyboard delivers keystrokes -> suppress software OSK */
                mHardwareKeyboardActive = true;
                mOskSuppressed = true;
                mOskVisible = false;
                mHardwareKeyCount++;
                append_codepoint_utf8(mCommittedText, ev.x_or_char);
            }
            break;
        case InputKind::KeyEnter:
            mLastKeyChar = '\n';
            if ((ev.mods & DF_WIN_MOD_SWYPE) != 0u) {
                if (!mPreeditText.empty()) {
                    mCommittedText += mPreeditText;
                    mPreeditText.clear();
                    mComposing = false;
                    mImeCommitCount++;
                }
            } else {
                mHardwareKeyboardActive = true;
                mOskSuppressed = true;
                mOskVisible = false;
                mHardwareKeyCount++;
            }
            break;
        case InputKind::KeyBackspace:
            mLastKeyChar = '\b';
            if ((ev.mods & DF_WIN_MOD_SWYPE) != 0u && !mPreeditText.empty()) {
                mPreeditText.pop_back();
                if (mPreeditText.empty()) mComposing = false;
            } else {
                if ((ev.mods & DF_WIN_MOD_SWYPE) == 0u) {
                    mHardwareKeyboardActive = true;
                    mOskSuppressed = true;
                    mOskVisible = false;
                    mHardwareKeyCount++;
                }
                if (!mCommittedText.empty()) {
                    mCommittedText.pop_back();
                }
            }
            break;
        case InputKind::ImePreedit:
            mHardwareKeyboardActive = false;
            mOskSuppressed = false;
            mComposing = true;
            if (ev.text_len > 0u) {
                const size_t n = std::min<size_t>(ev.text_len, sizeof(ev.text_utf8));
                mPreeditText.assign(ev.text_utf8, n);
            } else if (ev.x_or_char != 0u) {
                mPreeditText.clear();
                append_codepoint_utf8(mPreeditText, ev.x_or_char);
            }
            mImePreeditCount++;
            break;
        case InputKind::ImeCommit:
            mHardwareKeyboardActive = false;
            mOskSuppressed = false;
            mComposing = false;
            if (ev.text_len > 0u) {
                const size_t n = std::min<size_t>(ev.text_len, sizeof(ev.text_utf8));
                mCommittedText.append(ev.text_utf8, n);
            } else if (!mPreeditText.empty()) {
                mCommittedText += mPreeditText;
            } else if (ev.x_or_char != 0u) {
                append_codepoint_utf8(mCommittedText, ev.x_or_char);
            }
            mPreeditText.clear();
            mImeCommitCount++;
            break;
        case InputKind::Resize:
            Resize(ev.x_or_char, ev.y_or_pressed);
            break;
        case InputKind::DpiChange:
            ApplyDpiChange(ev.x_or_char);
            break;
        case InputKind::Focus:
            mFocused = (ev.x_or_char != 0u);
            break;
        case InputKind::OskHeight:
            mRawOskHeightPx = ev.x_or_char;
            if (ev.x_or_char == 0u) {
                mOskVisible = false;
            } else if (!mHardwareKeyboardActive) {
                mOskVisible = true;
                mOskSuppressed = false;
            } else {
                mOskVisible = false;
                mOskSuppressed = true;
            }
            mSurface.MarkDamage(0u, 0u, mSurface.Desc().width, mSurface.Desc().height);
            break;
        case InputKind::Close:
            mCloseRequested = true;
            break;
        case InputKind::None:
            break;
    }

    mEventsDispatched++;
    if (mObserver) {
        mObserver(ev, mObserverData);
    }
    return true;
}

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "BasicEvents.h"
#include "MouseEvents.h"
#include "TextEvents.h"
#include "TouchEvents.h"
#include "mozilla/TextEventDispatcher.h"
#include "mozilla/dom/MouseEventBinding.h"
#include "mozilla/dom/WheelEventBinding.h"
#include "mozilla/widget/HeadlessWidgetTypes.h"
#include "mozilla/widget/PlatformWidgetTypes.h"
#include "nsIWidgetListener.h"

using namespace mozilla;
using namespace mozilla::widget;

/* static */
already_AddRefed<nsIWidget> nsIWidget::CreateTopLevelWindow() {
    nsCOMPtr<nsIWidget> widget = new nsWindow();
    return widget.forget();
}

/* static */
already_AddRefed<nsIWidget> nsIWidget::CreateChildWindow() {
    nsCOMPtr<nsIWidget> widget = new nsWindow();
    return widget.forget();
}

nsWindow::nsWindow()
    : mNativeWindow(1280u, 800u, 2u, dinoforge::LoomTargetIsa::AmdRdna35) {}

nsWindow::~nsWindow() {
    Destroy();
}

void* nsWindow::GetNativeData(uint32_t aDataType) {
    if (aDataType == NS_NATIVE_WINDOW || aDataType == NS_NATIVE_WIDGET) {
        return const_cast<DfWindowHandle*>(&mNativeWindow.Surface().Handle());
    }
    return nullptr;
}

nsresult nsWindow::Create(
    nsIWidget* aParent,
    nsNativeWidget aNativeParent,
    const LayoutDeviceIntRect& aRect,
    InitData* aInitData) {
    (void)aNativeParent;
    BaseCreate(nullptr, aInitData);
    mBounds = aRect;
    mTopLevel = aParent ? aParent->GetTopLevelWidget() : this;

    const uint32_t w = static_cast<uint32_t>(std::max(64, aRect.Width()));
    const uint32_t h = static_cast<uint32_t>(std::max(64, aRect.Height()));
    mNativeWindow.Resize(w, h);
    mNativeWindow.SetEventObserver(&nsWindow::OnNativeInputEvent, this);
    if (!aParent && !mNativeWindow.Create(DF_FORM_DESKTOP, "Firefox")) {
        return NS_ERROR_FAILURE;
    }
    return NS_OK;
}

already_AddRefed<nsIWidget> nsWindow::CreateChild(
    const LayoutDeviceIntRect& aRect,
    InitData* aInitData,
    bool aForceUseIWidgetParent) {
    (void)aForceUseIWidgetParent;
    nsCOMPtr<nsIWidget> child = new nsWindow();
    if (NS_FAILED(child->Create(this, nullptr, aRect, aInitData))) {
        return nullptr;
    }
    return child.forget();
}

nsIWidget* nsWindow::GetTopLevelWidget() {
    return mTopLevel ? mTopLevel : this;
}

void nsWindow::GetCompositorWidgetInitData(CompositorWidgetInitData* aInitData) {
    *aInitData = HeadlessCompositorWidgetInitData(GetClientSize());
}

void nsWindow::Destroy() {
    if (mDestroyed) return;
    mDestroyed = true;
    mNativeWindow.SetEventObserver(nullptr, nullptr);
    mNativeWindow.Surface().Detach();
    nsBaseWidget::OnDestroy();
    nsBaseWidget::Destroy();
}

void nsWindow::Show(bool aState) {
    mVisible = aState;
    if (mVisible) {
        mNativeWindow.Surface().MarkDamage(0u, 0u, mNativeWindow.Width(), mNativeWindow.Height());
        mNativeWindow.FlushToCompositor();
    }
}

void nsWindow::Move(double aX, double aY) {
    mBounds.MoveTo(NSToIntRound(aX), NSToIntRound(aY));
    NotifyWindowMoved(aX, aY);
}

void nsWindow::Resize(double aWidth, double aHeight, bool aRepaint) {
    const int32_t w = std::max(1, NSToIntRound(aWidth));
    const int32_t h = std::max(1, NSToIntRound(aHeight));
    mBounds.SizeTo(LayoutDeviceIntSize(w, h));
    mNativeWindow.Resize(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
    if (mWidgetListener) {
        mWidgetListener->WindowResized(this, w, h);
    }
    if (mAttachedWidgetListener) {
        mAttachedWidgetListener->WindowResized(this, w, h);
    }
    if (aRepaint) {
        mNativeWindow.FlushToCompositor();
    }
}

void nsWindow::Resize(double aX, double aY, double aWidth, double aHeight, bool aRepaint) {
    Move(aX, aY);
    Resize(aWidth, aHeight, aRepaint);
}

void nsWindow::SetSizeMode(nsSizeMode aMode) {
    mSizeMode = aMode;
}

void nsWindow::SetFocus(Raise aRaise, dom::CallerType aCallerType) {
    (void)aRaise;
    (void)aCallerType;
    if (mWidgetListener) {
        mWidgetListener->WindowActivated();
    }
}

void nsWindow::Invalidate(const LayoutDeviceIntRect& aRect) {
    mNativeWindow.Surface().MarkDamage(
        static_cast<uint32_t>(std::max(0, aRect.X())),
        static_cast<uint32_t>(std::max(0, aRect.Y())),
        static_cast<uint32_t>(std::max(0, aRect.Width())),
        static_cast<uint32_t>(std::max(0, aRect.Height()))
    );
}

nsresult nsWindow::SetTitle(const nsAString& aTitle) {
    NS_ConvertUTF16toUTF8 utf8(aTitle);
    mNativeWindow.SetTitle(utf8.get());
    return NS_OK;
}

LayoutDeviceIntPoint nsWindow::WidgetToScreenOffset() {
    return mTopLevel ? mTopLevel->GetBounds().TopLeft() : mBounds.TopLeft();
}

DesktopToLayoutDeviceScale nsWindow::GetDesktopToDeviceScale() {
    return DesktopToLayoutDeviceScale(static_cast<double>(mNativeWindow.ScaleMilli()) / 1000.0);
}

double nsWindow::GetDefaultScaleInternal() {
    return static_cast<double>(mNativeWindow.ScaleMilli()) / 1000.0;
}

void nsWindow::SetInputContext(const InputContext& aContext,
                               const InputContextAction& aAction) {
    mInputContext = aContext;
    (void)aAction;
}

nsresult nsWindow::DispatchEvent(WidgetGUIEvent* aEvent, nsEventStatus& aStatus) {
    aStatus = nsEventStatus_eIgnore;
    if (mAttachedWidgetListener) {
        aStatus = mAttachedWidgetListener->HandleEvent(aEvent, mUseAttachedEvents);
    } else if (mWidgetListener) {
        aStatus = mWidgetListener->HandleEvent(aEvent, mUseAttachedEvents);
    }
    return NS_OK;
}

/* static */
void nsWindow::OnNativeInputEvent(
    const dinoforge::GeckoInputEvent& aEv,
    void* aUserData) {
    auto* self = static_cast<nsWindow*>(aUserData);
    if (self && !self->mDestroyed) {
        self->DispatchGeckoInput(aEv);
    }
}

void nsWindow::DispatchGeckoInput(const dinoforge::GeckoInputEvent& aEv) {
    using dinoforge::InputKind;
    switch (aEv.kind) {
        case InputKind::MouseMove:
        case InputKind::MouseButton: {
            const EventMessage msg = (aEv.kind == InputKind::MouseMove)
                ? eMouseMove
                : ((aEv.y_or_pressed != 0u) ? eMouseDown : eMouseUp);
            WidgetMouseEvent event(true, msg, this, WidgetMouseEvent::eReal);
            event.mRefPoint = LayoutDeviceIntPoint(
                static_cast<int32_t>(mNativeWindow.CursorX()),
                static_cast<int32_t>(mNativeWindow.CursorY())
            );
            if (aEv.kind == InputKind::MouseButton) {
                event.mButton = aEv.is_left_button
                    ? MouseButton::ePrimary
                    : MouseButton::eSecondary;
            }
            event.mButtons = static_cast<int16_t>(mNativeWindow.MouseButtonsMask());
            DispatchInputEvent(&event);
            break;
        }
        case InputKind::Wheel: {
            WidgetWheelEvent wheel(true, eWheel, this);
            wheel.mRefPoint = LayoutDeviceIntPoint(
                static_cast<int32_t>(mNativeWindow.CursorX()),
                static_cast<int32_t>(mNativeWindow.CursorY())
            );
            wheel.mDeltaMode = dom::WheelEvent_Binding::DOM_DELTA_PIXEL;
            wheel.mDeltaX = static_cast<double>(aEv.delta_x);
            wheel.mDeltaY = static_cast<double>(aEv.delta_y);
            DispatchInputEvent(&wheel);
            break;
        }
        case InputKind::KeyChar:
        case InputKind::KeyEnter:
        case InputKind::KeyBackspace: {
            if ((aEv.mods & DF_WIN_MOD_SWYPE) != 0u) {
                WidgetCompositionEvent comp(true, eCompositionChange, this);
                NS_ConvertUTF8toUTF16 utf16(mNativeWindow.PreeditText().c_str());
                comp.mData = utf16;
                DispatchInputEvent(&comp);
                break;
            }
            WidgetKeyboardEvent down(true, eKeyDown, this);
            down.mKeyCode = (aEv.kind == InputKind::KeyEnter)
                ? NS_VK_RETURN
                : ((aEv.kind == InputKind::KeyBackspace) ? NS_VK_BACK : aEv.x_or_char);
            DispatchInputEvent(&down);
            WidgetKeyboardEvent up(true, eKeyUp, this);
            up.mKeyCode = down.mKeyCode;
            DispatchInputEvent(&up);
            break;
        }
        case InputKind::ImePreedit: {
            WidgetCompositionEvent comp(true, eCompositionChange, this);
            NS_ConvertUTF8toUTF16 utf16(mNativeWindow.PreeditText().c_str());
            comp.mData = utf16;
            DispatchInputEvent(&comp);
            break;
        }
        case InputKind::ImeCommit: {
            WidgetCompositionEvent commit(true, eCompositionCommit, this);
            NS_ConvertUTF8toUTF16 utf16(mNativeWindow.CommittedText().c_str());
            commit.mData = utf16;
            DispatchInputEvent(&commit);
            break;
        }
        case InputKind::TouchDown:
        case InputKind::TouchMove:
        case InputKind::TouchUp: {
            const EventMessage tmsg = (aEv.kind == InputKind::TouchDown)
                ? eTouchStart
                : ((aEv.kind == InputKind::TouchMove) ? eTouchMove : eTouchEnd);
            WidgetTouchEvent touch(true, tmsg, this);
            touch.mInputSource = dom::MouseEvent_Binding::MOZ_SOURCE_TOUCH;
            DispatchInputEvent(&touch);
            break;
        }
        case InputKind::Resize:
            Resize(static_cast<double>(aEv.x_or_char),
                   static_cast<double>(aEv.y_or_pressed),
                   true);
            break;
        case InputKind::Focus:
            if (mWidgetListener) {
                if (aEv.x_or_char != 0u) {
                    mWidgetListener->WindowActivated();
                } else {
                    mWidgetListener->WindowDeactivated();
                }
            }
            break;
        case InputKind::Close:
            if (mWidgetListener) {
                mWidgetListener->RequestWindowClose(this);
            }
            break;
        default:
            break;
    }
}
#endif
