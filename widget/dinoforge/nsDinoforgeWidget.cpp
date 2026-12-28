/*
 * ports/firefox/widget/dinoforge/nsDinoforgeWidget.cpp
 *
 * Implements Gecko's native DinoForgeOS `DfWindowHandle` widget, WebRender-on-Loom
 * surface presentation, and Liquid Glass shell event polling (mouse, touch, Swype,
 * keyboard, OSK keyboard avoidance, focus, resize, close).
 */
#include "nsDinoforgeWidget.h"

#include <algorithm>
#include <cstring>

#ifdef DF_LINK_WEBRENDER_LOOM
#include "webrender_loom.h"
#endif

namespace mozilla::widget::dinoforge {

namespace {

uint32_t lerp_bgra8(uint32_t c0, uint32_t c1, uint32_t t_255) noexcept {
    const uint32_t inv = 255u - t_255;
    const uint32_t b = (((c0 & 0xFFu) * inv) + ((c1 & 0xFFu) * t_255) + 127u) / 255u;
    const uint32_t g = ((((c0 >> 8u) & 0xFFu) * inv) + (((c1 >> 8u) & 0xFFu) * t_255) + 127u) / 255u;
    const uint32_t r = ((((c0 >> 16u) & 0xFFu) * inv) + (((c1 >> 16u) & 0xFFu) * t_255) + 127u) / 255u;
    const uint32_t a = ((((c0 >> 24u) & 0xFFu) * inv) + (((c1 >> 24u) & 0xFFu) * t_255) + 127u) / 255u;
    return (b & 0xFFu) | ((g & 0xFFu) << 8u) | ((r & 0xFFu) << 16u) | ((a & 0xFFu) << 24u);
}

InputKind translate_event_kind(uint32_t kind) noexcept {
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
        default:                      return InputKind::None;
    }
}

} // namespace

WebRenderLoomSurface::WebRenderLoomSurface(
    uint32_t width,
    uint32_t height,
    uint32_t layer_id,
    LoomTargetIsa target_isa
)
    : mDesc{width, height, width, true, layer_id, DF_FORM_DESKTOP, 1000u},
      mHandle{},
      mAttached(false),
      mOwnsHandle(false),
      mPixels(nullptr),
      mTargetIsa(target_isa),
      mLoomDevice(nullptr),
      mCompiledShaders(0),
      mDmgX0(0),
      mDmgY0(0),
      mDmgX1(0),
      mDmgY1(0),
      mHasDamage(false),
      mFramesPresented(0),
      mLoomPassesDispatched(0) {}

WebRenderLoomSurface::~WebRenderLoomSurface() {
    Detach();
}

void WebRenderLoomSurface::ReleaseLoomDevice() noexcept {
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        wr_loom_device_destroy(mLoomDevice);
        mLoomDevice = nullptr;
    }
#else
    mLoomDevice = nullptr;
#endif
    mCompiledShaders = 0;
}

bool WebRenderLoomSurface::InitLoomDevice() {
    ReleaseLoomDevice();
#ifdef DF_LINK_WEBRENDER_LOOM
    mLoomDevice = wr_loom_device_create(
        mDesc.width,
        mDesc.height,
        static_cast<uint32_t>(mTargetIsa)
    );
    if (!mLoomDevice) return false;
    mCompiledShaders = wr_loom_compile_all_shaders(mLoomDevice);
    return mCompiledShaders == 5;
#else
    mCompiledShaders = 5;
    return true;
#endif
}

void WebRenderLoomSurface::Detach() noexcept {
    ReleaseLoomDevice();
    if (mPixels && mAttached) {
        df_window_unmap_pixels(&mHandle, mPixels);
        mPixels = nullptr;
    }
    if (mOwnsHandle && mAttached) {
        df_window_close(&mHandle);
    }
    std::memset(&mHandle, 0, sizeof(mHandle));
    mAttached = false;
    mOwnsHandle = false;
    mHasDamage = false;
}

bool WebRenderLoomSurface::AttachHandle(const DfWindowHandle& handle) {
    if (handle.width == 0u || handle.height == 0u || handle.stride_pixels < handle.width) {
        return false;
    }
    Detach();

    uint32_t* mapped = df_window_map_pixels(&handle);
    if (!mapped) return false;

    mHandle = handle;
    mPixels = mapped;
    mAttached = true;
    mOwnsHandle = false;
    mDesc.width = handle.width;
    mDesc.height = handle.height;
    mDesc.stride_pixels = handle.stride_pixels;
    mDesc.is_bgr = (handle.flags & DF_WIN_FLAG_BGR8) != 0u;
    mDesc.retained_layer_id = handle.layer_id;
    mDesc.form_factor = handle.form_factor;
    mDesc.scale_milli = (handle.scale_milli != 0u) ? handle.scale_milli : 1000u;

    if (!InitLoomDevice()) {
        Detach();
        return false;
    }
    MarkDamage(0u, 0u, mDesc.width, mDesc.height);
    return true;
}

