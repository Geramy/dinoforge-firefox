use core::sync::atomic::{AtomicU32, Ordering};
use webrender_loom::accel_sys::{
    DeviceRecordAbi, LOOM_FASTPATH_KERNEL_THRESHOLD, has_physical_gpu_device, is_hsaco_elf64,
    resolve_kernel_object,
};
use webrender_loom::ffi::{
    WrLoomExecStats, WrLoomFrameReport, wr_loom_begin_frame, wr_loom_compile_all_shaders,
    wr_loom_compile_full_shaders, wr_loom_device_create, wr_loom_device_destroy, wr_loom_end_frame,
    wr_loom_get_exec_stats, wr_loom_push_blur, wr_loom_push_clear, wr_loom_push_composite_damage,
    wr_loom_push_gradient, wr_loom_push_rounded_rect, wr_loom_push_solid, wr_loom_shader_count,
};
use webrender_loom::{
    DfWindowHandleAbi, DisplayCommand, HsaAqlDispatchPacket, LBIN_FLAG_LOOM_V1_EMBEDDED,
    LBIN_HEADER_SIZE, LBIN_MAGIC, LbinHeader, LoomBlendState, LoomDevice, LoomDrawBatch,
    LoomKernArgs, LoomTargetIsa, RenderTargetId, SHADER_COUNT, ShaderKind, TextureFormat,
    WIN_FLAG_BGR8, WIN_FLAG_LOOM_GPU, WebRenderLoomPipeline, bgra8, builtin_shaders,
    compile_all_shaders,
};

#[test]
fn compiles_all_fourteen_shaders_across_every_gpu_architecture() {
    let registry = builtin_shaders();
    assert_eq!(registry.len(), SHADER_COUNT);
    assert_eq!(SHADER_COUNT, 14);
    assert_eq!(wr_loom_shader_count(), 14);

    for target in LoomTargetIsa::ALL {
        let binaries = compile_all_shaders(target)
            .unwrap_or_else(|e| panic!("failed to compile shaders for {:?}: {e}", target));
        assert_eq!(binaries.len(), 14);

        for (bin, kind) in binaries.iter().zip(ShaderKind::ALL.iter()) {
            assert_eq!(bin.kind, *kind);
            assert_eq!(bin.target, target);
            assert_eq!(bin.header.magic, LBIN_MAGIC);
            assert_eq!(bin.header.target_tag_str(), target.isa_str());
            assert!(bin.bytes.len() > LBIN_HEADER_SIZE);

            if target.is_gpu() {
                assert!(
                    bin.used_loom_compiler,
                    "expected runtime-loom-compiler for {:?} on {:?}",
                    kind, target
                );
                assert_ne!(bin.header.flags & LBIN_FLAG_LOOM_V1_EMBEDDED, 0);
                let loom_hdr = bin
                    .loom_code_object_header()
                    .expect("valid embedded LOOM v1 code object");
                assert_eq!(loom_hdr.magic, *b"LOOM");
                assert!(loom_hdr.op_id >= 0x0100);
            } else {
                assert!(!bin.used_loom_compiler);
                assert_eq!(&bin.payload()[0..4], b"CPUT");
            }

            // Round-trip LBIN header + Castagnoli CRC32C verification
            let parsed = LbinHeader::parse_and_verify(&bin.bytes).expect("valid LBIN binary");
            assert_eq!(parsed, bin.header);

            // Corrupting a payload byte must fail CRC32C verification
            let mut tampered = bin.bytes.clone();
            tampered[LBIN_HEADER_SIZE] ^= 0x55;
            assert!(LbinHeader::parse_and_verify(&tampered).is_err());
        }
    }
}

#[test]
fn renders_browser_frame_with_toolbar_gradient_rounded_card_and_blur() {
    let width = 320u32;
    let height = 200u32;
    let mut pipe = WebRenderLoomPipeline::new(width, height, LoomTargetIsa::AmdRdna35);
    assert_eq!(pipe.compile_shaders().unwrap(), 14);
    assert!(pipe.shader(ShaderKind::BrushSolid).is_some());
    assert!(pipe.shader(ShaderKind::PsTextRun).is_some());
    assert!(pipe.shader(ShaderKind::Composite).is_some());
    assert!(pipe.shader(ShaderKind::CompositeTile).is_some());

    let mut fb = vec![0u32; (width * height) as usize];

    let bg = bgra8(20, 24, 34, 255);
    let toolbar_c0 = bgra8(30, 80, 180, 255);
    let toolbar_c1 = bgra8(120, 40, 200, 255);
    let card_color = bgra8(240, 244, 250, 255);
    let badge_color = bgra8(255, 96, 32, 255);

    pipe.begin_frame();
    pipe.push(DisplayCommand::Clear { bgra: bg });
    pipe.push(DisplayCommand::LinearGradient {
        x: 0,
        y: 0,
        w: width,
        h: 36,
        start_bgra: toolbar_c0,
        end_bgra: toolbar_c1,
        vertical: false,
    });
    pipe.push(DisplayCommand::RoundedRect {
        x: 24,
        y: 52,
        w: 272,
        h: 120,
        radius: 14,
        bgra: card_color,
    });
    pipe.push(DisplayCommand::ClipPush {
        x: 40,
        y: 68,
        w: 80,
        h: 32,
    });
    pipe.push(DisplayCommand::SolidRect {
        x: 20,
        y: 60,
        w: 200,
        h: 60,
        bgra: badge_color,
    });
    pipe.push(DisplayCommand::ClipPop);
    pipe.push(DisplayCommand::BoxBlur {
        x: 40,
        y: 90,
        w: 100,
        h: 24,
        radius: 2,
    });

    let stats = pipe.end_frame_into(&mut fb, width);
    assert_eq!(stats.frame_index, 1);
    assert_eq!(stats.dirty_x, 0);
    assert_eq!(stats.dirty_y, 0);
    assert_eq!(stats.dirty_w, width);
    assert_eq!(stats.dirty_h, height);
    assert!(stats.tiles_touched >= 20);
    assert_eq!(stats.commands_executed, 7);

    assert_eq!(fb[10 * width as usize], toolbar_c0);
    assert_eq!(fb[10 * width as usize + (width as usize - 1)], toolbar_c1);
    assert_eq!(fb[140 * width as usize + 160], card_color);
    assert_eq!(fb[52 * width as usize + 24], bg);
    assert_eq!(fb[75 * width as usize + 60], badge_color);
    assert_eq!(fb[75 * width as usize + 130], card_color);

    let blurred_edge = fb[100 * width as usize + 60];
    assert_ne!(blurred_edge, badge_color);
    assert_ne!(blurred_edge, card_color);
}

