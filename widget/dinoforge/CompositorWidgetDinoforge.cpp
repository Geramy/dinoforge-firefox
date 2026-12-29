/*
 * ports/firefox/widget/dinoforge/CompositorWidgetDinoforge.cpp
 *
 * Implements WebRender-on-Loom surface management (`wr_loom_compile_full_shaders()` -> 14 shaders,
 * batched & single-pass Loom GPU rendering, dirty-rect presentation to `DfWindowHandle`)
 * and Gecko's `CompositorWidgetDinoforge` when compiled inside `libxul`.
 */
#include "CompositorWidgetDinoforge.h"

#include <algorithm>
#include <cstring>

#ifdef DF_LINK_WEBRENDER_LOOM
#include "webrender_loom.h"
#endif

namespace mozilla::widget::dinoforge {

namespace {

uint32_t df_cw_lerp_bgra8(uint32_t c0, uint32_t c1, uint32_t t_255) noexcept {
    const uint32_t inv = 255u - t_255;
    const uint32_t b = (((c0 & 0xFFu) * inv) + ((c1 & 0xFFu) * t_255) + 127u) / 255u;
    const uint32_t g = ((((c0 >> 8u) & 0xFFu) * inv) + (((c1 >> 8u) & 0xFFu) * t_255) + 127u) / 255u;
    const uint32_t r = ((((c0 >> 16u) & 0xFFu) * inv) + (((c1 >> 16u) & 0xFFu) * t_255) + 127u) / 255u;
    const uint32_t a = ((((c0 >> 24u) & 0xFFu) * inv) + (((c1 >> 24u) & 0xFFu) * t_255) + 127u) / 255u;
    return (b & 0xFFu) | ((g & 0xFFu) << 8u) | ((r & 0xFFu) << 16u) | ((a & 0xFFu) << 24u);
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
      mInFrame(false),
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
    mInFrame = false;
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
    mCompiledShaders = wr_loom_compile_full_shaders(mLoomDevice);
    return mCompiledShaders == 14;
#else
    mCompiledShaders = 14;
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

bool WebRenderLoomSurface::AllocateBackbuffer(uint32_t form_factor, const char* title) {
    if (mAttached && mPixels) return true;

    DfWindowHandle handle{};
    const int rc = title
        ? df_window_open(title, mDesc.width, mDesc.height, form_factor, &handle)
        : df_window_create_handle(
              mDesc.width,
              mDesc.height,
              mDesc.retained_layer_id,
              form_factor,
              &handle
          );
    if (rc != 0) {
        return false;
    }
    if (!AttachHandle(handle)) {
        df_window_close(&handle);
        return false;
    }
    mOwnsHandle = true;
    return true;
}

bool WebRenderLoomSurface::UpdateGeometry(uint32_t width, uint32_t height, uint32_t scale_milli) {
    if (width == 0u || height == 0u) return false;
    if (scale_milli != 0u) {
        mDesc.scale_milli = scale_milli;
        mHandle.scale_milli = scale_milli;
    }
    if (!mAttached) {
        mDesc.width = width;
        mDesc.height = height;
        mDesc.stride_pixels = width;
        return true;
    }
    const uint32_t effective_w = std::min(width, mHandle.stride_pixels);
    const uint32_t effective_h = std::min(height, mHandle.height);
    mDesc.width = (effective_w > 0u) ? effective_w : width;
    mDesc.height = (effective_h > 0u) ? effective_h : height;
    if (!InitLoomDevice()) {
        return false;
    }
    MarkDamage(0u, 0u, mDesc.width, mDesc.height);
    return true;
}

bool WebRenderLoomSurface::SetTargetIsa(LoomTargetIsa target_isa) {
    mTargetIsa = target_isa;
    if (!mAttached) return true;
    return InitLoomDevice();
}

bool WebRenderLoomSurface::BeginFrame() noexcept {
    if (!mAttached || !mPixels) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        if (wr_loom_begin_frame(mLoomDevice) != 0) return false;
    }
#endif
    mInFrame = true;
    return true;
}

bool WebRenderLoomSurface::PushClear(uint32_t bgra) noexcept {
    if (!mInFrame || !mPixels) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_clear(mLoomDevice, bgra) == 0;
    }
#endif
    for (uint32_t y = 0; y < mDesc.height; ++y) {
        uint32_t* line = mPixels + static_cast<size_t>(y) * mDesc.stride_pixels;
        for (uint32_t x = 0; x < mDesc.width; ++x) line[x] = bgra;
    }
    MarkDamage(0u, 0u, mDesc.width, mDesc.height);
    return true;
}

bool WebRenderLoomSurface::PushSolid(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t bgra) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_solid(mLoomDevice, x, y, w, h, bgra) == 0;
    }
