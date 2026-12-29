//! Cross-compiled DinoForgeOS WebRender-on-Loom QEMU verification binary.
//!
//! Connects to `/services/sessiond` (`/run/loom-compositor.sock`), receives a
//! zero-copy shared-VMO `DfWindowHandle`, compiles all 14 WebRender `.loom`
//! shaders across RDNA, Apple AGX, Adreno 810/830, and Maxwell GM20B, renders
//! a full composited WebRender frame (solid, linear gradient, text, blur,
//! rounded clip, box shadow, mix-blend, opacity, quad) directly into
//! `surface_vmo`, and emits `WindowPresentMsg` damage rects to `sessiond`.

use std::slice;
use std::thread;
use std::time::Duration;
use webrender_loom::{
    BlendFilterMode, DfWindowHandleAbi, DisplayCommand, LoomTargetIsa, MixBlendMode,
    WebRenderLoomPipeline, bgra8, compile_all_shaders, crc32c,
};

#[repr(C)]
#[derive(Default, Clone, Copy)]
struct DfWindowEvent {
    kind: u32,
    window_id: u32,
    a: u32,
    b: u32,
    mods: u32,
    _pad: u32,
    timestamp_ns: u64,
}

#[cfg(target_os = "dinoforge")]
unsafe extern "C" {
    fn df_window_open(
        title: *const u8,
        width: u32,
        height: u32,
        form_factor: u32,
        out_handle: *mut DfWindowHandleAbi,
    ) -> i32;
    fn df_window_map_pixels(handle: *const DfWindowHandleAbi) -> *mut u32;
    fn df_window_unmap_pixels(handle: *const DfWindowHandleAbi, pixels: *mut u32) -> i32;
    fn df_window_present_damage(
        handle: *const DfWindowHandleAbi,
        pixels: *const u32,
        x: u32,
        y: u32,
        w: u32,
        h: u32,
        frame_seq: u32,
        loom_gpu_submitted: u32,
    ) -> i32;
    fn df_window_poll_event(handle: *const DfWindowHandleAbi, out_ev: *mut DfWindowEvent) -> i32;
    fn df_window_close(handle: *mut DfWindowHandleAbi) -> i32;
}

#[cfg(not(target_os = "dinoforge"))]
mod host_mock {
    use super::{DfWindowEvent, DfWindowHandleAbi};
    use std::sync::Mutex;

    static HOST_FB: Mutex<Vec<u32>> = Mutex::new(Vec::new());

    pub unsafe fn df_window_open(
        _title: *const u8,
        width: u32,
        height: u32,
        form_factor: u32,
        out_handle: *mut DfWindowHandleAbi,
    ) -> i32 {
        let mut fb = HOST_FB.lock().unwrap();
        fb.resize((width * height) as usize, 0);
        unsafe {
            *out_handle = DfWindowHandleAbi {
                window_id: 1,
                layer_id: 2,
                surface_vmo: 10,
                event_channel: 11,
                present_channel: 12,
                gpu_device_id: 0,
                width,
                height,
                stride_pixels: width,
                scale_milli: 1000,
                flags: 5,
                form_factor,
            };
        }
        0
    }

    pub unsafe fn df_window_map_pixels(_handle: *const DfWindowHandleAbi) -> *mut u32 {
        let mut fb = HOST_FB.lock().unwrap();
        fb.as_mut_ptr()
    }

    pub unsafe fn df_window_unmap_pixels(
        _handle: *const DfWindowHandleAbi,
        _pixels: *mut u32,
    ) -> i32 {
        0
    }

    pub unsafe fn df_window_present_damage(
        _handle: *const DfWindowHandleAbi,
        _pixels: *const u32,
        _x: u32,
        _y: u32,
        _w: u32,
        _h: u32,
        _frame_seq: u32,
        _loom_gpu_submitted: u32,
    ) -> i32 {
        0
    }