#[test]
fn partial_dirty_rect_tracks_exact_damage_and_ffi_roundtrip() {
    let w = 256u32;
    let h = 128u32;
    let mut fb = vec![0u32; (w * h) as usize];

    unsafe {
        let dev = wr_loom_device_create(w, h, LoomTargetIsa::QcomAdreno830 as u32);
        assert!(!dev.is_null());
        // Legacy widget ABI returns 5; full shader compilation returns 14
        assert_eq!(wr_loom_compile_all_shaders(dev), 5);
        assert_eq!(wr_loom_compile_full_shaders(dev), 14);

        assert_eq!(wr_loom_begin_frame(dev), 0);
        assert_eq!(wr_loom_push_clear(dev, bgra8(10, 10, 10, 255)), 0);
        assert_eq!(
            wr_loom_push_gradient(
                dev,
                0,
                0,
                w,
                32,
                bgra8(0, 100, 200, 255),
                bgra8(0, 200, 100, 255),
                0
            ),
            0
        );
        assert_eq!(
            wr_loom_push_rounded_rect(dev, 16, 40, 120, 64, 8, bgra8(220, 220, 220, 255)),
            0
        );
        assert_eq!(wr_loom_push_blur(dev, 20, 44, 64, 32, 1), 0);

        let mut rep1 = WrLoomFrameReport::default();
        assert_eq!(wr_loom_end_frame(dev, fb.as_mut_ptr(), w, &mut rep1), 0);
        assert_eq!(rep1.frame_index, 1);
        assert_eq!(rep1.dirty_w, w);
        assert_eq!(rep1.dirty_h, h);

        assert_eq!(wr_loom_begin_frame(dev), 0);
        assert_eq!(
            wr_loom_push_solid(dev, 140, 12, 2, 16, bgra8(255, 255, 255, 255)),
            0
        );
        let mut rep2 = WrLoomFrameReport::default();
        assert_eq!(wr_loom_end_frame(dev, fb.as_mut_ptr(), w, &mut rep2), 0);
        assert_eq!(rep2.frame_index, 2);
        assert_eq!(rep2.dirty_x, 140);
        assert_eq!(rep2.dirty_y, 12);
        assert_eq!(rep2.dirty_w, 2);
        assert_eq!(rep2.dirty_h, 16);
        assert_eq!(rep2.tiles_touched, 1);
        assert_eq!(fb[15 * w as usize + 140], bgra8(255, 255, 255, 255));

        wr_loom_device_destroy(dev);
    }
}

#[test]
fn loom_device_allocates_dma_atlas_render_targets_fences_and_df_window_damage() {
    let mut dev = LoomDevice::new(320, 240, LoomTargetIsa::AppleM5Agx);
    assert_eq!(dev.compile_all_programs().unwrap(), 14);

    let atlas = dev.alloc_texture_atlas(256, 256, TextureFormat::Bgra8);
    let tex_info = dev.texture(atlas).unwrap();
    assert_eq!(tex_info.aligned_bytes % 4096, 0);
    assert_ne!(tex_info.dev_iova, 0);

    let patch = [bgra8(12, 34, 56, 255); 16 * 16];
    assert!(
        dev.texture_mut(atlas)
            .unwrap()
            .upload_sub_rect(8, 8, 16, 16, 16, &patch)
    );
    assert_eq!(
        dev.texture(atlas).unwrap().pixels[10 * 256 + 10],
        bgra8(12, 34, 56, 255)
    );

    let offscreen_rt = dev.create_render_target(128, 128);
    assert_eq!(offscreen_rt.0, 1);

    dev.attach_window_handle(DfWindowHandleAbi {
        window_id: 7,
        layer_id: 3,
        surface_vmo: 42,
        event_channel: 43,
        present_channel: 44,
        gpu_device_id: 1,
        width: 320,
        height: 240,
        stride_pixels: 320,
        scale_milli: 1000,
        flags: WIN_FLAG_BGR8 | WIN_FLAG_LOOM_GPU,
        form_factor: 0,
    });

    dev.begin_frame();
    dev.set_blend_state(LoomBlendState::PremultipliedAlpha);
    dev.begin_render_pass(offscreen_rt, Some(bgra8(16, 24, 40, 255)));
    dev.submit_command(
        ShaderKind::PsTextRun,
        DisplayCommand::TextRun {
            x: 16,
            y: 20,
            scale: 2,
            color_bgra: bgra8(255, 255, 255, 255),
            text: b"LOOM".to_vec(),
        },
    );
    dev.end_render_pass();

    let (stats, present_opt) = dev.end_frame_and_present(None, 320);
    assert_eq!(stats.commands_executed, 2);
    let fence = dev.timeline_fence();
    assert!(fence.submitted_seq >= 1);
    assert!(fence.is_signaled(fence.submitted_seq));

    let present = present_opt.expect("expected WindowPresentMsg emission");
    assert_eq!(present.window_id, 7);
    assert_eq!(present.layer_id, 3);
    assert_eq!(present.loom_gpu_submitted, 1);
    assert_eq!(present.frame_seq, 1);
    assert_eq!(present.dmg_w, 320);
    assert_eq!(present.dmg_h, 240);
}

