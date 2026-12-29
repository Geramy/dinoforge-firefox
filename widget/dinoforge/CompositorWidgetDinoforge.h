#pragma once
/*
 * ports/firefox/widget/dinoforge/CompositorWidgetDinoforge.h
 *
 * WebRender-on-Loom CompositorWidget & DfWindowHandle surface bridge for DinoForgeOS.
 * Compiles cleanly both inside upstream `mozilla-central` (`MOZILLA_INTERNAL_API`)
 * and in standalone C++20 DinoForgeOS host/QEMU test harnesses.
 *
 * Zero GTK3, X11, Wayland, OpenGL, EGL, or DBus dependencies.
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

int       df_window_open(const char* title, uint32_t width, uint32_t height, uint32_t form_factor, DfWindowHandle* out_handle);
int       df_window_create_handle(uint32_t width, uint32_t height, uint32_t layer_id, uint32_t form_factor, DfWindowHandle* out_handle);
int       df_window_set_title(const DfWindowHandle* handle, const char* title);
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

#ifndef DF_WIN_EV_WHEEL
#define DF_WIN_EV_WHEEL           (14u)
#define DF_WIN_EV_IME_PREEDIT     (15u)
#define DF_WIN_EV_IME_COMMIT      (16u)
#define DF_WIN_EV_DPI_CHANGE      (17u)
#endif

#ifndef DF_WIN_MOD_SWYPE
#define DF_WIN_MOD_SHIFT          (1u << 0)
#define DF_WIN_MOD_CTRL           (1u << 1)
#define DF_WIN_MOD_ALT            (1u << 2)
#define DF_WIN_MOD_META           (1u << 3)
#define DF_WIN_MOD_SWYPE          (1u << 4)
#define DF_WIN_MOD_HW_KBD         (1u << 5)
#endif

struct WrLoomDevice;

namespace mozilla::widget::dinoforge {

enum class LoomTargetIsa : uint32_t {
    CpuTileFallback    = 0,
    AmdRdna35          = 1,
    AppleM5Agx         = 2,
    QcomAdreno810      = 3,
    QcomAdreno830      = 4,
    NvidiaMaxwellGm20b = 5,
    AmdRdna4           = 6,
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
/// mapping shared surface VMO pixels, compiling all 14 `.loom` shaders via
/// `wr_loom_compile_full_shaders()`, dispatching GPU/tile passes, and committing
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

    /// Binds this surface to an existing `DfWindowHandle` provided by DinoForgeOS `sessiond`.
    bool AttachHandle(const DfWindowHandle& handle);

    /// Opens a `DfWindowHandle` via `sessiond` (`/run/loom-compositor.sock`) or host stub.
    bool AllocateBackbuffer(uint32_t form_factor = DF_FORM_DESKTOP, const char* title = nullptr);

    /// Updates surface dimensions and scale factor on HiDPI resize / DPI change.
    bool UpdateGeometry(uint32_t width, uint32_t height, uint32_t scale_milli = 0u);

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

    /// Batched WebRender frame recording (`BeginFrame` -> `Push*` -> `EndFrame`).
    bool BeginFrame() noexcept;
    bool PushClear(uint32_t bgra) noexcept;
    bool PushSolid(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t bgra) noexcept;
    bool PushRoundedRect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t bgra) noexcept;
    bool PushGradient(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t start_bgra, uint32_t end_bgra, bool vertical) noexcept;
    bool PushBlur(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius) noexcept;
    bool PushClipRounded(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, bool clip_out) noexcept;
    bool PushClipPop() noexcept;
    bool PushBoxShadow(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t blur_radius, uint32_t color_bgra, bool inset) noexcept;
    bool PushBlendFilter(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t mode, uint32_t amount_256) noexcept;
    bool PushMixBlend(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t mode, uint32_t src_bgra) noexcept;
    bool PushOpacity(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t opacity_255, uint32_t color_bgra) noexcept;
    bool PushTextRun(int32_t x, int32_t y, uint32_t scale, uint32_t color_bgra, const char* utf8, uint32_t len) noexcept;
    bool PushQuad(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color_bgra, bool aa_edge) noexcept;
    bool PushCompositeDamage(int32_t x, int32_t y, uint32_t w, uint32_t h) noexcept;
    bool EndFrame() noexcept;
    bool IsInFrame() const noexcept { return mInFrame; }

    /// Single-pass convenience helpers (Begin -> Push -> End).
    bool DispatchLoomClearPass(uint32_t bgra) noexcept;
    bool DispatchLoomSolidPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t bgra) noexcept;
    bool DispatchLoomRoundedRectPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t bgra) noexcept;
    bool DispatchLoomGradientPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t start_bgra, uint32_t end_bgra, bool vertical) noexcept;
    bool DispatchLoomBlurPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t radius) noexcept;
    bool DispatchLoomBoxShadowPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t blur_radius, uint32_t color_bgra, bool inset) noexcept;
    bool DispatchLoomMixBlendPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t mode, uint32_t src_bgra) noexcept;
    bool DispatchLoomOpacityPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t opacity_255, uint32_t color_bgra) noexcept;
    bool DispatchLoomTextPass(int32_t x, int32_t y, uint32_t scale, uint32_t color_bgra, const char* utf8, uint32_t len) noexcept;
    bool DispatchLoomQuadPass(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color_bgra, bool aa_edge) noexcept;

    /// Marks dirty tile rectangle `(x, y, w, h)` for zero-copy partial scanout.
    void MarkDamage(uint32_t x, uint32_t y, uint32_t w, uint32_t h) noexcept;

    /// Commits accumulated dirty damage to DinoForgeOS compositor via `df_window_present_damage`.
    bool PresentFrame() noexcept;

    /// Computes CRC32C over the current mapped BGRA8 framebuffer pixels.
    uint32_t FrameChecksumCrc32c() const noexcept;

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
    bool              mInFrame;
    uint32_t*         mPixels;
    LoomTargetIsa     mTargetIsa;
    WrLoomDevice*     mLoomDevice;
    int32_t           mCompiledShaders;
    uint32_t          mDmgX0, mDmgY0, mDmgX1, mDmgY1;
    bool              mHasDamage;
    uint64_t          mFramesPresented;
    uint64_t          mLoomPassesDispatched;
};

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "mozilla/widget/InProcessCompositorWidget.h"
#include "mozilla/Mutex.h"

class nsWindow;

namespace mozilla::widget {

class CompositorWidgetDinoforge final : public InProcessCompositorWidget {
public:
    CompositorWidgetDinoforge(const CompositorWidgetInitData& aInitData,
                              const layers::CompositorOptions& aOptions,
                              nsWindow* aWindow);

    bool PreRender(WidgetRenderingContext* aContext) override;
    void PostRender(WidgetRenderingContext* aContext) override;
    already_AddRefed<gfx::DrawTarget> StartRemoteDrawingInRegion(
        const LayoutDeviceIntRegion& aInvalidRegion,
        layers::BufferMode* aBufferMode) override;
    void EndRemoteDrawingInRegion(
        gfx::DrawTarget* aDrawTarget,
        const LayoutDeviceIntRegion& aInvalidRegion) override;
    LayoutDeviceIntSize GetClientSize() override;
    void NotifyClientSizeChanged(const LayoutDeviceIntSize& aClientSize);

private:
    nsWindow*           mDinoforgeWindow;
    LayoutDeviceIntSize mClientSize;
    Mutex               mSizeLock;
};

} // namespace mozilla::widget
#endif