    pub unsafe fn df_window_poll_event(
        _handle: *const DfWindowHandleAbi,
        _out_ev: *mut DfWindowEvent,
    ) -> i32 {
        0
    }

    pub unsafe fn df_window_close(_handle: *mut DfWindowHandleAbi) -> i32 {
        0
    }
}

#[cfg(not(target_os = "dinoforge"))]
use host_mock::{
    df_window_close, df_window_map_pixels, df_window_open, df_window_poll_event,
    df_window_present_damage, df_window_unmap_pixels,
};

fn main() {
    // 1. Verify all 14 WebRender .loom shaders compile via runtime-loom-compiler across all 4 GPU ISAs
    let mut gpu_isas_verified = 0u32;
    for isa in [
        LoomTargetIsa::AmdRdna35,
        LoomTargetIsa::AppleM5Agx,
        LoomTargetIsa::QcomAdreno810,
        LoomTargetIsa::NvidiaMaxwellGm20b,
    ] {
        let bins = compile_all_shaders(isa).expect("GPU shader compile");
        assert_eq!(bins.len(), 14);
        assert!(bins.iter().all(|b| b.used_loom_compiler));
        gpu_isas_verified += 1;
    }

    // 2. Open live DfWindowHandle through sessiond (/run/loom-compositor.sock)
    let width = 480u32;
    let height = 300u32;
    let mut handle = DfWindowHandleAbi::default();
    let title = b"WebRender-on-Loom\0";
    let rc = unsafe { df_window_open(title.as_ptr(), width, height, 0, &mut handle) };
    if rc < 0 || handle.window_id == 0 {
        eprintln!("[webrender_loom_demo] df_window_open failed rc={rc}");
        std::process::exit(1);
    }

    let pixels_ptr = unsafe { df_window_map_pixels(&handle) };
    if pixels_ptr.is_null() {
        eprintln!("[webrender_loom_demo] df_window_map_pixels failed");
        unsafe {
            let _ = df_window_close(&mut handle);
        }
        std::process::exit(2);
    }

    let stride = handle.stride_pixels.max(handle.width);
    let total_px = (stride as usize).saturating_mul(handle.height as usize);
    let fb = unsafe { slice::from_raw_parts_mut(pixels_ptr, total_px) };

    // 3. Render full composited WebRender frame (solid, gradient, text, blur, clip, box-shadow, mix-blend, opacity, quad)
    let mut pipe = WebRenderLoomPipeline::new(handle.width, handle.height, LoomTargetIsa::CpuTileFallback);
    let shader_count = pipe.compile_shaders().expect("pipeline compile_shaders");

    pipe.begin_frame();
    pipe.push(DisplayCommand::Clear {
        bgra: bgra8(16, 24, 42, 255),
    });
    pipe.push(DisplayCommand::LinearGradient {
        x: 0,
        y: 0,
        w: handle.width,
        h: 44,
        start_bgra: bgra8(30, 80, 185, 255),
        end_bgra: bgra8(128, 42, 205, 255),
        vertical: false,
    });
    pipe.push(DisplayCommand::TextRun {
        x: 16,
        y: 14,
        scale: 2,
        color_bgra: bgra8(255, 255, 255, 255),
        text: b"WEBRENDER LOOM".to_vec(),
    });
    pipe.push(DisplayCommand::BoxShadow {
        x: 24,
        y: 64,
        w: handle.width - 48,
        h: 196,
        radius: 14,
        blur_radius: 10,
        color_bgra: bgra8(0, 0, 0, 180),
        inset: false,
    });
    pipe.push(DisplayCommand::RoundedRect {
        x: 24,
        y: 64,
        w: handle.width - 48,
        h: 196,
        radius: 14,
        bgra: bgra8(242, 246, 252, 255),
    });
    pipe.push(DisplayCommand::ClipRoundedPush {
        x: 40,
        y: 80,
        w: 180,
        h: 64,
        radius: 10,
        clip_out: false,
    });
    pipe.push(DisplayCommand::SolidRect {
        x: 30,
        y: 72,
        w: 220,
        h: 90,
        bgra: bgra8(56, 189, 248, 255),
    });
    pipe.push(DisplayCommand::MixBlendRect {
        x: 100,
        y: 96,
        w: 110,
        h: 44,
        mode: MixBlendMode::Multiply,
        src_bgra: bgra8(250, 204, 21, 255),
    });
    pipe.push(DisplayCommand::ClipPop);
    pipe.push(DisplayCommand::BoxBlur {
        x: 80,
        y: 120,
        w: 140,
        h: 36,
        radius: 2,
    });
    pipe.push(DisplayCommand::OpacityRect {
        x: 240,
        y: 80,
        w: 180,
        h: 64,
        opacity_255: 190,
        color_bgra: bgra8(52, 211, 153, 255),
    });
    pipe.push(DisplayCommand::Quad {
        x: 40,
        y: 170,
        w: handle.width - 80,
        h: 56,
        color_bgra: bgra8(24, 38, 68, 255),
        aa_edge: true,
    });
    pipe.push(DisplayCommand::TextRun {
        x: 56,
        y: 190,
        scale: 2,
        color_bgra: bgra8(248, 250, 252, 255),
        text: b"4 GPU ISAS OK".to_vec(),
    });
    pipe.push(DisplayCommand::BlendFilter {
        x: 40,
        y: 234,
        w: 160,
        h: 14,
        mode: BlendFilterMode::Brightness,
        amount_256: 220,
    });

    let stats1 = pipe.end_frame_into(fb, stride);
    let pres1 = unsafe {
        df_window_present_damage(
            &handle,
            pixels_ptr,
            stats1.dirty_x,
            stats1.dirty_y,
            stats1.dirty_w,
            stats1.dirty_h,
            1,
            0,
        )
    };
    if pres1 < 0 {
        eprintln!("[webrender_loom_demo] df_window_present_damage(1) err={pres1}");
        std::process::exit(3);
    }

    // 4. Frame 2: partial dirty-rect update
    pipe.begin_frame();
    pipe.push(DisplayCommand::Quad {
        x: 340,
        y: 14,
        w: 120,
        h: 18,
        color_bgra: bgra8(52, 211, 153, 255),
        aa_edge: true,
    });
    let stats2 = pipe.end_frame_into(fb, stride);
    let pres2 = unsafe {
        df_window_present_damage(
            &handle,
            pixels_ptr,
            stats2.dirty_x,
            stats2.dirty_y,
            stats2.dirty_w,
            stats2.dirty_h,
            2,
            0,
        )
    };
    if pres2 < 0 {
        eprintln!("[webrender_loom_demo] df_window_present_damage(2) err={pres2}");
        std::process::exit(4);
    }

    let raw_bytes = unsafe { slice::from_raw_parts(pixels_ptr as *const u8, total_px * 4) };
    let fb_crc = crc32c(raw_bytes);

    println!(
        "[webrender_loom_demo] PRESENTED wid={} layer={} shaders={} gpu_isas={} dirty=({},{},{}x{}) partial_dirty=({},{},{}x{}) crc32c={:#010x} ALL_WR_LOOM_QEMU_OK",
        handle.window_id,
        handle.layer_id,
        shader_count,
        gpu_isas_verified,
        stats1.dirty_x,
        stats1.dirty_y,
        stats1.dirty_w,
        stats1.dirty_h,
        stats2.dirty_x,
        stats2.dirty_y,
        stats2.dirty_w,
        stats2.dirty_h,
        fb_crc
    );

    // Keep window alive briefly so sessiond composites onto virtio-gpu for QMP screendump
    for _ in 0..30 {
        let mut ev = DfWindowEvent::default();
        unsafe {
            let _ = df_window_poll_event(&handle, &mut ev);
        }
        thread::sleep(Duration::from_millis(50));
    }

    unsafe {
        let _ = df_window_unmap_pixels(&handle, pixels_ptr);
        let _ = df_window_close(&mut handle);
    }
}