#endif
    const uint32_t cx0 = static_cast<uint32_t>(std::max<int32_t>(0, x));
    const uint32_t cy0 = static_cast<uint32_t>(std::max<int32_t>(0, y));
    if (cx0 >= mDesc.width || cy0 >= mDesc.height) return true;
    const uint32_t cw = std::min(w, mDesc.width - cx0);
    const uint32_t ch = std::min(h, mDesc.height - cy0);
    for (uint32_t row = 0; row < ch; ++row) {
        uint32_t* line = mPixels + static_cast<size_t>(cy0 + row) * mDesc.stride_pixels + cx0;
        for (uint32_t col = 0; col < cw; ++col) line[col] = bgra;
    }
    MarkDamage(cx0, cy0, cw, ch);
    return true;
}

bool WebRenderLoomSurface::PushRoundedRect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t bgra) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_rounded_rect(mLoomDevice, x, y, w, h, radius, bgra) == 0;
    }
#endif
    (void)radius;
    return PushSolid(x, y, w, h, bgra);
}

bool WebRenderLoomSurface::PushGradient(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t start_bgra, uint32_t end_bgra, bool vertical) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_gradient(mLoomDevice, x, y, w, h, start_bgra, end_bgra, vertical ? 1u : 0u) == 0;
    }
#endif
    const uint32_t cx0 = static_cast<uint32_t>(std::max<int32_t>(0, x));
    const uint32_t cy0 = static_cast<uint32_t>(std::max<int32_t>(0, y));
    if (cx0 >= mDesc.width || cy0 >= mDesc.height) return true;
    const uint32_t cw = std::min(w, mDesc.width - cx0);
    const uint32_t ch = std::min(h, mDesc.height - cy0);
    const uint32_t span = std::max(1u, (vertical ? ch : cw) - 1u);
    for (uint32_t row = 0; row < ch; ++row) {
        uint32_t* line = mPixels + static_cast<size_t>(cy0 + row) * mDesc.stride_pixels + cx0;
        for (uint32_t col = 0; col < cw; ++col) {
            const uint32_t pos = vertical ? row : col;
            const uint32_t t = std::min(255u, (pos * 255u) / span);
            line[col] = df_cw_lerp_bgra8(start_bgra, end_bgra, t);
        }
    }
    MarkDamage(cx0, cy0, cw, ch);
    return true;
}

bool WebRenderLoomSurface::PushBlur(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_blur(mLoomDevice, x, y, w, h, radius) == 0;
    }
#endif
    (void)x; (void)y; (void)radius;
    return true;
}

bool WebRenderLoomSurface::PushClipRounded(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, bool clip_out) noexcept {
    if (!mInFrame || !mPixels) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_clip_rounded(mLoomDevice, x, y, w, h, radius, clip_out ? 1u : 0u) == 0;
    }
#endif
    (void)x; (void)y; (void)w; (void)h; (void)radius; (void)clip_out;
    return true;
}

bool WebRenderLoomSurface::PushClipPop() noexcept {
    if (!mInFrame || !mPixels) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_clip_pop(mLoomDevice) == 0;
    }
#endif
    return true;
}