#[test]
fn loom_device_encodes_draw_batches_submits_compiled_lbin_to_accel_and_preserves_cpu_fallback() {
    static HOOK_PACKETS: AtomicU32 = AtomicU32::new(0);
    fn mock_accel_submit(
        pkt: &HsaAqlDispatchPacket,
        args: &LoomKernArgs,
        shader_payload: &[u8],
    ) -> Option<u64> {
        assert_eq!(pkt.header & 0xFF, 2); // HSA_PACKET_TYPE_KERNEL_DISPATCH
        assert!(args.op >= 0x0100);
        assert!(args.buf_a_iova != 0, "expected bound texture IOVA");
        assert!(args.buf_out_iova != 0, "expected render target IOVA");
        assert!(!shader_payload.is_empty(), "expected compiled .lbin payload");
        let n = HOOK_PACKETS.fetch_add(1, Ordering::Relaxed) + 1;
        Some(n as u64)
    }

    let mut dev = LoomDevice::new(128, 96, LoomTargetIsa::AmdRdna35);
    assert_eq!(dev.compile_all_programs().unwrap(), 14);

    // Upload a real 16x16 texture atlas entry
    let tex_id = dev.alloc_texture_atlas(16, 16, TextureFormat::Bgra8);
    let tex_iova = dev.texture(tex_id).unwrap().dev_iova;
    let tex_px = [bgra8(40, 180, 240, 255); 16 * 16];
    assert!(
        dev.texture_mut(tex_id)
            .unwrap()
            .upload_sub_rect(0, 0, 16, 16, 16, &tex_px)
    );

    // 1. CPU fallback path (when no hardware accel is attached, e.g. QEMU virtio-gpu)
    dev.begin_frame();
    dev.submit_draw_batch(LoomDrawBatch {
        shader: ShaderKind::BrushImage,
        x: 8,
        y: 12,
        w: 32,
        h: 24,
        vertex_count: 4,
        instance_count: 2,
        index_count: 6,
        vertex_bytes: vec![1u8; 64],
        instance_bytes: vec![2u8; 32],
        index_bytes: vec![0, 0, 1, 0, 2, 0],
        bound_textures: [tex_id.0, 0, 0, 0],
        texture_swizzles: [0; 4],
        transform: [
            1.0, 0.0, 0.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0,
            0.0, 0.0, 0.0, 1.0,
        ],
        blend_mode: 1,
        ..LoomDrawBatch::default()
    });
    assert_eq!(dev.queued_gpu_packets().len(), 1);
    assert_eq!(dev.queued_gpu_packets()[0].src_tex_id, tex_id.0);
    assert_eq!(dev.queued_gpu_packets()[0].src_iova, tex_iova);
    let (stats_cpu, _) = dev.end_frame_and_present(None, 128);
    assert_eq!(stats_cpu.dirty_x, 8);
    assert_eq!(stats_cpu.dirty_y, 12);
    assert_eq!(stats_cpu.dirty_w, 32);
    assert_eq!(stats_cpu.dirty_h, 24);
    assert_eq!(dev.cpu_fallback_frames(), 1);
    assert_eq!(dev.hw_accel_frames(), 0);
    assert_eq!(
        dev.swapchain_pixels()[16 * 128 + 16],
        bgra8(40, 180, 240, 255)
    );

    // 2. Hardware AccelSubmit path (submits compiled .lbin code object + 64B AQL packet)
    dev.set_accel_submit_hook(mock_accel_submit);
    assert!(dev.hw_accel_available());
    dev.begin_frame();
    dev.submit_draw_batch(LoomDrawBatch {
        shader: ShaderKind::PsQuad,
        x: 20,
        y: 20,
        w: 16,
        h: 16,
        vertex_count: 4,
        instance_count: 1,
        index_count: 6,
        bound_textures: [tex_id.0, 0, 0, 0],
        ..LoomDrawBatch::default()
    });
    let _ = dev.end_frame_and_present(None, 128);
    assert_eq!(HOOK_PACKETS.load(Ordering::Relaxed), 1);
    assert_eq!(dev.hw_accel_frames(), 1);
    assert!(dev.timeline_fence().is_signaled(1));

    // 3. FFI CompositeDamage preserves existing Skia framebuffer pixels while reporting exact dirty rect
    let mut fb = vec![bgra8(12, 34, 56, 255); 128 * 96];
    unsafe {
        let fdev = wr_loom_device_create(128, 96, LoomTargetIsa::AmdRdna35 as u32);
        assert_eq!(wr_loom_compile_full_shaders(fdev), 14);
        assert_eq!(wr_loom_begin_frame(fdev), 0);
        assert_eq!(wr_loom_push_composite_damage(fdev, 10, 14, 24, 18), 0);
        let mut rep = WrLoomFrameReport::default();
        assert_eq!(wr_loom_end_frame(fdev, fb.as_mut_ptr(), 128, &mut rep), 0);
        assert_eq!(rep.dirty_x, 10);
        assert_eq!(rep.dirty_y, 14);
        assert_eq!(rep.dirty_w, 24);
        assert_eq!(rep.dirty_h, 18);
        assert_eq!(fb[15 * 128 + 12], bgra8(12, 34, 56, 255));
        let mut exec = WrLoomExecStats::default();
        assert_eq!(wr_loom_get_exec_stats(fdev, &mut exec), 0);
        assert_eq!(exec.queued_gpu_packets, 1);
        assert_eq!(exec.cpu_fallback_frames, 1);
        wr_loom_device_destroy(fdev);
    }
}

#[test]
fn loom_device_resize_updates_swapchain_stride_and_prevents_readback_skew() {
    // Device starts at 1280x720 and is resized to 1120x600 (Firefox window dimensions).
    let mut dev = LoomDevice::new(1280, 720, LoomTargetIsa::AmdRdna35);
    assert_eq!(dev.swapchain_width(), 1280);
    assert_eq!(dev.swapchain_height(), 720);

    dev.resize(1120, 600);
    assert_eq!(dev.swapchain_width(), 1120);
    assert_eq!(dev.swapchain_height(), 600);

    dev.begin_frame();
    let clear_c = bgra8(10, 20, 30, 255);
    let bar_c = bgra8(220, 140, 40, 255);
    dev.submit_command(ShaderKind::BrushSolid, DisplayCommand::Clear { bgra: clear_c });
    dev.submit_command(
        ShaderKind::BrushSolid,
        DisplayCommand::SolidRect {
            x: 100,
            y: 50,
            w: 10,
            h: 40,
            bgra: bar_c,
        },
    );
    let (_stats, _) = dev.end_frame_and_present(None, 1120);

    let stride = dev.swapchain_width() as usize;
    assert_eq!(stride, 1120);
    let px = dev.swapchain_pixels();
    for row in 50usize..90usize {
        assert_eq!(px[row * stride + 105], bar_c, "row {} misaligned", row);
        assert_eq!(px[row * stride + 99], clear_c, "row {} bleed left", row);
        assert_eq!(px[row * stride + 110], clear_c, "row {} bleed right", row);
    }
}

