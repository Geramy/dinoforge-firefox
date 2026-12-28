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
    WR_LOOM_TARGET_NVIDIA_GM20B     = 5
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

WrLoomDevice* wr_loom_device_create(uint32_t width, uint32_t height, uint32_t target_isa);
int32_t       wr_loom_compile_all_shaders(WrLoomDevice* dev);
int32_t       wr_loom_begin_frame(WrLoomDevice* dev);
int32_t       wr_loom_push_clear(WrLoomDevice* dev, uint32_t bgra);
int32_t       wr_loom_push_solid(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t bgra);
int32_t       wr_loom_push_rounded_rect(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius, uint32_t bgra);
int32_t       wr_loom_push_gradient(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t start_bgra, uint32_t end_bgra, uint32_t vertical);
int32_t       wr_loom_push_blur(WrLoomDevice* dev, int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t radius);
int32_t       wr_loom_end_frame(WrLoomDevice* dev, uint32_t* dst_bgra, uint32_t stride_px, WrLoomFrameReport* out_report);
void          wr_loom_device_destroy(WrLoomDevice* dev);

#ifdef __cplusplus
}
#endif