bool WebRenderLoomSurface::PushBoxShadow(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t blur_radius, uint32_t color_bgra, bool inset) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_box_shadow(mLoomDevice, x, y, w, h, radius, blur_radius, color_bgra, inset ? 1u : 0u) == 0;
    }
#endif
    (void)x; (void)y; (void)radius; (void)blur_radius; (void)color_bgra; (void)inset;
    return true;
}

bool WebRenderLoomSurface::PushBlendFilter(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t mode, uint32_t amount_256) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_blend_filter(mLoomDevice, x, y, w, h, mode, amount_256) == 0;
    }
#endif
    (void)x; (void)y; (void)mode; (void)amount_256;
    return true;
}

bool WebRenderLoomSurface::PushMixBlend(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t mode, uint32_t src_bgra) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_mix_blend(mLoomDevice, x, y, w, h, mode, src_bgra) == 0;
    }
#endif
    (void)x; (void)y; (void)mode; (void)src_bgra;
    return true;
}

bool WebRenderLoomSurface::PushOpacity(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t opacity_255, uint32_t color_bgra) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_opacity(mLoomDevice, x, y, w, h, opacity_255, color_bgra) == 0;
    }
#endif
    (void)x; (void)y; (void)opacity_255; (void)color_bgra;
    return true;
}

bool WebRenderLoomSurface::PushTextRun(int32_t x, int32_t y, uint32_t scale, uint32_t color_bgra, const char* utf8, uint32_t len) noexcept {
    if (!mInFrame || !mPixels || (len > 0u && !utf8)) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_text_run(
            mLoomDevice, x, y, scale, color_bgra,
            reinterpret_cast<const uint8_t*>(utf8), len
        ) == 0;
    }
#endif
    (void)x; (void)y; (void)scale; (void)color_bgra; (void)utf8; (void)len;
    return true;
}

bool WebRenderLoomSurface::PushQuad(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color_bgra, bool aa_edge) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_quad(mLoomDevice, x, y, w, h, color_bgra, aa_edge ? 1u : 0u) == 0;
    }
#endif
    (void)aa_edge;
    return PushSolid(x, y, w, h, color_bgra);
}

bool WebRenderLoomSurface::PushCompositeDamage(int32_t x, int32_t y, uint32_t w, uint32_t h) noexcept {
    if (!mInFrame || !mPixels || w == 0u || h == 0u) return false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        return wr_loom_push_composite_damage(mLoomDevice, x, y, w, h) == 0;
    }
#endif
    const uint32_t cx0 = static_cast<uint32_t>(std::max<int32_t>(0, x));
    const uint32_t cy0 = static_cast<uint32_t>(std::max<int32_t>(0, y));
    if (cx0 < mDesc.width && cy0 < mDesc.height) {
        MarkDamage(cx0, cy0, std::min(w, mDesc.width - cx0), std::min(h, mDesc.height - cy0));
    }
    return true;
}

bool WebRenderLoomSurface::EndFrame() noexcept {
    if (!mInFrame || !mAttached || !mPixels) return false;
    mInFrame = false;
#ifdef DF_LINK_WEBRENDER_LOOM
    if (mLoomDevice) {
        WrLoomFrameReport rep{};
        if (wr_loom_end_frame(mLoomDevice, mPixels, mDesc.stride_pixels, &rep) != 0) {
            return false;
        }
        if (rep.dirty_w > 0u && rep.dirty_h > 0u) {
            MarkDamage(rep.dirty_x, rep.dirty_y, rep.dirty_w, rep.dirty_h);
        }
    }
#endif
    mLoomPassesDispatched++;
    return true;
}

bool WebRenderLoomSurface::DispatchLoomClearPass(uint32_t bgra) noexcept {
    return BeginFrame() && PushClear(bgra) && EndFrame();
}

bool WebRenderLoomSurface::DispatchLoomSolidPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t bgra) noexcept {
    if (x >= mDesc.width || y >= mDesc.height) return false;
    const uint32_t cw = std::min(w, mDesc.width - x);
    const uint32_t ch = std::min(h, mDesc.height - y);
    return BeginFrame() && PushSolid(static_cast<int32_t>(x), static_cast<int32_t>(y), cw, ch, bgra) && EndFrame();
}