#[test]
fn accel_bridge_distinguishes_rocjitsu_sim_and_guards_non_elf_kernel_object() {
    let mut sim_drv = [0u8; 24];
    sim_drv[..12].copy_from_slice(b"rocjitsu-sim");
    let sim_rec = DeviceRecordAbi {
        id: 6,
        class: 3,
        driver: sim_drv,
        ..DeviceRecordAbi::default()
    };
    assert!(!has_physical_gpu_device(&[sim_rec]));
    assert!(!has_physical_gpu_device(&[]));

    let mut amdgpu_drv = [0u8; 24];
    amdgpu_drv[..6].copy_from_slice(b"amdgpu");
    let hw_rec = DeviceRecordAbi {
        id: 7,
        class: 3,
        pci_vendor: 0x1002,
        pci_device: 0x1586,
        driver: amdgpu_drv,
        ..DeviceRecordAbi::default()
    };
    assert!(has_physical_gpu_device(&[sim_rec, hw_rec]));

    // Compiled LOOM v1 shader payloads must never be dispatched as raw AMDGCN code_iova >= 0x1_0000.
    let binaries = compile_all_shaders(LoomTargetIsa::AmdRdna35).unwrap();
    let payload = binaries[0].payload();
    assert!(!is_hsaco_elf64(payload));
    let fastpath_obj = resolve_kernel_object(0x0105, payload, 0x1_0000_0000);
    assert_eq!(fastpath_obj, 0x0105);
    assert!(fastpath_obj < LOOM_FASTPATH_KERNEL_THRESHOLD);

    // Genuine ELF64 .hsaco payloads retain their mapped code_iova.
    let mut hsaco = [0u8; 64];
    hsaco[..4].copy_from_slice(b"\x7fELF");
    hsaco[4] = 2; // ELFCLASS64
    assert!(is_hsaco_elf64(&hsaco));
    assert_eq!(
        resolve_kernel_object(0x0105, &hsaco, 0x1_0000_2000),
        0x1_0000_2000
    );
}

#[test]
fn offscreen_fbo_r8_glyph_rgba32f_and_composite_pass_render_nonwhite_pixels() {
    let mut dev = LoomDevice::new(320, 200, LoomTargetIsa::AmdRdna35);
    assert_eq!(dev.compile_all_programs().unwrap(), 14);

    // 1. Verify 16B/texel RGBAF32/RGBAI32 GPU cache / header upload + fetch
    let gpu_cache_tex = dev.alloc_texture_atlas(1024, 4, TextureFormat::Rgba32F);
    let cache_words: [u32; 4] = [
        0.25f32.to_bits(),
        0.50f32.to_bits(),
        0.75f32.to_bits(),
        1.00f32.to_bits(),
    ];
    assert!(
        dev.texture_mut(gpu_cache_tex)
            .unwrap()
            .upload_sub_rect(3, 1, 1, 1, 1, &cache_words)
    );
    let fetched = dev
        .texture(gpu_cache_tex)
        .unwrap()
        .fetch_vec4_f32(3, 1)
        .expect("RGBA32F fetch");
    assert!((fetched[0] - 0.25).abs() < 1e-6 && (fetched[2] - 0.75).abs() < 1e-6);

    // 2. Verify R8 glyph atlas upload + extraction
    let glyph_tex = dev.alloc_texture_atlas(16, 16, TextureFormat::R8);
    let glyph_r8 = [255u8; 8 * 8];
    assert!(
        dev.texture_mut(glyph_tex)
            .unwrap()
            .upload_r8_sub_rect(2, 2, 8, 8, 8, &glyph_r8)
    );
    let (_gw, _gh, glyph_pixels) = dev
        .texture(glyph_tex)
        .unwrap()
        .extract_sub_rect_bgra8(2, 2, 10, 10)
        .expect("extract R8 glyph");

    // 3. Render Picture Cache FBO pass (toolbar bar + glyph) into offscreen TextureAtlasVmo
    let fbo_tex = dev.alloc_texture_atlas(200, 80, TextureFormat::Bgra8);
    dev.register_fbo_target(99, fbo_tex, 200, 80);

    dev.begin_frame();
    dev.begin_render_pass(RenderTargetId(99), Some(bgra8(240, 240, 244, 255)));
    let bar_color = bgra8(32, 64, 140, 255);
    dev.submit_command(
        ShaderKind::BrushSolid,
        DisplayCommand::SolidRect {
            x: 10,
            y: 8,
            w: 180,
            h: 32,
            bgra: bar_color,
        },
    );
    let glyph_color = bgra8(250, 250, 252, 255);
    dev.submit_decoded_draw(
        ShaderKind::PsTextRun,
        glyph_tex.0,
        24,
        14,
        12,
        16,
        0,
        0,
        DisplayCommand::AlphaGlyphBlit {
            dst_x: 24,
            dst_y: 14,
            dst_w: 12,
            dst_h: 16,
            src_w: 8,
            src_h: 8,
            color_bgra: glyph_color,
            is_alpha_mask: true,
            pixels: glyph_pixels,
        },
    );

    // 4. Switch to Main (RenderTargetId(0)) -> auto-flushes FBO 99 -> composite onto Main!
    dev.begin_render_pass(RenderTargetId(0), Some(bgra8(255, 255, 255, 255)));
    dev.flush_texture_if_active_fbo(fbo_tex);
    let (fw, fh, fbo_pixels) = dev
        .texture(fbo_tex)
        .unwrap()
        .extract_sub_rect_bgra8(0, 0, 200, 80)
        .expect("FBO pixels must be populated");
    assert_eq!((fw, fh), (200, 80));
    assert_eq!(fbo_pixels[10 * 200 + 15], bar_color);
    assert_eq!(fbo_pixels[18 * 200 + 28], glyph_color);

    dev.submit_decoded_draw(
        ShaderKind::Composite,
        fbo_tex.0,
        40,
        20,
        200,
        80,
        0,
        0,
        DisplayCommand::TexturedRect {
            dst_x: 40,
            dst_y: 20,
            dst_w: 200,
            dst_h: 80,
            src_w: fw,
            src_h: fh,
            flip_x: false,
            flip_y: false,
            tint_bgra: 0xFFFF_FFFF,
            premultiplied: true,
            blend: true,
            pixels: fbo_pixels,
        },
    );
    dev.end_frame_and_present(None, 320);

    let swap = dev.swapchain_pixels();
    // Outside FBO rect stays white background; inside shows navy toolbar + crisp glyph!
    assert_eq!(swap[5 * 320 + 5], bgra8(255, 255, 255, 255));
    assert_eq!(swap[(20 + 10) * 320 + (40 + 15)], bar_color);
    assert_eq!(swap[(20 + 18) * 320 + (40 + 28)], glyph_color);
}

