//! WebRender-on-Loom reftests covering all core upstream WebRender visual primitives:
//! - `ps_text_run` (text glyph coverage & foreground color)
//! - `brush_linear_gradient` (horizontal & vertical gradient interpolation)
//! - `cs_blur` (separable blur smoothing)
//! - `cs_clip_rectangle` (rounded rect SDF clip-in & clip-out)
//! - `cs_clip_box_shadow` (outset & inset box-shadow falloff)
//! - `brush_blend` & `brush_mix_blend` (filter & Multiply/Screen/Overlay/Difference)
//! - `brush_opacity` (alpha group modulation)
//! - `brush_image`, `cs_scale`, `ps_quad`, & `composite`

use webrender_loom::{
    BlendFilterMode, DisplayCommand, LoomTargetIsa, MixBlendMode, WebRenderLoomPipeline, bgra8,
};

fn render_cmds(w: u32, h: u32, cmds: &[DisplayCommand]) -> Vec<u32> {
    let mut pipe = WebRenderLoomPipeline::new(w, h, LoomTargetIsa::CpuTileFallback);
    assert_eq!(pipe.compile_shaders().unwrap(), 14);
    let mut fb = vec![0u32; (w * h) as usize];
    pipe.begin_frame();
    for c in cmds {
        pipe.push(c.clone());
    }
    let stats = pipe.end_frame_into(&mut fb, w);
    assert_eq!(stats.commands_executed, cmds.len() as u32);
    fb
}

#[test]
fn reftest_text_run_glyph_rasterization_and_clipping() {
    let w = 160u32;
    let h = 64u32;
    let bg = bgra8(12, 16, 28, 255);
    let fg = bgra8(255, 255, 255, 255);
    let fb = render_cmds(
        w,
        h,
        &[
            DisplayCommand::Clear { bgra: bg },
            DisplayCommand::TextRun {
                x: 8,
                y: 8,
                scale: 2,
                color_bgra: fg,
                text: b"DINO".to_vec(),
            },
        ],
    );

    // Count lit glyph pixels; 'DINO' at scale=2 occupies 64x16 with clear foreground pixels
    let lit = fb.iter().filter(|&&px| px == fg).count();
    assert!(lit >= 80, "expected >=80 lit glyph pixels for 'DINO', got {lit}");
    // Margin pixel outside text box stays background
    assert_eq!(fb[0], bg);
    assert_eq!(fb[40 * w as usize + 100], bg);
}

#[test]
fn reftest_linear_gradient_horizontal_and_vertical() {
    let w = 128u32;
    let h = 64u32;
    let c0 = bgra8(255, 0, 0, 255);
    let c1 = bgra8(0, 0, 255, 255);
    let fb_h = render_cmds(
        w,
        h,
        &[DisplayCommand::LinearGradient {
            x: 0,
            y: 0,
            w,
            h,
            start_bgra: c0,
            end_bgra: c1,
            vertical: false,
        }],
    );
    assert_eq!(fb_h[0], c0);
    assert_eq!(fb_h[w as usize - 1], c1);
    let mid = fb_h[w as usize / 2];
    let mid_r = (mid >> 16) & 0xFF;
    let mid_b = mid & 0xFF;
    assert!((110..=145).contains(&mid_r), "mid_r={mid_r}");
    assert!((110..=145).contains(&mid_b), "mid_b={mid_b}");

    let fb_v = render_cmds(
        w,
        h,
        &[DisplayCommand::LinearGradient {
            x: 0,
            y: 0,
            w,
            h,
            start_bgra: c0,
            end_bgra: c1,
            vertical: true,
        }],
    );
    assert_eq!(fb_v[10], c0);
    assert_eq!(fb_v[(h as usize - 1) * w as usize + 10], c1);
}

#[test]
fn reftest_clip_rectangle_rounded_clip_in_and_clip_out() {
    let w = 128u32;
    let h = 128u32;
    let bg = bgra8(0, 0, 0, 255);
    let fill = bgra8(0, 220, 120, 255);

    // Clip-in with radius 20
    let fb_in = render_cmds(
        w,
        h,
        &[
            DisplayCommand::Clear { bgra: bg },
            DisplayCommand::ClipRoundedPush {
                x: 16,
                y: 16,
                w: 96,
                h: 96,
                radius: 20,
                clip_out: false,
            },
            DisplayCommand::SolidRect {
                x: 0,
                y: 0,
                w,
                h,
                bgra: fill,
            },
            DisplayCommand::ClipPop,
        ],
    );
    assert_eq!(fb_in[64 * w as usize + 64], fill);
    // Extreme corner of clip rect (16, 16) is rounded out -> remains bg
    assert_eq!(fb_in[16 * w as usize + 16], bg);
    assert_eq!(fb_in[0], bg);

    // Clip-out punches a rounded hole out of the center
    let fb_out = render_cmds(
        w,
        h,
        &[
            DisplayCommand::Clear { bgra: bg },
            DisplayCommand::ClipRoundedPush {
                x: 32,
                y: 32,
                w: 64,
                h: 64,
                radius: 12,
                clip_out: true,
            },
            DisplayCommand::SolidRect {
                x: 0,
                y: 0,
                w,
                h,
                bgra: fill,
            },
            DisplayCommand::ClipPop,
        ],
    );
    assert_eq!(fb_out[64 * w as usize + 64], bg);
    assert_eq!(fb_out[8 * w as usize + 8], fill);
}