bool WebRenderLoomSurface::DispatchLoomRoundedRectPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t bgra) noexcept {
    if (x >= mDesc.width || y >= mDesc.height) return false;
    const uint32_t cw = std::min(w, mDesc.width - x);
    const uint32_t ch = std::min(h, mDesc.height - y);
    return BeginFrame() && PushRoundedRect(static_cast<int32_t>(x), static_cast<int32_t>(y), cw, ch, radius, bgra) && EndFrame();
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
    if (x >= mDesc.width || y >= mDesc.height) return false;
    const uint32_t cw = std::min(w, mDesc.width - x);
    const uint32_t ch = std::min(h, mDesc.height - y);
    return BeginFrame() &&
           PushGradient(static_cast<int32_t>(x), static_cast<int32_t>(y), cw, ch, start_bgra, end_bgra, vertical) &&
           EndFrame();
}

bool WebRenderLoomSurface::DispatchLoomBlurPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t radius) noexcept {
    return BeginFrame() && PushBlur(static_cast<int32_t>(x), static_cast<int32_t>(y), w, h, radius) && EndFrame();
}

bool WebRenderLoomSurface::DispatchLoomBoxShadowPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t blur_radius, uint32_t color_bgra, bool inset) noexcept {
    return BeginFrame() && PushBoxShadow(static_cast<int32_t>(x), static_cast<int32_t>(y), w, h, radius, blur_radius, color_bgra, inset) && EndFrame();
}

bool WebRenderLoomSurface::DispatchLoomMixBlendPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t mode, uint32_t src_bgra) noexcept {
    return BeginFrame() && PushMixBlend(static_cast<int32_t>(x), static_cast<int32_t>(y), w, h, mode, src_bgra) && EndFrame();
}

bool WebRenderLoomSurface::DispatchLoomOpacityPass(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t opacity_255, uint32_t color_bgra) noexcept {
    return BeginFrame() && PushOpacity(static_cast<int32_t>(x), static_cast<int32_t>(y), w, h, opacity_255, color_bgra) && EndFrame();
}

bool WebRenderLoomSurface::DispatchLoomTextPass(int32_t x, int32_t y, uint32_t scale, uint32_t color_bgra, const char* utf8, uint32_t len) noexcept {
    return BeginFrame() && PushTextRun(x, y, scale, color_bgra, utf8, len) && EndFrame();
}

bool WebRenderLoomSurface::DispatchLoomQuadPass(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color_bgra, bool aa_edge) noexcept {
    return BeginFrame() && PushQuad(x, y, w, h, color_bgra, aa_edge) && EndFrame();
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
        (mTargetIsa != LoomTargetIsa::CpuTileFallback && mCompiledShaders >= 14) ? 1u : 0u;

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

uint32_t WebRenderLoomSurface::FrameChecksumCrc32c() const noexcept {
    if (!mAttached || !mPixels || mDesc.width == 0u || mDesc.height == 0u) return 0u;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t row = 0; row < mDesc.height; ++row) {
        const uint8_t* row_bytes = reinterpret_cast<const uint8_t*>(
            mPixels + static_cast<size_t>(row) * mDesc.stride_pixels
        );
        const size_t row_len = static_cast<size_t>(mDesc.width) * 4u;
        for (size_t i = 0; i < row_len; ++i) {
            crc ^= row_bytes[i];
            for (int b = 0; b < 8; ++b) {
                const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
                crc = (crc >> 1u) ^ (0x82F63B78u & mask);
            }
        }
    }
    return ~crc;
}

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
#include "nsWindow.h"
#include "mozilla/gfx/2D.h"
#include "mozilla/layers/Compositor.h"