#[test]
fn rgba8_cpu_upload_and_rgba8_picture_tile_fbo_preserve_bgra_channel_order() {
    let mut dev = LoomDevice::new(160, 120, LoomTargetIsa::AmdRdna35);
    dev.compile_all_programs().unwrap();

    // 1. CPU upload in RGBA8 byte order ([R=28, G=27, B=34, A=255] = 0xFF221B1C LE)
    //    must store canonical BGRA8 (0xFF1C1B22) without swapping again on extract.
    let cpu_rgba_tex = dev.alloc_texture_atlas(4, 4, TextureFormat::Rgba8);
    let rgba_le_pixel = u32::from_le_bytes([28, 27, 34, 255]);
    let src = [rgba_le_pixel; 16];
    assert!(
        dev.texture_mut(cpu_rgba_tex)
            .unwrap()
            .upload_rgba8_as_bgra8_sub_rect(0, 0, 4, 4, 4, &src)
    );
    let (_, _, extracted_cpu) = dev
        .texture(cpu_rgba_tex)
        .unwrap()
        .extract_sub_rect_bgra8(0, 0, 4, 4)
        .unwrap();
    assert_eq!(extracted_cpu[0], bgra8(28, 27, 34, 255));

    // 2. PictureTile FBO allocated as TextureFormat::Rgba8 rendered with offscreen_pipeline
    //    must NOT swap R and B when extracted for Composite!
    let tile_tex = dev.alloc_texture_atlas(64, 64, TextureFormat::Rgba8);
    dev.register_fbo_target(77, tile_tex, 64, 64);

    dev.begin_frame();
    dev.begin_render_pass(RenderTargetId(77), Some(bgra8(28, 27, 34, 255)));
    dev.submit_command(
        ShaderKind::BrushSolid,
        DisplayCommand::SolidRect {
            x: 8,
            y: 8,
            w: 24,
            h: 24,
            bgra: bgra8(240, 80, 30, 255),
        },
    );
    dev.begin_render_pass(RenderTargetId(0), Some(bgra8(28, 27, 34, 255)));
    let (tw, th, tile_pixels) = dev
        .texture(tile_tex)
        .unwrap()
        .extract_sub_rect_bgra8_swizzled(0, 0, 64, 64, false)
        .unwrap();
    assert_eq!((tw, th), (64, 64));
    assert_eq!(tile_pixels[0], bgra8(28, 27, 34, 255));
    assert_eq!(tile_pixels[12 * 64 + 12], bgra8(240, 80, 30, 255));

    dev.submit_command(
        ShaderKind::Composite,
        DisplayCommand::TexturedRect {
            dst_x: 16,
            dst_y: 16,
            dst_w: 64,
            dst_h: 64,
            src_w: tw,
            src_h: th,
            flip_x: false,
            flip_y: false,
            tint_bgra: 0xFFFF_FFFF,
            premultiplied: true,
            blend: false,
            pixels: tile_pixels,
        },
    );
    dev.end_frame_and_present(None, 160);

    let swap = dev.swapchain_pixels();
    assert_eq!(swap[2 * 160 + 2], bgra8(28, 27, 34, 255));
    assert_eq!(swap[18 * 160 + 18], bgra8(28, 27, 34, 255));
    assert_eq!(swap[(16 + 12) * 160 + (16 + 12)], bgra8(240, 80, 30, 255));
}

#[test]
fn clip_mask_multiply_border_corner_and_textured_multiply_preserve_interior() {
    let mut dev = LoomDevice::new(128, 96, LoomTargetIsa::AmdRdna35);
    dev.compile_all_programs().unwrap();

    let tile_tex = dev.alloc_texture_atlas(96, 64, TextureFormat::Bgra8);
    dev.register_fbo_target(88, tile_tex, 96, 64);

    let bg = bgra8(37, 37, 38, 255); // VS Code dark sidebar #252526
    let border_c = bgra8(90, 90, 96, 255);

    dev.begin_frame();
    dev.begin_render_pass(RenderTargetId(88), Some(bg));
    // Simulate ps_quad_mask in Multiply mode on ColorRenderTarget: must NOT paint interior white!
    dev.submit_command(
        ShaderKind::PsQuad,
        DisplayCommand::ClipMaskMultiply {
            x: 8,
            y: 8,
            w: 80,
            h: 48,
            radius_tl: 8,
            radius_tr: 8,
            radius_br: 8,
            radius_bl: 8,
            clip_out: false,
            write_mask_only: false,
        },
    );
    // Simulate BorderCorner (6x6 radius, 1px width) top-left corner at (8, 8)
    dev.submit_command(
        ShaderKind::CsClipRectangle,
        DisplayCommand::BorderCorner {
            x: 8,
            y: 8,
            w: 8,
            h: 8,
            corner: 0,
            width_x: 1,
            width_y: 1,
            bgra: border_c,
        },
    );
    dev.begin_render_pass(RenderTargetId(0), Some(bg));
    let (tw, th, px) = dev
        .texture(tile_tex)
        .unwrap()
        .extract_sub_rect_bgra8(0, 0, 96, 64)
        .unwrap();
    assert_eq!((tw, th), (96, 64));
    // Interior must stay #252526 (NEVER #FFFFFF!)
    assert_eq!(px[32 * 96 + 48], bg);
    // Outer corner pixel at (8, 8) outside radius=8 must be clipped to 0 (NOT white square dot!)
    assert_eq!(px[8 * 96 + 8], 0);
    // Inner pixel of BorderCorner box (14, 14) must stay dark bg (NOT filled square!)
    assert_eq!(px[14 * 96 + 14], bg);
}