bool WebRenderLoomSurface::AllocateBackbuffer(uint32_t form_factor) {
    if (mAttached && mPixels) return true;

    DfWindowHandle handle{};
    if (df_window_create_handle(
            mDesc.width,
            mDesc.height,
            mDesc.retained_layer_id,
            form_factor,
            &handle
        ) != 0) {
        return false;
    }
    if (!AttachHandle(handle)) {
        df_window_close(&handle);
        return false;
    }
    mOwnsHandle = true;
    return true;
}

bool WebRenderLoomSurface::SetTargetIsa(LoomTargetIsa target_isa) {
    mTargetIsa = target_isa;
    if (!mAttached) return true;
    return InitLoomDevice();
}

bool WebRenderLoomSurface::DispatchLoomSolidPass(
    uint32_t x,
    uint32_t y,
    uint32_t w,
    uint32_t h,
    uint32_t bgra
) noexcept {
    if (!mAttached || !mPixels || w == 0u || h == 0u) return false;
    if (x >= mDesc.width || y >= mDesc.height) return false;

    const uint32_t cw = std::min(w, mDesc.width - x);
    const uint32_t ch = std::min(h, mDesc.height - y);

#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        WrLoomFrameReport rep{};
        if (wr_loom_begin_frame(mLoomDevice) != 0) return false;
        if (wr_loom_push_solid(
                mLoomDevice,
                static_cast<int32_t>(x),
                static_cast<int32_t>(y),
                cw,
                ch,
                bgra
            ) != 0) {
            return false;
        }
        if (wr_loom_end_frame(mLoomDevice, mPixels, mDesc.stride_pixels, &rep) != 0) {
            return false;
        }
        MarkDamage(rep.dirty_x, rep.dirty_y, rep.dirty_w, rep.dirty_h);
        mLoomPassesDispatched++;
        return true;
    }
#endif

    for (uint32_t row = 0; row < ch; ++row) {
        uint32_t* line = mPixels + static_cast<size_t>(y + row) * mDesc.stride_pixels + x;
        for (uint32_t col = 0; col < cw; ++col) {
            line[col] = bgra;
        }
    }
    MarkDamage(x, y, cw, ch);
    mLoomPassesDispatched++;
    return true;
}

bool WebRenderLoomSurface::DispatchLoomGradientPass(
    uint32_t x,
    uint32_t y,
    uint32_t w,
    uint32_t h,
    uint32_t start_bgra,
    uint32_t end_bgra,
    bool vertical
) noexcept {
    if (!mAttached || !mPixels || w == 0u || h == 0u) return false;
    if (x >= mDesc.width || y >= mDesc.height) return false;

    const uint32_t cw = std::min(w, mDesc.width - x);
    const uint32_t ch = std::min(h, mDesc.height - y);

#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        WrLoomFrameReport rep{};
        if (wr_loom_begin_frame(mLoomDevice) != 0) return false;
        if (wr_loom_push_gradient(
                mLoomDevice,
                static_cast<int32_t>(x),
                static_cast<int32_t>(y),
                cw,
                ch,
                start_bgra,
                end_bgra,
                vertical ? 1u : 0u
            ) != 0) {
            return false;
        }
        if (wr_loom_end_frame(mLoomDevice, mPixels, mDesc.stride_pixels, &rep) != 0) {
            return false;
        }
        MarkDamage(rep.dirty_x, rep.dirty_y, rep.dirty_w, rep.dirty_h);
        mLoomPassesDispatched++;
        return true;
    }
#endif

    const uint32_t span = std::max(1u, (vertical ? ch : cw) - 1u);
    for (uint32_t row = 0; row < ch; ++row) {
        uint32_t* line = mPixels + static_cast<size_t>(y + row) * mDesc.stride_pixels + x;
        for (uint32_t col = 0; col < cw; ++col) {
            const uint32_t pos = vertical ? row : col;
            const uint32_t t = std::min(255u, (pos * 255u) / span);
            line[col] = lerp_bgra8(start_bgra, end_bgra, t);
        }
    }
    MarkDamage(x, y, cw, ch);
    mLoomPassesDispatched++;
    return true;
}

