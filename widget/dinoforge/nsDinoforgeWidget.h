#pragma once
/*
 * ports/firefox/widget/dinoforge/nsDinoforgeWidget.h
 *
 * Native Mozilla Gecko Platform Widget & WebRender-on-Loom Compositor Bridge for DinoForgeOS.
 * Binds Gecko's `nsIWidget` and WebRender presentation directly onto DinoForgeOS's
 * 2D Window Handle (`DfWindowHandle`), shared pixel VMO (`df_window_map_pixels`),
 * Loom GPU shaders (`webrender-loom`), and dirty-rect presentation (`df_window_present_damage`).
 *
 * Zero GTK3, X11, Wayland, OpenGL, or EGL dependencies.
 */
#include <stddef.h>
#include <stdint.h>

#if defined(__has_include)
#if __has_include(<dinoforge/window.h>)
#include <dinoforge/window.h>
#ifndef DF_WINDOW_H_DEFINED
#define DF_WINDOW_H_DEFINED 1
#endif
#endif
#endif

#ifndef DF_WINDOW_H_DEFINED
#define DF_WINDOW_H_DEFINED 1
#ifdef __cplusplus
extern "C" {
#endif

#define DF_WIN_FLAG_BGR8          (1u)
#define DF_WIN_FLAG_LOOM_GPU      (2u)
#define DF_WIN_FLAG_GLASS_CHROME  (4u)

#define DF_FORM_DESKTOP           (0u)
#define DF_FORM_TABLET            (1u)
#define DF_FORM_PHONE             (2u)

#define DF_WIN_EV_NONE            (0u)
#define DF_WIN_EV_KEY_CHAR        (1u)
#define DF_WIN_EV_KEY_ENTER       (2u)
#define DF_WIN_EV_KEY_BACKSPACE   (3u)
#define DF_WIN_EV_MOUSE_MOVE      (4u)
#define DF_WIN_EV_MOUSE_BUTTON    (5u)
#define DF_WIN_EV_TOUCH_DOWN      (6u)
#define DF_WIN_EV_TOUCH_MOVE      (7u)
#define DF_WIN_EV_TOUCH_UP        (8u)
#define DF_WIN_EV_TOUCH_PINCH     (9u)
#define DF_WIN_EV_RESIZE          (10u)
#define DF_WIN_EV_FOCUS           (11u)
#define DF_WIN_EV_CLOSE           (12u)
#define DF_WIN_EV_OSK_HEIGHT      (13u)

typedef struct DfWindowHandle {
    uint32_t window_id;
    uint32_t layer_id;
    uint32_t surface_vmo;
    uint32_t event_channel;
    uint32_t present_channel;
    uint32_t gpu_device_id;
    uint32_t width;
    uint32_t height;
    uint32_t stride_pixels;
    uint32_t scale_milli;
    uint32_t flags;
    uint32_t form_factor;
} DfWindowHandle;

typedef struct DfWindowEvent {
    uint32_t kind;
    uint32_t window_id;
    uint32_t a;
    uint32_t b;
    uint32_t mods;
    uint32_t _pad;
    uint64_t timestamp_ns;
} DfWindowEvent;

typedef struct DfWindowPresent {
    uint32_t window_id;
    uint32_t layer_id;
    uint32_t dmg_x;
    uint32_t dmg_y;
    uint32_t dmg_w;
    uint32_t dmg_h;
    uint32_t loom_gpu_submitted;
    uint32_t frame_seq;
} DfWindowPresent;

int       df_window_create_handle(uint32_t width, uint32_t height, uint32_t layer_id, uint32_t form_factor, DfWindowHandle* out_handle);
uint32_t* df_window_map_pixels(const DfWindowHandle* handle);
int       df_window_unmap_pixels(const DfWindowHandle* handle, uint32_t* pixels);
int       df_window_present_damage(const DfWindowHandle* handle, const uint32_t* pixels, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t frame_seq, uint32_t loom_gpu_submitted);
int       df_window_push_event(const DfWindowHandle* handle, const DfWindowEvent* ev);
int       df_window_poll_event(const DfWindowHandle* handle, DfWindowEvent* out_ev);
int       df_window_poll_present(const DfWindowHandle* handle, DfWindowPresent* out_present);
int       df_window_close(DfWindowHandle* handle);

#ifdef __cplusplus
}
#endif
#endif /* DF_WINDOW_H_DEFINED */

struct WrLoomDevice;

namespace mozilla::widget::dinoforge {

enum class LoomTargetIsa : uint32_t {
    CpuTileFallback    = 0,
    AmdRdna35          = 1,
    AppleM5Agx         = 2,
    QcomAdreno810      = 3,
    QcomAdreno830      = 4,
    NvidiaMaxwellGm20b = 5,
};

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
};

struct GeckoInputEvent {
    InputKind kind;
    uint32_t  x_or_char;
    uint32_t  y_or_pressed;
    bool      is_left_button;
    uint32_t  mods;
    uint64_t  timestamp_ns;
};

struct SurfaceDescriptor {
    uint32_t width;
    uint32_t height;
    uint32_t stride_pixels;
    bool     is_bgr;
    uint32_t retained_layer_id;
    uint32_t form_factor;
    uint32_t scale_milli;
};