#[test]
fn dest_out_mask_and_undecoded_batch_never_paint_opaque_white() {
    let mut dev = LoomDevice::new(96, 64, LoomTargetIsa::AmdRdna35);
    dev.compile_all_programs().unwrap();

    let bg = bgra8(24, 24, 28, 255);
    // 4x4 alpha mask covering inner 2x2 fully and leaving outer border transparent
    let mask_px = [
        0u32, 0, 0, 0,
        0, 0xFFFF_FFFF, 0xFFFF_FFFF, 0,
        0, 0xFFFF_FFFF, 0xFFFF_FFFF, 0,
        0, 0, 0, 0,
    ];

    dev.begin_frame();
    dev.begin_render_pass(RenderTargetId(0), Some(bg));
    // Undecoded batch without explicit color data must NOT blast solid #FFFFFF
    dev.submit_draw_batch(LoomDrawBatch {
        shader: ShaderKind::CsClipBoxShadow,
        x: 4,
        y: 4,
        w: 40,
        h: 40,
        vertex_count: 4,
        instance_count: 1,
        index_count: 6,
        ..LoomDrawBatch::default()
    });
    // DestOutMask punches out masked interior without painting #FFFFFF
    dev.submit_command(
        ShaderKind::BrushSolid,
        DisplayCommand::DestOutMask {
            dst_x: 16,
            dst_y: 16,
            dst_w: 4,
            dst_h: 4,
            src_w: 4,
            src_h: 4,
            pixels: mask_px.to_vec(),
        },
    );
    dev.end_frame_and_present(None, 96);

    let swap = dev.swapchain_pixels();
    assert_eq!(swap[10 * 96 + 10], bg);
    assert_eq!(swap[16 * 96 + 16], bg);
    assert_eq!(swap[17 * 96 + 17], 0);
}

#[test]
fn nine_patch_corner_mask_clips_single_quadrant_not_four_sided_circle() {
    let mut dev = LoomDevice::new(64, 64, LoomTargetIsa::AmdRdna35);
    dev.compile_all_programs().unwrap();

    let tile_tex = dev.alloc_texture_atlas(32, 32, TextureFormat::Bgra8);
    dev.register_fbo_target(99, tile_tex, 32, 32);

    let bg = bgra8(12, 21, 40, 255);
    dev.begin_frame();
    dev.begin_render_pass(RenderTargetId(99), Some(bg));
    // Simulate Top-Right 7x7 corner tile at (20, 4, 7, 7) of a full 200x100 rounded box (-173, 4, 200, 100)
    dev.submit_command(
        ShaderKind::PsQuad,
        DisplayCommand::ClipPush {
            x: 20,
            y: 4,
            w: 7,
            h: 7,
        },
    );
    dev.submit_command(
        ShaderKind::PsQuad,
        DisplayCommand::ClipMaskMultiply {
            x: -173,
            y: 4,
            w: 200,
            h: 100,
            radius_tl: 7,
            radius_tr: 7,
            radius_br: 7,
            radius_bl: 7,
            clip_out: false,
            write_mask_only: false,
        },
    );
    dev.submit_command(ShaderKind::PsQuad, DisplayCommand::ClipPop);
    dev.begin_render_pass(RenderTargetId(0), Some(bg));

    let (_, _, px) = dev
        .texture(tile_tex)
        .unwrap()
        .extract_sub_rect_bgra8(0, 0, 32, 32)
        .unwrap();
    // Outer top-right pixel of the 7x7 corner tile (26, 4) is outside radius=7 -> 0
    assert_eq!(px[4 * 32 + 26], 0);
    // Bottom-left pixel of the 7x7 corner tile (20, 10) is INSIDE the 200x100 box -> stays bg (NEVER 0!)
    assert_eq!(px[10 * 32 + 20], bg);
}

#[test]
fn edge_clamped_sub_rect_preserves_dimensions_without_modulo_wrap() {
    let mut dev = LoomDevice::new(32, 32, LoomTargetIsa::AmdRdna35);
    let tex_id = dev.alloc_texture_atlas(8, 6, TextureFormat::Bgra8);
    // Distinct per-row & per-column gradient pixels inside an 8x6 source texture.
    let mut raw = Vec::with_capacity(8 * 6);
    for y in 0..6u8 {
        for x in 0..8u8 {
            raw.push(bgra8(128, y * 30, x * 20, 255));
        }
    }
    assert!(dev.texture_mut(tex_id).unwrap().upload_sub_rect(0, 0, 8, 6, 8, &raw));

    let tex = dev.texture(tex_id).unwrap();
    // Sample [-2..10] x [-1..8] -> full requested 12x9 size preserved, border pixels clamped
    // strictly to [0, 7] x [0, 5] with zero modulo wrap-around!
    let (sw, sh, out) = tex
        .extract_sub_rect_edge_clamped_bgra8_swizzled(-2, -1, 10, 8, false)
        .expect("edge clamped extract");
    assert_eq!((sw, sh), (12, 9));
    // Top-left (-2, -1) clamps to texel (0, 0), NEVER wrapping to (6, 5).
    assert_eq!(out[0], bgra8(128, 0, 0, 255));
    // Right overhang (x >= 8 -> index 10..11) at row y=2 (index 3) clamps to texel (7, 2).
    let expected_right = bgra8(128, 2 * 30, 7 * 20, 255);
    assert_eq!(out[3 * 12 + 10], expected_right);
    assert_eq!(out[3 * 12 + 11], expected_right);
    // Bottom overhang (y >= 6 -> index 7..8) at col x=3 (index 5) clamps to texel (3, 5).
    let expected_bottom = bgra8(128, 5 * 30, 3 * 20, 255);
    assert_eq!(out[7 * 12 + 5], expected_bottom);
    assert_eq!(out[8 * 12 + 5], expected_bottom);
}

