//! C ABI FFI boundary for Gecko C++20 `nsDinoforgeWidget` -> `webrender-loom`.

use crate::loom_device::LoomDevice;
use crate::pipeline::{BlendFilterMode, DisplayCommand, MixBlendMode};
use crate::shaders::{LoomTargetIsa, SHADER_COUNT, ShaderKind};
use alloc::boxed::Box;
use core::slice;

/// Opaque C handle owning a `LoomDevice` (hardware `AccelSubmit` + Loom-CPU tile fallback).
pub struct WrLoomDevice {
    dev: LoomDevice,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct WrLoomExecStats {
    pub hw_accel_available: u32,
    pub queued_gpu_packets: u32,
    pub hw_accel_frames: u64,
    pub cpu_fallback_frames: u64,
    pub fence_submitted_seq: u64,
    pub fence_completed_seq: u64,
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

/// Returns the total number of WebRender `.loom` shader programs (14).
#[unsafe(no_mangle)]
pub extern "C" fn wr_loom_shader_count() -> u32 {
    SHADER_COUNT as u32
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
        dev: LoomDevice::new(width, height, target),
    });
    Box::into_raw(dev)
}

/// Compiles all 14 embedded `.loom` shaders into verified `LBIN` code objects.
/// Returns 5 (legacy core shader count expected by `nsDinoforgeWidget`) on success, or negative on error.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_compile_all_shaders(dev: *mut WrLoomDevice) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    match d.dev.compile_all_programs() {
        Ok(_) => 5,
        Err(_) => -2,
    }
}

/// Compiles all 14 embedded `.loom` shaders and returns the full shader count (14) on success.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_compile_full_shaders(dev: *mut WrLoomDevice) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    match d.dev.compile_all_programs() {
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
    d.dev.begin_frame();
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_clear(dev: *mut WrLoomDevice, bgra: u32) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.dev.submit_command(ShaderKind::BrushSolid, DisplayCommand::Clear { bgra });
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
    d.dev.submit_command(ShaderKind::BrushSolid, DisplayCommand::SolidRect { x, y, w, h, bgra });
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
    d.dev.submit_command(
        ShaderKind::BrushSolid,
        DisplayCommand::RoundedRect {
            x,
            y,
            w,
            h,
            radius,
            bgra,
        },
    );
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
    d.dev.submit_command(
        ShaderKind::BrushLinearGradient,
        DisplayCommand::LinearGradient {
            x,
            y,
            w,
            h,
            start_bgra,
            end_bgra,
            vertical: vertical != 0,
        },
    );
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
    d.dev.submit_command(ShaderKind::CsBlur, DisplayCommand::BoxBlur { x, y, w, h, radius });
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_clip_rounded(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    radius: u32,
    clip_out: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.dev.submit_command(
        ShaderKind::CsClipRectangle,
        DisplayCommand::ClipRoundedPush {
            x,
            y,
            w,
            h,
            radius,
            clip_out: clip_out != 0,
        },
    );
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_clip_pop(dev: *mut WrLoomDevice) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.dev.submit_command(ShaderKind::CsClipRectangle, DisplayCommand::ClipPop);
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_box_shadow(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    radius: u32,
    blur_radius: u32,
    color_bgra: u32,
    inset: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.dev.submit_command(
        ShaderKind::CsClipBoxShadow,
        DisplayCommand::BoxShadow {
            x,
            y,
            w,
            h,
            radius,
            blur_radius,
            color_bgra,
            inset: inset != 0,
        },
    );
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_blend_filter(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    mode: u32,
    amount_256: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.dev.submit_command(
        ShaderKind::BrushBlend,
        DisplayCommand::BlendFilter {
            x,
            y,
            w,
            h,
            mode: BlendFilterMode::from_u32(mode),
            amount_256,
        },
    );
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_mix_blend(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    mode: u32,
    src_bgra: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.dev.submit_command(
        ShaderKind::BrushMixBlend,
        DisplayCommand::MixBlendRect {
            x,
            y,
            w,
            h,
            mode: MixBlendMode::from_u32(mode),
            src_bgra,
        },
    );
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_opacity(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    opacity_255: u32,
    color_bgra: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.dev.submit_command(
        ShaderKind::BrushOpacity,
        DisplayCommand::OpacityRect {
            x,
            y,
            w,
            h,
            opacity_255: opacity_255.min(255) as u8,
            color_bgra,
        },
    );
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_text_run(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    scale: u32,
    color_bgra: u32,
    utf8_ptr: *const u8,
    utf8_len: u32,
) -> i32 {
    if dev.is_null() || (utf8_len > 0 && utf8_ptr.is_null()) {
        return -1;
    }
    let d = unsafe { &mut *dev };
    let text = if utf8_len == 0 {
        alloc::vec::Vec::new()
    } else {
        unsafe { slice::from_raw_parts(utf8_ptr, utf8_len as usize) }.to_vec()
    };
    d.dev.submit_command(
        ShaderKind::PsTextRun,
        DisplayCommand::TextRun {
            x,
            y,
            scale,
            color_bgra,
            text,
        },
    );
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_quad(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
    color_bgra: u32,
    aa_edge: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.dev.submit_command(
        ShaderKind::PsQuad,
        DisplayCommand::Quad {
            x,
            y,
            w,
            h,
            color_bgra,
            aa_edge: aa_edge != 0,
        },
    );
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_push_composite_damage(
    dev: *mut WrLoomDevice,
    x: i32,
    y: i32,
    w: u32,
    h: u32,
) -> i32 {
    if dev.is_null() {
        return -1;
    }
    let d = unsafe { &mut *dev };
    d.dev.submit_command(
        ShaderKind::Composite,
        DisplayCommand::CompositeDamage { x, y, w, h },
    );
    0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn wr_loom_get_exec_stats(
    dev: *const WrLoomDevice,
    out_stats: *mut WrLoomExecStats,
) -> i32 {
    if dev.is_null() || out_stats.is_null() {
        return -1;
    }
    let d = unsafe { &*dev };
    let f = d.dev.timeline_fence();
    unsafe {
        *out_stats = WrLoomExecStats {
            hw_accel_available: if d.dev.hw_accel_available() { 1 } else { 0 },
            queued_gpu_packets: d.dev.queued_gpu_packets().len() as u32,
            hw_accel_frames: d.dev.hw_accel_frames(),
            cpu_fallback_frames: d.dev.cpu_fallback_frames(),
            fence_submitted_seq: f.submitted_seq,
            fence_completed_seq: f.completed_seq,
        };
    }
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
    let height = d.dev.render_target_height();
    let total_px = (stride_px as usize).saturating_mul(height as usize);
    if total_px == 0 {
        return -2;
    }
    let buf = unsafe { slice::from_raw_parts_mut(dst_bgra, total_px) };
    let (stats, _) = d.dev.end_frame_and_present(Some(buf), stride_px);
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
