#pragma once
/*
 * webrender_loom.h — C ABI for DinoForgeOS WebRender-on-Loom (`webrender-loom` crate).
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrLoomDevice WrLoomDevice;

typedef enum WrLoomTargetIsa {
    WR_LOOM_TARGET_CPU_TILE         = 0,
    WR_LOOM_TARGET_AMD_RDNA35       = 1,
    WR_LOOM_TARGET_APPLE_M5_AGX     = 2,
    WR_LOOM_TARGET_QCOM_ADRENO_810  = 3,
    WR_LOOM_TARGET_QCOM_ADRENO_830  = 4,
    WR_LOOM_TARGET_NVIDIA_GM20B     = 5,
    WR_LOOM_TARGET_AMD_RDNA4        = 6
} WrLoomTargetIsa;

typedef struct WrLoomFrameReport {
    uint32_t dirty_x;
    uint32_t dirty_y;
    uint32_t dirty_w;
    uint32_t dirty_h;
    uint32_t tiles_touched;
    uint32_t commands_executed;
    uint64_t frame_index;
} WrLoomFrameReport;

typedef struct WrLoomExecStats {
    uint32_t hw_accel_available;
    uint32_t queued_gpu_packets;
    uint64_t hw_accel_frames;
    uint64_t cpu_fallback_frames;
    uint64_t fence_submitted_seq;
    uint64_t fence_completed_seq;
} WrLoomExecStats;

uint32_t      wr_loom_shader_count(void);
WrLoomDevice* wr_loom_device_create(uint32_t width, uint32_t height, uint32_t target_isa);
int32_t       wr_loom_compile_all_shaders(WrLoomDevice* dev);
int32_t       wr_loom_compile_full_shaders(WrLoomDevice* dev);
int32_t       wr_loom_begin_frame(WrLoomDevice* dev);
int32_t       wr_loom_push_clear(WrLoomDevice* dev, uint32_t bgra);
int32_t       wr_loom_push_solid(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t bgra);
int32_t       wr_loom_push_rounded_rect(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t bgra);
int32_t       wr_loom_push_gradient(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t start_bgra, uint32_t end_bgra, uint32_t vertical);
int32_t       wr_loom_push_blur(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius);
int32_t       wr_loom_push_clip_rounded(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t clip_out);
int32_t       wr_loom_push_clip_pop(WrLoomDevice* dev);
int32_t       wr_loom_push_box_shadow(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t blur_radius, uint32_t color_bgra, uint32_t inset);
int32_t       wr_loom_push_blend_filter(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t mode, uint32_t amount_256);
int32_t       wr_loom_push_mix_blend(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t mode, uint32_t src_bgra);
int32_t       wr_loom_push_opacity(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t opacity_255, uint32_t color_bgra);
int32_t       wr_loom_push_text_run(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t scale, uint32_t color_bgra, const uint8_t* utf8_ptr, uint32_t utf8_len);
int32_t       wr_loom_push_quad(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color_bgra, uint32_t aa_edge);
int32_t       wr_loom_push_composite_damage(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h);
int32_t       wr_loom_get_exec_stats(const WrLoomDevice* dev, WrLoomExecStats* out_stats);
int32_t       wr_loom_end_frame(WrLoomDevice* dev, uint32_t* dst_bgra, uint32_t stride_px, WrLoomFrameReport* out_report);
void          wr_loom_device_destroy(WrLoomDevice* dev);

#ifdef __cplusplus
}
#endif