#[test]
fn picture_cache_tile_seam_crop_avoids_squish_and_edge_repeat() {
    let mut dev = LoomDevice::new(64, 32, LoomTargetIsa::AmdRdna35);
    dev.compile_all_programs().unwrap();
    // Build a 40x20 source texture whose left half [0..20) is blue and right half [20..40) is green,
    // spanning a virtual 32px-wide Picture Cache tile seam cleanly across Tile 0 [0..32) and Tile 1 [32..64).
    let src_tex = dev.alloc_texture_atlas(40, 20, TextureFormat::Bgra8);
    let mut raw = Vec::with_capacity(40 * 20);
    for _y in 0..20 {
        for x in 0..40 {
            if x < 20 {
                raw.push(bgra8(20, 20, 240, 255)); // blue
            } else {
                raw.push(bgra8(20, 220, 20, 255)); // green
            }
        }
    }
    assert!(dev.texture_mut(src_tex).unwrap().upload_sub_rect(0, 0, 40, 20, 40, &raw));

    let tex = dev.texture(src_tex).unwrap();
    // Tile 0 gets [0..32) -> 32px; Tile 1 gets ONLY [32..40) -> 8px (cropped proportionally!).
    let (sw0, sh0, px0) = tex
        .extract_sub_rect_edge_clamped_bgra8_swizzled(0, 0, 32, 20, false)
        .unwrap();
    let (sw1, sh1, px1) = tex
        .extract_sub_rect_edge_clamped_bgra8_swizzled(32, 0, 40, 20, false)
        .unwrap();
    assert_eq!((sw0, sh0), (32, 20));
    assert_eq!((sw1, sh1), (8, 20));

    let tile0 = dev.alloc_texture_atlas(32, 32, TextureFormat::Bgra8);
    let tile1 = dev.alloc_texture_atlas(32, 32, TextureFormat::Bgra8);
    dev.register_fbo_target(10, tile0, 32, 32);
    dev.register_fbo_target(11, tile1, 32, 32);

    let bg = bgra8(16, 16, 16, 255);
    dev.begin_frame();
    dev.begin_render_pass(RenderTargetId(10), Some(bg));
    dev.submit_command(
        ShaderKind::BrushImage,
        DisplayCommand::TexturedRect {
            dst_x: 0,
            dst_y: 0,
            dst_w: 32,
            dst_h: 20,
            src_w: sw0,
            src_h: sh0,
            flip_x: false,
            flip_y: false,
            tint_bgra: 0xFFFF_FFFF,
            premultiplied: true,
            blend: false,
            pixels: px0,
        },
    );
    dev.begin_render_pass(RenderTargetId(11), Some(bg));
    dev.submit_command(
        ShaderKind::BrushImage,
        DisplayCommand::TexturedRect {
            dst_x: 0,
            dst_y: 0,
            dst_w: 8,
            dst_h: 20,
            src_w: sw1,
            src_h: sh1,
            flip_x: false,
            flip_y: false,
            tint_bgra: 0xFFFF_FFFF,
            premultiplied: true,
            blend: false,
            pixels: px1,
        },
    );
    dev.begin_render_pass(RenderTargetId(0), Some(bg));
    let (_, _, t0_px) = dev
        .texture(tile0)
        .unwrap()
        .extract_sub_rect_bgra8(0, 0, 32, 20)
        .unwrap();
    let (_, _, t1_px) = dev
        .texture(tile1)
        .unwrap()
        .extract_sub_rect_bgra8(0, 0, 16, 20)
        .unwrap();
    dev.submit_command(
        ShaderKind::Composite,
        DisplayCommand::TexturedRect {
            dst_x: 0,
            dst_y: 0,
            dst_w: 32,
            dst_h: 20,
            src_w: 32,
            src_h: 20,
            flip_x: false,
            flip_y: false,
            tint_bgra: 0xFFFF_FFFF,
            premultiplied: true,
            blend: false,
            pixels: t0_px,
        },
    );
    dev.submit_command(
        ShaderKind::Composite,
        DisplayCommand::TexturedRect {
            dst_x: 32,
            dst_y: 0,
            dst_w: 16,
            dst_h: 20,
            src_w: 16,
            src_h: 20,
            flip_x: false,
            flip_y: false,
            tint_bgra: 0xFFFF_FFFF,
            premultiplied: true,
            blend: false,
            pixels: t1_px,
        },
    );
    dev.end_frame_and_present(None, 64);

    let fb = dev.swapchain_pixels();
    // x=19 blue, x=20..39 green, x=40..47 stays dark background (no modulo wrap/repeat!).
    assert_eq!(fb[19], bgra8(20, 20, 240, 255));
    assert_eq!(fb[32], bgra8(20, 220, 20, 255));
    assert_eq!(fb[39], bgra8(20, 220, 20, 255));
    assert_eq!(fb[40], bg);
    assert_eq!(fb[47], bg);
}

#[test]
fn active_target_is_r8_distinguishes_alpha_masks_from_color_targets() {
    let mut dev = LoomDevice::new(64, 64, LoomTargetIsa::AmdRdna35);
    assert!(!dev.active_target_is_r8());

    let r8_tex = dev.alloc_texture_atlas(32, 32, TextureFormat::R8);
    let color_tex = dev.alloc_texture_atlas(32, 32, TextureFormat::Bgra8);
    dev.register_fbo_target(20, r8_tex, 32, 32);
    dev.register_fbo_target(21, color_tex, 32, 32);

    dev.begin_frame();
    dev.begin_render_pass(RenderTargetId(20), None);
    assert!(dev.active_target_is_r8());

    dev.begin_render_pass(RenderTargetId(21), None);
    assert!(!dev.active_target_is_r8());

    dev.begin_render_pass(RenderTargetId(0), None);
    assert!(!dev.active_target_is_r8());
}

