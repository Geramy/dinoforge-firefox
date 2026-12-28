//! C ABI FFI boundary for Gecko C++20 `nsDinoforgeWidget` -> `webrender-loom`.

use crate::pipeline::{DisplayCommand, WebRenderLoomPipeline};
use crate::shaders::LoomTargetIsa;
use alloc::boxed::Box;
use core::slice;

/// Opaque C handle owning a `WebRenderLoomPipeline`.
pub struct WrLoomDevice {
    pipeline: WebRenderLoomPipeline,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct WrLoomFrameReport {
    pub dirty_x: u32,
    pub dirty_y: u32,
    pub dirty_w: u32,
    pub dirty_h: u32,
    pub tiles_touched: u32,
    pub commands_executed: u32,
    pub frame_index: u64,
}

/// Creates a new WebRender-on-Loom device for `(width, height)` targeting `target_isa`.
#[unsafe(no_mangle)]
pub extern "C" fn wr_loom_device_create(
    width: u32,
    height: u32,
    target_isa: u32,
) -> *mut WrLoomDevice {
    let target = LoomTargetIsa::from_u32(target_isa).unwrap_or(LoomTargetIsa::CpuTileFallback);
    let dev = Box::new(WrLoomDevice {
        pipeline: WebRenderLoomPipeline::new(width, height, target),
    });
    Box::into_raw(dev)
}

/// Compiles all 5 embedded `.loom` shaders into verified `LBIN` code objects.
/// Returns the number of compiled shaders (5) on success, or negative on error.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_compile_all_shaders(dev: *mut WrLoomDevice) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    match d.pipeline.compile_shaders() {
        Ok(n) => n as i32,
        Err(_) => -2,
    }
}

/// Begins recording a new WebRender display-list frame.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_begin_frame(dev: *mut WrLoomDevice) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.pipeline.begin_frame();
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_clear(dev: *mut WrLoomDevice, bgra: u32) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.pipeline.push(DisplayCommand::Clear { bgra });
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_solid(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    bgra: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.pipeline.push(DisplayCommand::SolidRect { x, y, w, h, bgra });
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_rounded_rect(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    radius: u32,
    bgra: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.pipeline.push(DisplayCommand::RoundedRect {
        x,
        y,
        w,
        h,
        radius,
        bgra,
    });
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_gradient(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    start_bgra: u32,
    end_bgra: u32,
    vertical: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.pipeline.push(DisplayCommand::LinearGradient {
        x,
        y,
        w,
        h,
        start_bgra,
        end_bgra,
        vertical: vertical != 0,
    });
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_blur(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    radius: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.pipeline.push(DisplayCommand::BoxBlur { x, y, w, h, radius });
    0
}

/// Executes the frame display list into the `DfWindowHandle`-mapped BGRA8 buffer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_end_frame(
    dev: *mut WrLoomDevice,
    dst_bgra: *mut u32,
    stride_px: u32,
    out_report: *mut WrLoomFrameReport,
) -> i32 {
    if dev.is_null() || dst_bgra.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    let height = d.pipeline.height() as usize;
    let total_px = (stride_px as usize).saturating_mul(height);
    if total_px == 0 {
        return -2;
    }
    let buf = unsafe { slice::from_raw_parts_mut(dst_bgra, total_px) };
    let stats = d.pipeline.end_frame_into(buf, stride_px);
    if !out_report.is_null() {
        unsafe {
            *out_report = WrLoomFrameReport {
                dirty_x: stats.dirty_x,
                dirty_y: stats.dirty_y,
                dirty_w: stats.dirty_w,
                dirty_h: stats.dirty_h,
                tiles_touched: stats.tiles_touched,
                commands_executed: stats.commands_executed,
                frame_index: stats.frame_index,
            };
        }
    }
    0
}

/// Destroys a `WrLoomDevice` allocated by `wr_loom_device_create`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_device_destroy(dev: *mut WrLoomDevice) {
    if !dev.is_null() {
        let _ = unsafe { Box::from_raw(dev) };
    }
}
