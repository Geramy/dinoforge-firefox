use webrender_loom::ffi::{
    WrLoomFrameReport, wr_loom_begin_frame, wr_loom_compile_all_shaders, wr_loom_device_create,
    wr_loom_device_destroy, wr_loom_end_frame, wr_loom_push_blur, wr_loom_push_clear,
    wr_loom_push_gradient, wr_loom_push_rounded_rect, wr_loom_push_solid,
};
use webrender_loom::{
    DisplayCommand, LBIN_HEADER_SIZE, LBIN_MAGIC, LbinHeader, LoomTargetIsa, ShaderKind,
    WebRenderLoomPipeline, bgra8, builtin_shaders, compile_all_shaders,
};

#[test]
fn compiles_all_five_shaders_across_every_gpu_architecture() {
    let registry = builtin_shaders();
    assert_eq!(registry.len(), 5);

    for target in LoomTargetIsa::ALL {
        let binaries = compile_all_shaders(target)
            .unwrap_or_else(|e| panic!("failed to compile shaders for {:?}: {e}", target));
        assert_eq!(binaries.len(), 5);

        for (bin, kind) in binaries.iter().zip(ShaderKind::ALL.iter()) {
            assert_eq!(bin.kind, *kind);
            assert_eq!(bin.target, target);
            assert_eq!(bin.header.magic, LBIN_MAGIC);
            assert_eq!(bin.header.target_tag_str(), target.isa_str());
            assert!(bin.bytes.len() > LBIN_HEADER_SIZE);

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
    assert_eq!(pipe.compile_shaders().unwrap(), 5);
    assert!(pipe.shader(ShaderKind::BrushSolid).is_some());
    assert!(pipe.shader(ShaderKind::CompositeTile).is_some());

    let mut fb = vec![0u32; (width * height) as usize];

    let bg = bgra8(20, 24, 34, 255);
    let toolbar_c0 = bgra8(30, 80, 180, 255);
    let toolbar_c1 = bgra8(120, 40, 200, 255);
    let card_color = bgra8(240, 244, 250, 255);
    let badge_color = bgra8(255, 96, 32, 255);

    pipe.begin_frame();
    pipe.push(DisplayCommand::Clear { bgra: bg });
    // Top browser toolbar gradient
    pipe.push(DisplayCommand::LinearGradient {
        x: 0,
        y: 0,
        w: width,
        h: 36,
        start_bgra: toolbar_c0,
        end_bgra: toolbar_c1,
        vertical: false,
    });
    // Rounded content card with anti-aliased corners
    pipe.push(DisplayCommand::RoundedRect {
        x: 24,
        y: 52,
        w: 272,
        h: 120,
        radius: 14,
        bgra: card_color,
    });
    // Clipped accent stripe inside card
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
    // Frosted blur strip along bottom of card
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

    // Verify toolbar gradient endpoints
    assert_eq!(fb[10 * width as usize + 0], toolbar_c0);
    assert_eq!(fb[10 * width as usize + (width as usize - 1)], toolbar_c1);

    // Verify rounded card center is solid card_color
    assert_eq!(fb[140 * width as usize + 160], card_color);
    // Verify extreme outer corner (24, 52) of rounded rect is still background `bg` (circular corner!)
    assert_eq!(fb[52 * width as usize + 24], bg);

    // Verify clipped accent stripe inside clip vs outside clip
    assert_eq!(fb[75 * width as usize + 60], badge_color);
    assert_eq!(fb[75 * width as usize + 130], card_color);

    // Verify blur softened the horizontal boundary at y = 99..101 between badge and card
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
        assert_eq!(wr_loom_compile_all_shaders(dev), 5);

        // Frame 1: full clear + gradient + blur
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

        // Frame 2: small partial update only (e.g. blinking URL cursor)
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