#[test]
fn opaque_front_to_back_depth_test_prevents_background_overwrite() {
    let mut dev = LoomDevice::new(64, 64, LoomTargetIsa::AmdRdna35);
    dev.compile_all_programs().unwrap();

    let tile_tex = dev.alloc_texture_atlas(64, 64, TextureFormat::Bgra8);
    dev.register_fbo_target(30, tile_tex, 64, 64);

    let bg_navy = bgra8(12, 21, 40, 255);
    let fg_white = bgra8(255, 255, 255, 255);
    let badge_red = bgra8(220, 40, 40, 255);

    dev.begin_frame();
    dev.begin_render_pass(RenderTargetId(30), Some(0));
    dev.push_active_command(DisplayCommand::DepthClear { x: 0, y: 0, w: 64, h: 64 });
    // WebRender opaque pass runs front-to-back (.rev()): high z_id foreground drawn FIRST.
    dev.push_active_command(DisplayCommand::SetDepthMode {
        test: true,
        write: true,
        always: false,
        color_write: true,
    });
    dev.push_active_command(DisplayCommand::SetPrimitiveZ { z_id: 10 });
    dev.submit_command(
        ShaderKind::PsQuad,
        DisplayCommand::SolidRect {
            x: 8,
            y: 8,
            w: 24,
            h: 24,
            bgra: fg_white,
        },
    );
    // Low z_id background drawn SECOND must NOT overwrite foreground opaque panel.
    dev.push_active_command(DisplayCommand::SetPrimitiveZ { z_id: 1 });
    dev.submit_command(
        ShaderKind::PsQuad,
        DisplayCommand::SolidRect {
            x: 0,
            y: 0,
            w: 64,
            h: 64,
            bgra: bg_navy,
        },
    );
    // Alpha pass disables depth_write while keeping depth_test: z_id=12 draws on top of fg_white,
    // while z_id=5 is occluded behind fg_white.
    dev.push_active_command(DisplayCommand::SetDepthMode {
        test: true,
        write: false,
        always: false,
        color_write: true,
    });
    dev.push_active_command(DisplayCommand::SetPrimitiveZ { z_id: 12 });
    dev.submit_command(
        ShaderKind::BrushSolid,
        DisplayCommand::SolidRect {
            x: 12,
            y: 12,
            w: 6,
            h: 6,
            bgra: badge_red,
        },
    );
    dev.push_active_command(DisplayCommand::SetPrimitiveZ { z_id: 5 });
    dev.submit_command(
        ShaderKind::BrushSolid,
        DisplayCommand::SolidRect {
            x: 20,
            y: 20,
            w: 6,
            h: 6,
            bgra: badge_red,
        },
    );
    dev.end_render_pass();
    dev.end_frame_and_present(None, 64);

    let (_, _, px) = dev
        .texture(tile_tex)
        .unwrap()
        .extract_sub_rect_bgra8(0, 0, 64, 64)
        .unwrap();
    // Outside panel is bg_navy
    assert_eq!(px[2 * 64 + 2], bg_navy);
    // Inside panel stays fg_white (never wiped out by z_id=1!)
    assert_eq!(px[10 * 64 + 10], fg_white);
    // Alpha z_id=12 draws on top of z_id=10
    assert_eq!(px[14 * 64 + 14], badge_red);
    // Alpha z_id=5 is occluded behind z_id=10
    assert_eq!(px[22 * 64 + 22], fg_white);
}

#[test]
fn test_screen_space_subrect_blit_preserves_1_to_1_rows_without_stretch() {
    let mut dev = LoomDevice::new(64, 64, LoomTargetIsa::CpuTileFallback);
    dev.compile_all_programs().unwrap();
    // Offscreen RenderTask atlas texture (64x64) with distinct single-pixel horizontal stripes
    // at y=4, y=24, y=44 (simulating crisp 1:1 lines inside a clipped offscreen Picture Blit).
    let src_tex = dev.alloc_texture_atlas(64, 64, TextureFormat::Bgra8);
    {
        let tex = dev.texture_mut(src_tex).unwrap();
        let bg = bgra8(0x1F, 0x1F, 0x1F, 0xFF);
        tex.pixels.fill(bg);
        let white = bgra8(0xCC, 0xCC, 0xCC, 0xFF);
        for &row in &[4usize, 24, 44] {
            for x in 8..20 {
                tex.pixels[row * 64 + x] = white;
            }
        }
    }

    let (sw, sh, sub_pixels) = dev
        .texture(src_tex)
        .unwrap()
        .extract_sub_rect_edge_clamped_bgra8_swizzled(0, 0, 48, 48, false)
        .unwrap();
    assert_eq!((sw, sh), (48, 48));

    dev.begin_frame();
    dev.push_active_command(DisplayCommand::TexturedRect {
        dst_x: 0,
        dst_y: 0,
        dst_w: 48,
        dst_h: 48,
        src_w: sw,
        src_h: sh,
        flip_x: false,
        flip_y: false,
        tint_bgra: 0xFFFF_FFFF,
        premultiplied: true,
        blend: false,
        pixels: sub_pixels,
    });
    dev.end_frame_and_present(None, 64);

    let out = dev.swapchain_pixels();
    // Each 1px horizontal stripe must stay exactly 1px tall at y=4, 24, 44 (no vertical stretch).
    assert_eq!(out[3 * 64 + 10], bgra8(0x1F, 0x1F, 0x1F, 0xFF));
    assert_eq!(out[4 * 64 + 10], bgra8(0xCC, 0xCC, 0xCC, 0xFF));
    assert_eq!(out[5 * 64 + 10], bgra8(0x1F, 0x1F, 0x1F, 0xFF));
    assert_eq!(out[24 * 64 + 10], bgra8(0xCC, 0xCC, 0xCC, 0xFF));
    assert_eq!(out[44 * 64 + 10], bgra8(0xCC, 0xCC, 0xCC, 0xFF));
}

#[test]
fn extract_sub_rect_rejects_extreme_i32_bounds() {
    let mut dev = LoomDevice::new(64, 64, LoomTargetIsa::CpuTileFallback);
    let tex_id = dev.alloc_texture_atlas(16, 16, TextureFormat::Bgra8);
    let tex = dev.texture(tex_id).unwrap();

    // Extreme i32 bounds (e.g., f32::INFINITY.round() as i32 == i32::MAX or i32::MIN)
    // must return None without OOM or integer overflow.
    assert!(tex.extract_sub_rect_edge_clamped_bgra8_swizzled(0, 0, i32::MAX, 16, false).is_none());
    assert!(tex.extract_sub_rect_edge_clamped_bgra8_swizzled(0, 0, 16, i32::MAX, false).is_none());
    assert!(tex.extract_sub_rect_edge_clamped_bgra8_swizzled(i32::MIN, 0, 16, 16, false).is_none());
    assert!(tex.extract_sub_rect_edge_clamped_bgra8_swizzled(i32::MIN, i32::MIN, i32::MAX, i32::MAX, false).is_none());
    // Both dimensions within MAX_SUBRECT_DIM (16384) yet exceeding 64M pixel budget (e.g. 16384 x 8192)
    // must also be rejected cleanly.
    assert!(tex.extract_sub_rect_edge_clamped_bgra8_swizzled(0, 0, 16_384, 8_192, false).is_none());
    // Near i32::MAX with small bounded span (must not overflow min_x + rx).
    let small = tex.extract_sub_rect_edge_clamped_bgra8_swizzled(i32::MAX - 4, 0, i32::MAX, 4, false);
    assert_eq!(small.map(|(w, h, p)| (w, h, p.len())), Some((4, 4, 16)));
}