/// Bridges Gecko WebRender BGRA8 tiles directly onto a DinoForgeOS `DfWindowHandle`,
/// mapping shared surface VMO pixels, dispatching Loom GPU shaders, and committing
/// dirty-rect damage via `df_window_present_damage`.
class WebRenderLoomSurface {
public:
    WebRenderLoomSurface(
        uint32_t width,
        uint32_t height,
        uint32_t layer_id,
        LoomTargetIsa target_isa = LoomTargetIsa::AmdRdna35
    );
    ~WebRenderLoomSurface();

    WebRenderLoomSurface(const WebRenderLoomSurface&) = delete;
    WebRenderLoomSurface& operator=(const WebRenderLoomSurface&) = delete;

    /// Binds this surface to an existing `DfWindowHandle` provided by DinoForgeOS `loom-ui`.
    bool AttachHandle(const DfWindowHandle& handle);

    /// Allocates and attaches a new `DfWindowHandle` surface (for standalone / headless tests).
    bool AllocateBackbuffer(uint32_t form_factor = DF_FORM_DESKTOP);

    /// Releases pixel mapping and closes handle if owned by this surface.
    void Detach() noexcept;

    bool IsAttached() const noexcept { return mAttached; }
    const DfWindowHandle& Handle() const noexcept { return mHandle; }
    uint32_t* Pixels() noexcept { return mPixels; }
    const uint32_t* Pixels() const noexcept { return mPixels; }
    const SurfaceDescriptor& Desc() const noexcept { return mDesc; }

    LoomTargetIsa TargetIsa() const noexcept { return mTargetIsa; }
    bool SetTargetIsa(LoomTargetIsa target_isa);
    int32_t CompiledShaderCount() const noexcept { return mCompiledShaders; }

    /// Dispatches a WebRender-on-Loom solid/gradient pass into the mapped BGRA8 surface
    /// and accumulates dirty tile damage.
    bool DispatchLoomSolidPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t bgra) noexcept;
    bool DispatchLoomGradientPass(
        uint32_t x,
        uint32_t y,
        uint32_t w,
        uint32_t h,
        uint32_t start_bgra,
        uint32_t end_bgra,
        bool vertical
    ) noexcept;

    /// Marks dirty tile rectangle `(x, y, w, h)` for zero-copy partial scanout.
    void MarkDamage(uint32_t x, uint32_t y, uint32_t w, uint32_t h) noexcept;

    /// Commits accumulated dirty damage to DinoForgeOS compositor via `df_window_present_damage`.
    bool PresentFrame() noexcept;

    uint64_t FramesPresented() const noexcept { return mFramesPresented; }
    uint64_t LoomPassesDispatched() const noexcept { return mLoomPassesDispatched; }
    bool HasPendingDamage() const noexcept { return mHasDamage; }

private:
    void ReleaseLoomDevice() noexcept;
    bool InitLoomDevice();

    SurfaceDescriptor mDesc;
    DfWindowHandle    mHandle;
    bool              mAttached;
    bool              mOwnsHandle;
    uint32_t*         mPixels;
    LoomTargetIsa     mTargetIsa;
    WrLoomDevice*     mLoomDevice;
    int32_t           mCompiledShaders;
    uint32_t          mDmgX0, mDmgY0, mDmgX1, mDmgY1;
    bool              mHasDamage;
    uint64_t          mFramesPresented;
    uint64_t          mLoomPassesDispatched;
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
    bool Create(uint32_t form_factor = DF_FORM_DESKTOP);
    void Resize(uint32_t width, uint32_t height);

    /// Drains all queued `DfWindowEvent`s from DinoForgeOS's shell event channel.
    uint32_t PollShellEvents() noexcept;

    bool DispatchInput(const GeckoInputEvent& ev) noexcept;
    bool FlushToCompositor() noexcept { return mSurface.PresentFrame(); }

    void SetEventObserver(WindowEventObserver observer, void* user_data) noexcept {
        mObserver = observer;
        mObserverData = user_data;
    }

    uint32_t CursorX() const noexcept { return mCursorX; }
    uint32_t CursorY() const noexcept { return mCursorY; }
    uint32_t EventsDispatched() const noexcept { return mEventsDispatched; }
    uint32_t LastKeyChar() const noexcept { return mLastKeyChar; }
    uint32_t TouchStrokePoints() const noexcept { return mTouchStrokePoints; }
    uint32_t OskHeightPx() const noexcept { return mOskHeightPx; }
    uint32_t EffectiveViewportHeight() const noexcept {
        return (mOskHeightPx < mSurface.Desc().height)
            ? (mSurface.Desc().height - mOskHeightPx)
            : 0u;
    }
    bool IsFocused() const noexcept { return mFocused; }
    bool IsCloseRequested() const noexcept { return mCloseRequested; }
    WebRenderLoomSurface& Surface() noexcept { return mSurface; }
    const WebRenderLoomSurface& Surface() const noexcept { return mSurface; }

private:
    WebRenderLoomSurface mSurface;
    uint32_t             mCursorX;
    uint32_t             mCursorY;
    uint32_t             mEventsDispatched;
    uint32_t             mLastKeyChar;
    uint32_t             mTouchStrokePoints;
    uint32_t             mOskHeightPx;
    bool                 mFocused;
    bool                 mCloseRequested;
    WindowEventObserver  mObserver;
    void*                mObserverData;
};

} // namespace mozilla::widget::dinoforge