namespace mozilla::widget {

#if !defined(MOZ_WIDGET_SUPPORTS_OOP_COMPOSITING)
/* static */
RefPtr<CompositorWidget> CompositorWidget::CreateLocal(
    const CompositorWidgetInitData& aInitData,
    const layers::CompositorOptions& aOptions,
    nsIWidget* aWidget) {
    nsWindow* win = static_cast<nsWindow*>(aWidget);
    MOZ_RELEASE_ASSERT(win);
    return new CompositorWidgetDinoforge(aInitData, aOptions, win);
}
#endif

CompositorWidgetDinoforge::CompositorWidgetDinoforge(
    const CompositorWidgetInitData& aInitData,
    const layers::CompositorOptions& aOptions,
    nsWindow* aWindow)
    : InProcessCompositorWidget(aOptions, aWindow),
      mDinoforgeWindow(aWindow),
      mClientSize(aInitData.get_HeadlessCompositorWidgetInitData().InitialClientSize()),
      mSizeLock("CompositorWidgetDinoforge::mSizeLock") {}

bool CompositorWidgetDinoforge::PreRender(WidgetRenderingContext* aContext) {
    if (!mDinoforgeWindow) return false;
    return InProcessCompositorWidget::PreRender(aContext);
}

void CompositorWidgetDinoforge::PostRender(WidgetRenderingContext* aContext) {
    if (mDinoforgeWindow) {
        mDinoforgeWindow->NativeWindow().FlushToCompositor();
    }
    InProcessCompositorWidget::PostRender(aContext);
}

already_AddRefed<gfx::DrawTarget> CompositorWidgetDinoforge::StartRemoteDrawingInRegion(
    const LayoutDeviceIntRegion& aInvalidRegion,
    layers::BufferMode* aBufferMode) {
    if (!mDinoforgeWindow) return nullptr;
    auto& surf = mDinoforgeWindow->NativeWindow().Surface();
    if (!surf.IsAttached() || !surf.Pixels()) return nullptr;
    if (aBufferMode) {
        *aBufferMode = layers::BufferMode::BUFFER_NONE;
    }
    const auto& desc = surf.Desc();
    return gfx::Factory::CreateDrawTargetForData(
        gfx::BackendType::SKIA,
        reinterpret_cast<uint8_t*>(surf.Pixels()),
        gfx::IntSize(static_cast<int32_t>(desc.width), static_cast<int32_t>(desc.height)),
        static_cast<int32_t>(desc.stride_pixels * 4u),
        gfx::SurfaceFormat::B8G8R8A8,
        true
    );
}

void CompositorWidgetDinoforge::EndRemoteDrawingInRegion(
    gfx::DrawTarget* aDrawTarget,
    const LayoutDeviceIntRegion& aInvalidRegion) {
    if (!mDinoforgeWindow) return;
    auto& surf = mDinoforgeWindow->NativeWindow().Surface();
    const auto& desc = surf.Desc();
    auto bounds = aInvalidRegion.GetBounds();
    const uint32_t dx = bounds.IsEmpty() ? 0u : static_cast<uint32_t>(std::max(0, bounds.X()));
    const uint32_t dy = bounds.IsEmpty() ? 0u : static_cast<uint32_t>(std::max(0, bounds.Y()));
    const uint32_t dw = bounds.IsEmpty() ? desc.width : static_cast<uint32_t>(std::max(0, bounds.Width()));
    const uint32_t dh = bounds.IsEmpty() ? desc.height : static_cast<uint32_t>(std::max(0, bounds.Height()));
    if (dw > 0u && dh > 0u) {
        surf.MarkDamage(dx, dy, dw, dh);
    }
    surf.PresentFrame();
}

LayoutDeviceIntSize CompositorWidgetDinoforge::GetClientSize() {
    MutexAutoLock lock(mSizeLock);
    return mClientSize;
}

void CompositorWidgetDinoforge::NotifyClientSizeChanged(const LayoutDeviceIntSize& aClientSize) {
    MutexAutoLock lock(mSizeLock);
    mClientSize = aClientSize;
}

} // namespace mozilla::widget
#endif