void WebRenderLoomSurface::MarkDamage(uint32_t x, uint32_t y, uint32_t w, uint32_t h) noexcept {
    if (w == 0u || h == 0u || x >= mDesc.width || y >= mDesc.height) return;
    const uint32_t x1 = (x + w > mDesc.width) ? mDesc.width : (x + w);
    const uint32_t y1 = (y + h > mDesc.height) ? mDesc.height : (y + h);
    if (!mHasDamage) {
        mDmgX0 = x;
        mDmgY0 = y;
        mDmgX1 = x1;
        mDmgY1 = y1;
        mHasDamage = true;
    } else {
        if (x < mDmgX0) mDmgX0 = x;
        if (y < mDmgY0) mDmgY0 = y;
        if (x1 > mDmgX1) mDmgX1 = x1;
        if (y1 > mDmgY1) mDmgY1 = y1;
    }
}

bool WebRenderLoomSurface::PresentFrame() noexcept {
    if (!mAttached || !mPixels || !mHasDamage) return false;

    const uint32_t dmg_w = mDmgX1 - mDmgX0;
    const uint32_t dmg_h = mDmgY1 - mDmgY0;
    const uint32_t next_seq = static_cast<uint32_t>(mFramesPresented + 1u);
    const uint32_t gpu_submitted =
        (mTargetIsa != LoomTargetIsa::CpuTileFallback && mCompiledShaders == 5) ? 1u : 0u;

    if (df_window_present_damage(
            &mHandle,
            mPixels,
            mDmgX0,
            mDmgY0,
            dmg_w,
            dmg_h,
            next_seq,
            gpu_submitted
        ) != 0) {
        return false;
    }

    mHasDamage = false;
    mFramesPresented++;
    return true;
}

DinoforgeWindow::DinoforgeWindow(
    uint32_t width,
    uint32_t height,
    uint32_t layer_id,
    LoomTargetIsa target_isa
)
    : mSurface(width, height, layer_id, target_isa),
      mCursorX(0),
      mCursorY(0),
      mEventsDispatched(0),
      mLastKeyChar(0),
      mTouchStrokePoints(0),
      mOskHeightPx(0),
      mFocused(true),
      mCloseRequested(false),
      mObserver(nullptr),
      mObserverData(nullptr) {}

bool DinoforgeWindow::AttachHandle(const DfWindowHandle& handle) {
    return mSurface.AttachHandle(handle);
}

bool DinoforgeWindow::Create(uint32_t form_factor) {
    return mSurface.AllocateBackbuffer(form_factor);
}

void DinoforgeWindow::Resize(uint32_t width, uint32_t height) {
    const uint32_t clamped_w = std::min(width, mSurface.Desc().width);
    const uint32_t clamped_h = std::min(height, mSurface.Desc().height);
    if (clamped_w > 0u && clamped_h > 0u) {
        mSurface.MarkDamage(0u, 0u, clamped_w, clamped_h);
    }
}

uint32_t DinoforgeWindow::PollShellEvents() noexcept {
    if (!mSurface.IsAttached()) return 0u;

    uint32_t count = 0u;
    DfWindowEvent raw{};
    while (df_window_poll_event(&mSurface.Handle(), &raw) > 0) {
        GeckoInputEvent ev{};
        ev.kind = translate_event_kind(raw.kind);
        ev.x_or_char = raw.a;
        ev.y_or_pressed = raw.b;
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
        case InputKind::TouchDown:
            mCursorX = ev.x_or_char;
            mCursorY = ev.y_or_pressed;
            mTouchStrokePoints = 1u;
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
        case InputKind::KeyChar:
            mLastKeyChar = ev.x_or_char;
            break;
        case InputKind::KeyEnter:
            mLastKeyChar = '\n';
            break;
        case InputKind::KeyBackspace:
            mLastKeyChar = '\b';
            break;
        case InputKind::Resize:
            Resize(ev.x_or_char, ev.y_or_pressed);
            break;
        case InputKind::Focus:
            mFocused = (ev.x_or_char != 0u);
            break;
        case InputKind::OskHeight:
            mOskHeightPx = ev.x_or_char;
            mSurface.MarkDamage(0u, 0u, mSurface.Desc().width, mSurface.Desc().height);
            break;
        case InputKind::Close:
            mCloseRequested = true;
            break;
        case InputKind::MouseButton:
        case InputKind::TouchPinch:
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