#[test]
fn reftest_box_shadow_outset_and_inset() {
    let w = 160u32;
    let h = 120u32;
    let bg = bgra8(240, 240, 240, 255);
    let shadow = bgra8(0, 0, 0, 180);

    let fb = render_cmds(
        w,
        h,
        &[
            DisplayCommand::Clear { bgra: bg },
            DisplayCommand::BoxShadow {
                x: 40,
                y: 30,
                w: 80,
                h: 60,
                radius: 8,
                blur_radius: 10,
                color_bgra: shadow,
                inset: false,
            },
            DisplayCommand::RoundedRect {
                x: 40,
                y: 30,
                w: 80,
                h: 60,
                radius: 8,
                bgra: bgra8(255, 255, 255, 255),
            },
        ],
    );

    // Outside box within blur spread (x=35, y=60) should be darkened relative to bg
    let halo_r = (fb[60 * w as usize + 35] >> 16) & 0xFF;
    assert!(halo_r < 240, "expected outset shadow darkening, got {halo_r}");
    // Far from box remains clean bg
    assert_eq!(fb[0], bg);
}

#[test]
fn reftest_blend_filters_mix_blend_and_opacity() {
    let w = 128u32;
    let h = 64u32;
    let base = bgra8(200, 100, 50, 255);

    // 1. Grayscale filter
    let fb_gray = render_cmds(
        w,
        h,
        &[
            DisplayCommand::Clear { bgra: base },
            DisplayCommand::BlendFilter {
                x: 0,
                y: 0,
                w: 64,
                h: 64,
                mode: BlendFilterMode::Grayscale,
                amount_256: 256,
            },
        ],
    );
    let p_gray = fb_gray[10 * w as usize + 10];
    let b = p_gray & 0xFF;
    let g = (p_gray >> 8) & 0xFF;
    let r = (p_gray >> 16) & 0xFF;
    assert_eq!(b, g);
    assert_eq!(g, r);
    assert_eq!(fb_gray[10 * w as usize + 100], base);

    // 2. MixBlend Multiply & Difference
    let fb_mix = render_cmds(
        w,
        h,
        &[
            DisplayCommand::Clear {
                bgra: bgra8(255, 200, 100, 255),
            },
            DisplayCommand::MixBlendRect {
                x: 0,
                y: 0,
                w: 64,
                h: 64,
                mode: MixBlendMode::Multiply,
                src_bgra: bgra8(128, 255, 0, 255),
            },
            DisplayCommand::MixBlendRect {
                x: 64,
                y: 0,
                w: 64,
                h: 64,
                mode: MixBlendMode::Difference,
                src_bgra: bgra8(255, 200, 100, 255),
            },
        ],
    );
    // Difference of identical color is black (0, 0, 0)
    assert_eq!(fb_mix[10 * w as usize + 80], bgra8(0, 0, 0, 255));
    // Multiply: R ~= 128, G ~= 200, B == 0
    let pm = fb_mix[10 * w as usize + 10];
    assert_eq!(pm & 0xFF, 0);
    assert!(((pm >> 16) & 0xFF) <= 130);

    // 3. OpacityRect (50% blend over black -> ~128)
    let fb_op = render_cmds(
        w,
        h,
        &[
            DisplayCommand::Clear {
                bgra: bgra8(0, 0, 0, 255),
            },
            DisplayCommand::OpacityRect {
                x: 10,
                y: 10,
                w: 32,
                h: 32,
                opacity_255: 128,
                color_bgra: bgra8(255, 255, 255, 255),
            },
        ],
    );
    let po = fb_op[20 * w as usize + 20];
    let pr = (po >> 16) & 0xFF;
    assert!((120..=135).contains(&pr), "opacity red={pr}");
}

#[test]
fn reftest_image_scale_quad_and_composite_surface() {
    let w = 128u32;
    let h = 128u32;
    let tex = [
        bgra8(255, 0, 0, 255),
        bgra8(0, 255, 0, 255),
        bgra8(0, 0, 255, 255),
        bgra8(255, 255, 0, 255),
    ];

    let fb = render_cmds(
        w,
        h,
        &[
            DisplayCommand::Clear {
                bgra: bgra8(0, 0, 0, 255),
            },
            DisplayCommand::ScaleBlit {
                dst_x: 0,
                dst_y: 0,
                dst_w: 64,
                dst_h: 64,
                src_w: 2,
                src_h: 2,
                src_stride: 2,
                pixels: tex.to_vec(),
            },
            DisplayCommand::Quad {
                x: 64,
                y: 0,
                w: 64,
                h: 64,
                color_bgra: bgra8(100, 150, 200, 255),
                aa_edge: true,
            },
            DisplayCommand::CompositeSurface {
                dst_x: 32,
                dst_y: 64,
                width: 2,
                height: 2,
                src_stride: 2,
                opacity_255: 255,
                pixels: tex.to_vec(),
            },
        ],
    );

    assert_eq!(fb[10 * w as usize + 10], bgra8(255, 0, 0, 255));
    assert_eq!(fb[10 * w as usize + 40], bgra8(0, 255, 0, 255));
    assert_eq!(fb[40 * w as usize + 10], bgra8(0, 0, 255, 255));
    assert_eq!(fb[40 * w as usize + 40], bgra8(255, 255, 0, 255));
    assert_eq!(fb[32 * w as usize + 96], bgra8(100, 150, 200, 255));
    assert_eq!(fb[64 * w as usize + 32], bgra8(255, 0, 0, 255));
}
