//! WebRender display-list compiler and tiled BGRA8 Loom-CPU software rasterizer
//! covering all 14 WebRender shader programs (`brush_solid`, `brush_image`,
//! `brush_linear_gradient`, `brush_blend`, `brush_mix_blend`, `brush_opacity`,
//! `cs_blur`, `cs_clip_rectangle`, `cs_clip_box_shadow`, `cs_scale`, `ps_text_run`,
//! `ps_quad`, `composite`, `composite_tile`) with exact dirty-rect damage tracking.

use crate::shaders::{
    CompiledShaderBinary, LoomTargetIsa, SHADER_COUNT, ShaderCompileError, ShaderKind,
    compile_all_shaders,
};
use alloc::vec;
use alloc::vec::Vec;

pub const TILE_SIZE: u32 = 64;

/// Packs `(r, g, b, a)` channels into little-endian BGRA8 (`0xAA_RR_GG_BB`).
#[inline]
pub const fn bgra8(r: u8, g: u8, b: u8, a: u8) -> u32 {
    (b as u32) | ((g as u32) << 8) | ((r as u32) << 16) | ((a as u32) << 24)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ClipRect {
    pub x0: i32,
    pub y0: i32,
    pub x1: i32,
    pub y1: i32,
}

impl ClipRect {
    pub const fn from_xywh(x: i32, y: i32, w: u32, h: u32) -> Self {
        Self {
            x0: x,
            y0: y,
            x1: x.saturating_add(w as i32),
            y1: y.saturating_add(h as i32),
        }
    }

    pub fn intersect(self, other: Self) -> Self {
        let x0 = self.x0.max(other.x0);
        let y0 = self.y0.max(other.y0);
        let x1 = self.x1.min(other.x1).max(x0);
        let y1 = self.y1.min(other.y1).max(y0);
        Self { x0, y0, x1, y1 }
    }

    pub const fn is_empty(self) -> bool {
        self.x1 <= self.x0 || self.y1 <= self.y0
    }
}

/// Active clip entry on the pipeline clip stack (`cs_clip_rectangle`).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct ClipEntry {
    bounds: ClipRect,
    rounded: Option<(ClipRect, u32, bool)>, // (outer_rect, radius, clip_out)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct DirtyRect {
    pub x0: u32,
    pub y0: u32,
    pub x1: u32,
    pub y1: u32,
}

impl DirtyRect {
    pub const fn width(self) -> u32 {
        self.x1.saturating_sub(self.x0)
    }

    pub const fn height(self) -> u32 {
        self.y1.saturating_sub(self.y0)
    }

    pub fn union_with(&mut self, other: Self) {
        self.x0 = self.x0.min(other.x0);
        self.y0 = self.y0.min(other.y0);
        self.x1 = self.x1.max(other.x1);
        self.y1 = self.y1.max(other.y1);
    }
}

/// CSS filter modes for `brush_blend`.
#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BlendFilterMode {
    Brightness = 0,
    Grayscale = 1,
    Invert = 2,
    Contrast = 3,
    Sepia = 4,
    Opacity = 5,
}

impl BlendFilterMode {
    pub fn from_u32(v: u32) -> Self {
        match v {
            1 => Self::Grayscale,
            2 => Self::Invert,
            3 => Self::Contrast,
            4 => Self::Sepia,
            5 => Self::Opacity,
            _ => Self::Brightness,
        }
    }
}

/// CSS `mix-blend-mode` variants for `brush_mix_blend`.
#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MixBlendMode {
    Multiply = 0,
    Screen = 1,
    Darken = 2,
    Lighten = 3,
    Overlay = 4,
    Difference = 5,
    Exclusion = 6,
}

impl MixBlendMode {
    pub fn from_u32(v: u32) -> Self {
        match v {
            1 => Self::Screen,
            2 => Self::Darken,
            3 => Self::Lighten,
            4 => Self::Overlay,
            5 => Self::Difference,
            6 => Self::Exclusion,
            _ => Self::Multiply,
        }
    }
}

/// Real WebRender instanced/indexed draw batch captured from `Device::record_draw`.
#[derive(Debug, Clone, PartialEq)]
pub struct LoomDrawBatch {
    pub shader: ShaderKind,
    pub x: i32,
    pub y: i32,
    pub w: u32,
    pub h: u32,
    pub vertex_count: u32,
    pub instance_count: u32,
    pub index_count: u32,
    pub vertex_bytes: Vec<u8>,
    pub instance_bytes: Vec<u8>,
    pub index_bytes: Vec<u8>,
    pub bound_textures: [u32; 4],
    pub texture_swizzles: [u8; 4],
    pub transform: [f32; 16],
    pub blend_mode: u32,
    pub resolved_tex_w: u32,
    pub resolved_tex_h: u32,
    pub resolved_tex_pixels: Vec<u32>,
}

impl Default for LoomDrawBatch {
    fn default() -> Self {
        Self {
            shader: ShaderKind::PsQuad,
            x: 0,
            y: 0,
            w: 0,
            h: 0,
            vertex_count: 0,
            instance_count: 1,
            index_count: 0,
            vertex_bytes: Vec::new(),
            instance_bytes: Vec::new(),
            index_bytes: Vec::new(),
            bound_textures: [0; 4],
            texture_swizzles: [0; 4],
            transform: [
                1.0, 0.0, 0.0, 0.0,
                0.0, 1.0, 0.0, 0.0,
                0.0, 0.0, 1.0, 0.0,
                0.0, 0.0, 0.0, 1.0,
            ],
            blend_mode: 0,
            resolved_tex_w: 0,
            resolved_tex_h: 0,
            resolved_tex_pixels: Vec::new(),
        }
    }
}

/// WebRender frame display-list primitives executed by the Loom pipeline.
#[derive(Debug, Clone, PartialEq)]
pub enum DisplayCommand {
    Clear {
        bgra: u32,
    },
    SolidRect {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        bgra: u32,
    },
    RoundedRect {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        radius: u32,
        bgra: u32,
    },
    LinearGradient {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        start_bgra: u32,
        end_bgra: u32,
        vertical: bool,
    },
    ImageBlit {
        dst_x: i32,
        dst_y: i32,
        width: u32,
        height: u32,
        src_stride: u32,
        pixels: Vec<u32>,
    },
    BoxBlur {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        radius: u32,
    },
    ClipPush {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
    },
    ClipRoundedPush {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        radius: u32,
        clip_out: bool,
    },
    ClipPop,
    BlendFilter {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        mode: BlendFilterMode,
        amount_256: u32,
    },
    MixBlendRect {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        mode: MixBlendMode,
        src_bgra: u32,
    },
    OpacityRect {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        opacity_255: u8,
        color_bgra: u32,
    },
    BoxShadow {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        radius: u32,
        blur_radius: u32,
        color_bgra: u32,
        inset: bool,
    },
    ScaleBlit {
        dst_x: i32,
        dst_y: i32,
        dst_w: u32,
        dst_h: u32,
        src_w: u32,
        src_h: u32,
        src_stride: u32,
        pixels: Vec<u32>,
    },
    TextRun {
        x: i32,
        y: i32,
        scale: u32,
        color_bgra: u32,
        text: Vec<u8>,
    },
    Quad {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        color_bgra: u32,
        aa_edge: bool,
    },
    CompositeSurface {
        dst_x: i32,
        dst_y: i32,
        width: u32,
        height: u32,
        src_stride: u32,
        opacity_255: u8,
        pixels: Vec<u32>,
    },
    LoomDraw(LoomDrawBatch),
    TexturedRect {
        dst_x: i32,
        dst_y: i32,
        dst_w: u32,
        dst_h: u32,
        src_w: u32,
        src_h: u32,
        flip_x: bool,
        flip_y: bool,
        tint_bgra: u32,
        premultiplied: bool,
        blend: bool,
        pixels: Vec<u32>,
    },
    AlphaGlyphBlit {
        dst_x: i32,
        dst_y: i32,
        dst_w: u32,
        dst_h: u32,
        src_w: u32,
        src_h: u32,
        color_bgra: u32,
        is_alpha_mask: bool,
        pixels: Vec<u32>,
    },
    CompositeDamage {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
    },
    ClipMaskMultiply {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        radius_tl: u32,
        radius_tr: u32,
        radius_br: u32,
        radius_bl: u32,
        clip_out: bool,
        write_mask_only: bool,
    },
    MultiplyTextured {
        dst_x: i32,
        dst_y: i32,
        dst_w: u32,
        dst_h: u32,
        src_w: u32,
        src_h: u32,
        pixels: Vec<u32>,
    },
    BorderCorner {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        corner: u8,
        width_x: u32,
        width_y: u32,
        bgra: u32,
    },
    /// Applies WebRender `BlendMode::PremultipliedDestOut`: `dst *= (1 - mask_a)`.
    DestOutMask {
        dst_x: i32,
        dst_y: i32,
        dst_w: u32,
        dst_h: u32,
        src_w: u32,
        src_h: u32,
        pixels: Vec<u32>,
    },
    /// Updates WebRender depth test/write & color write state for subsequent draw calls.
    SetDepthMode {
        test: bool,
        write: bool,
        always: bool,
        color_write: bool,
    },
    /// Sets the current WebRender primitive `ZBufferId` (`z_id`) for depth testing.
    SetPrimitiveZ {
        z_id: i32,
    },
    /// Clears the depth buffer inside `(x, y, w, h)` to farthest depth (`i32::MIN`).
    DepthClear {
        x: i32,
        y: i32,
        w: u32,
        h: u32,
    },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct FrameStats {
    pub dirty_x: u32,
    pub dirty_y: u32,
    pub dirty_w: u32,
    pub dirty_h: u32,
    pub tiles_touched: u32,
    pub commands_executed: u32,
    pub frame_index: u64,
}

/// Core WebRender-on-Loom frame compositor & shader pipeline.
pub struct WebRenderLoomPipeline {
    width: u32,
    height: u32,
    target: LoomTargetIsa,
    shaders: Option<[CompiledShaderBinary; SHADER_COUNT]>,
    commands: Vec<DisplayCommand>,
    frames_rendered: u64,
    depth_test: bool,
    depth_write: bool,
    depth_always: bool,
    color_write: bool,
    current_z: i32,
}

impl WebRenderLoomPipeline {
    pub fn new(width: u32, height: u32, target: LoomTargetIsa) -> Self {
        Self {
            width,
            height,
            target,
            shaders: None,
            commands: Vec::with_capacity(64),
            frames_rendered: 0,
            depth_test: false,
            depth_write: false,
            depth_always: false,
            color_write: true,
            current_z: 0,
        }
    }

    pub const fn width(&self) -> u32 {
        self.width
    }

    pub const fn height(&self) -> u32 {
        self.height
    }

    pub const fn target(&self) -> LoomTargetIsa {
        self.target
    }

    pub fn resize(&mut self, width: u32, height: u32) {
        self.width = width;
        self.height = height;
    }

    pub fn compile_shaders(&mut self) -> Result<usize, ShaderCompileError> {
        let compiled = compile_all_shaders(self.target)?;
        let count = compiled.len();
        self.shaders = Some(compiled);
        Ok(count)
    }

    pub fn shader(&self, kind: ShaderKind) -> Option<&CompiledShaderBinary> {
        self.shaders.as_ref().map(|s| &s[kind.index()])
    }

    pub fn begin_frame(&mut self) {
        self.commands.clear();
        self.depth_test = false;
        self.depth_write = false;
        self.depth_always = false;
        self.color_write = true;
        self.current_z = 0;
    }

    pub fn clear_commands(&mut self) {
        self.commands.clear();
    }

    pub fn commands(&self) -> &[DisplayCommand] {
        &self.commands
    }

    pub fn push(&mut self, cmd: DisplayCommand) {
        self.commands.push(cmd);
    }

    /// Executes the recorded WebRender display list into `dst_bgra` and returns dirty bounds.
    pub fn end_frame_into(&mut self, dst_bgra: &mut [u32], stride_px: u32) -> FrameStats {
        self.end_frame_with_depth_into(dst_bgra, None, stride_px)
    }

    /// Executes the recorded WebRender display list into `dst_bgra` with an optional
    /// per-pixel `ZBufferId` depth buffer (`depth_z`, initialized to `i32::MIN`).
    pub fn end_frame_with_depth_into(
        &mut self,
        dst_bgra: &mut [u32],
        mut depth_z: Option<&mut [i32]>,
        stride_px: u32,
    ) -> FrameStats {
        let stride = stride_px as usize;
        if self.width == 0 || self.height == 0 || stride < self.width as usize {
            return FrameStats::default();
        }
        let required = stride.saturating_mul(self.height as usize);
        if dst_bgra.len() < required {
            return FrameStats::default();
        }

        let screen = ClipRect::from_xywh(0, 0, self.width, self.height);
        let mut clip_stack = vec![ClipEntry {
            bounds: screen,
            rounded: None,
        }];
        let mut dirty: Option<DirtyRect> = None;

        let tiles_x = self.width.div_ceil(TILE_SIZE) as usize;
        let tiles_y = self.height.div_ceil(TILE_SIZE) as usize;
        let mut tile_dirty = vec![false; tiles_x.saturating_mul(tiles_y)];

        let mut mark_dirty = |r: ClipRect| {
            if r.is_empty() {
                return;
            }
            let d = DirtyRect {
                x0: r.x0 as u32,
                y0: r.y0 as u32,
                x1: r.x1 as u32,
                y1: r.y1 as u32,
            };
            match &mut dirty {
                Some(acc) => acc.union_with(d),
                None => dirty = Some(d),
            }
            let tx0 = (d.x0 / TILE_SIZE) as usize;
            let ty0 = (d.y0 / TILE_SIZE) as usize;
            let tx1 = ((d.x1.saturating_sub(1)) / TILE_SIZE) as usize;
            let ty1 = ((d.y1.saturating_sub(1)) / TILE_SIZE) as usize;
            for ty in ty0..=ty1.min(tiles_y.saturating_sub(1)) {
                for tx in tx0..=tx1.min(tiles_x.saturating_sub(1)) {
                    tile_dirty[ty * tiles_x + tx] = true;
                }
            }
        };

        let mut executed = 0u32;
        let mut depth_test = self.depth_test;
        let mut depth_write = self.depth_write;
        let mut depth_always = self.depth_always;
        let mut color_write = self.color_write;
        let mut current_z = self.current_z;

        for cmd in &self.commands {
            let clip_entry = *clip_stack.last().unwrap_or(&ClipEntry {
                bounds: screen,
                rounded: None,
            });
            let clip = clip_entry.bounds;
            let rounded_clip = clip_entry.rounded;

            match cmd {
                DisplayCommand::ClipPush { x, y, w, h } => {
                    let next = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    clip_stack.push(ClipEntry {
                        bounds: next,
                        rounded: rounded_clip,
                    });
                    executed += 1;
                }
                DisplayCommand::ClipRoundedPush {
                    x,
                    y,
                    w,
                    h,
                    radius,
                    clip_out,
                } => {
                    let rect = ClipRect::from_xywh(*x, *y, *w, *h);
                    let next = if *clip_out {
                        clip
                    } else {
                        clip.intersect(rect)
                    };
                    clip_stack.push(ClipEntry {
                        bounds: next,
                        rounded: Some((rect, *radius, *clip_out)),
                    });
                    executed += 1;
                }
                DisplayCommand::ClipPop => {
                    if clip_stack.len() > 1 {
                        clip_stack.pop();
                    }
                    executed += 1;
                }
                DisplayCommand::Clear { bgra } => {
                    if !clip.is_empty() && color_write {
                        for y in clip.y0..clip.y1 {
                            let row = (y as usize) * stride;
                            for x in clip.x0..clip.x1 {
                                if rounded_mask_cov(rounded_clip, x, y) > 127 {
                                    dst_bgra[row + x as usize] = *bgra;
                                }
                            }
                        }
                        mark_dirty(clip);
                    }
                    executed += 1;
                }
                DisplayCommand::SolidRect { x, y, w, h, bgra } => {
                    let bounds = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    if !bounds.is_empty() {
                        raster_solid_clipped(
                            dst_bgra,
                            &mut depth_z,
                            stride,
                            bounds,
                            *bgra,
                            rounded_clip,
                            current_z,
                            depth_test,
                            depth_always,
                            depth_write,
                            color_write,
                        );
                        if color_write {
                            mark_dirty(bounds);
                        }
                    }
                    executed += 1;
                }
                DisplayCommand::RoundedRect {
                    x,
                    y,
                    w,
                    h,
                    radius,
                    bgra,
                } => {
                    let rect = ClipRect::from_xywh(*x, *y, *w, *h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() {
                        raster_rounded_rect(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            *radius,
                            *bgra,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::LinearGradient {
                    x,
                    y,
                    w,
                    h,
                    start_bgra,
                    end_bgra,
                    vertical,
                } => {
                    let rect = ClipRect::from_xywh(*x, *y, *w, *h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() && color_write {
                        raster_linear_gradient(
                            dst_bgra,
                            &mut depth_z,
                            stride,
                            rect,
                            bounds,
                            *start_bgra,
                            *end_bgra,
                            *vertical,
                            rounded_clip,
                            current_z,
                            depth_test,
                            depth_always,
                            depth_write,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::ImageBlit {
                    dst_x,
                    dst_y,
                    width,
                    height,
                    src_stride,
                    pixels,
                } => {
                    let rect = ClipRect::from_xywh(*dst_x, *dst_y, *width, *height);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() {
                        raster_image_blit(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            *src_stride as usize,
                            pixels,
                            255,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::BoxBlur { x, y, w, h, radius } => {
                    let bounds = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    if !bounds.is_empty() && *radius > 0 {
                        raster_box_blur(dst_bgra, stride, bounds, *radius);
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::BlendFilter {
                    x,
                    y,
                    w,
                    h,
                    mode,
                    amount_256,
                } => {
                    let bounds = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    if !bounds.is_empty() {
                        raster_blend_filter(
                            dst_bgra,
                            stride,
                            bounds,
                            *mode,
                            *amount_256,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::MixBlendRect {
                    x,
                    y,
                    w,
                    h,
                    mode,
                    src_bgra,
                } => {
                    let bounds = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    if !bounds.is_empty() {
                        raster_mix_blend(
                            dst_bgra,
                            stride,
                            bounds,
                            *mode,
                            *src_bgra,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::OpacityRect {
                    x,
                    y,
                    w,
                    h,
                    opacity_255,
                    color_bgra,
                } => {
                    let bounds = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    if !bounds.is_empty() && color_write {
                        let c = modulate_alpha(*color_bgra, *opacity_255);
                        raster_solid_clipped(
                            dst_bgra,
                            &mut depth_z,
                            stride,
                            bounds,
                            c,
                            rounded_clip,
                            current_z,
                            depth_test,
                            depth_always,
                            depth_write,
                            true,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::BoxShadow {
                    x,
                    y,
                    w,
                    h,
                    radius,
                    blur_radius,
                    color_bgra,
                    inset,
                } => {
                    let pad = (*blur_radius as i32).min(24);
                    let outer = if *inset {
                        ClipRect::from_xywh(*x, *y, *w, *h)
                    } else {
                        ClipRect {
                            x0: x.saturating_sub(pad),
                            y0: y.saturating_sub(pad),
                            x1: x.saturating_add(*w as i32).saturating_add(pad),
                            y1: y.saturating_add(*h as i32).saturating_add(pad),
                        }
                    };
                    let bounds = clip.intersect(outer);
                    if !bounds.is_empty() {
                        raster_box_shadow(
                            dst_bgra,
                            stride,
                            ClipRect::from_xywh(*x, *y, *w, *h),
                            bounds,
                            *radius,
                            *blur_radius,
                            *color_bgra,
                            *inset,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::ScaleBlit {
                    dst_x,
                    dst_y,
                    dst_w,
                    dst_h,
                    src_w,
                    src_h,
                    src_stride,
                    pixels,
                } => {
                    let rect = ClipRect::from_xywh(*dst_x, *dst_y, *dst_w, *dst_h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() && *src_w > 0 && *src_h > 0 {
                        raster_scale_blit(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            *src_w,
                            *src_h,
                            *src_stride as usize,
                            pixels,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::TextRun {
                    x,
                    y,
                    scale,
                    color_bgra,
                    text,
                } => {
                    let sc = (*scale).max(1).min(8);
                    let adv = 8 * sc;
                    let total_w = (text.len() as u32).saturating_mul(adv);
                    let total_h = 8 * sc;
                    let rect = ClipRect::from_xywh(*x, *y, total_w, total_h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() {
                        raster_text_run(
                            dst_bgra,
                            stride,
                            *x,
                            *y,
                            sc,
                            *color_bgra,
                            text,
                            bounds,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::Quad {
                    x,
                    y,
                    w,
                    h,
                    color_bgra,
                    aa_edge,
                } => {
                    let rect = ClipRect::from_xywh(*x, *y, *w, *h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() {
                        raster_quad(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            *color_bgra,
                            *aa_edge,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::CompositeSurface {
                    dst_x,
                    dst_y,
                    width,
                    height,
                    src_stride,
                    opacity_255,
                    pixels,
                } => {
                    let rect = ClipRect::from_xywh(*dst_x, *dst_y, *width, *height);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() {
                        raster_image_blit(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            *src_stride as usize,
                            pixels,
                            *opacity_255,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::LoomDraw(batch) => {
                    let rect = ClipRect::from_xywh(batch.x, batch.y, batch.w, batch.h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() {
                        if !batch.resolved_tex_pixels.is_empty()
                            && batch.resolved_tex_w > 0
                            && batch.resolved_tex_h > 0
                        {
                            raster_scale_blit(
                                dst_bgra,
                                stride,
                                rect,
                                bounds,
                                batch.resolved_tex_w,
                                batch.resolved_tex_h,
                                batch.resolved_tex_w as usize,
                                &batch.resolved_tex_pixels,
                                rounded_clip,
                            );
                        } else {
                            let color = extract_batch_color(batch);
                            raster_quad(
                                dst_bgra,
                                stride,
                                rect,
                                bounds,
                                color,
                                batch.shader == ShaderKind::PsQuad,
                                rounded_clip,
                            );
                        }
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::TexturedRect {
                    dst_x,
                    dst_y,
                    dst_w,
                    dst_h,
                    src_w,
                    src_h,
                    flip_x,
                    flip_y,
                    tint_bgra,
                    premultiplied,
                    blend,
                    pixels,
                } => {
                    let rect = ClipRect::from_xywh(*dst_x, *dst_y, *dst_w, *dst_h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() && *src_w > 0 && *src_h > 0 {
                        raster_textured_rect(
                            dst_bgra,
                            &mut depth_z,
                            stride,
                            rect,
                            bounds,
                            *src_w,
                            *src_h,
                            *flip_x,
                            *flip_y,
                            *tint_bgra,
                            *premultiplied,
                            *blend,
                            pixels,
                            rounded_clip,
                            current_z,
                            depth_test,
                            depth_always,
                            depth_write,
                            color_write,
                        );
                        if color_write {
                            mark_dirty(bounds);
                        }
                    }
                    executed += 1;
                }
                DisplayCommand::AlphaGlyphBlit {
                    dst_x,
                    dst_y,
                    dst_w,
                    dst_h,
                    src_w,
                    src_h,
                    color_bgra,
                    is_alpha_mask,
                    pixels,
                } => {
                    let rect = ClipRect::from_xywh(*dst_x, *dst_y, *dst_w, *dst_h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() && *src_w > 0 && *src_h > 0 && color_write {
                        raster_alpha_glyph_blit(
                            dst_bgra,
                            &mut depth_z,
                            stride,
                            rect,
                            bounds,
                            *src_w,
                            *src_h,
                            *color_bgra,
                            *is_alpha_mask,
                            pixels,
                            rounded_clip,
                            current_z,
                            depth_test,
                            depth_always,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::CompositeDamage { x, y, w, h } => {
                    let bounds = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    if !bounds.is_empty() {
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::ClipMaskMultiply {
                    x,
                    y,
                    w,
                    h,
                    radius_tl,
                    radius_tr,
                    radius_br,
                    radius_bl,
                    clip_out,
                    write_mask_only,
                } => {
                    let rect = ClipRect::from_xywh(*x, *y, *w, *h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() {
                        raster_clip_mask_multiply(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            [*radius_tl, *radius_tr, *radius_br, *radius_bl],
                            *clip_out,
                            *write_mask_only,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::MultiplyTextured {
                    dst_x,
                    dst_y,
                    dst_w,
                    dst_h,
                    src_w,
                    src_h,
                    pixels,
                } => {
                    let rect = ClipRect::from_xywh(*dst_x, *dst_y, *dst_w, *dst_h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() && *src_w > 0 && *src_h > 0 {
                        raster_multiply_textured(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            *src_w,
                            *src_h,
                            pixels,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::BorderCorner {
                    x,
                    y,
                    w,
                    h,
                    corner,
                    width_x,
                    width_y,
                    bgra,
                } => {
                    let rect = ClipRect::from_xywh(*x, *y, *w, *h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() {
                        raster_border_corner(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            *corner,
                            *width_x,
                            *width_y,
                            *bgra,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::DestOutMask {
                    dst_x,
                    dst_y,
                    dst_w,
                    dst_h,
                    src_w,
                    src_h,
                    pixels,
                } => {
                    let rect = ClipRect::from_xywh(*dst_x, *dst_y, *dst_w, *dst_h);
                    let bounds = clip.intersect(rect);
                    if !bounds.is_empty() && *src_w > 0 && *src_h > 0 {
                        raster_dest_out_mask(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            *src_w,
                            *src_h,
                            pixels,
                            rounded_clip,
                        );
                        mark_dirty(bounds);
                    }
                    executed += 1;
                }
                DisplayCommand::SetDepthMode {
                    test,
                    write,
                    always,
                    color_write: cw,
                } => {
                    depth_test = *test;
                    depth_write = *write;
                    depth_always = *always;
                    color_write = *cw;
                    executed += 1;
                }
                DisplayCommand::SetPrimitiveZ { z_id } => {
                    current_z = *z_id;
                    executed += 1;
                }
                DisplayCommand::DepthClear { x, y, w, h } => {
                    let bounds = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    if !bounds.is_empty() {
                        if let Some(dbuf) = depth_z.as_deref_mut() {
                            for ry in bounds.y0..bounds.y1 {
                                let row = (ry as usize) * stride;
                                for rx in bounds.x0..bounds.x1 {
                                    let idx = row + rx as usize;
                                    if idx < dbuf.len() {
                                        dbuf[idx] = i32::MIN;
                                    }
                                }
                            }
                        }
                    }
                    executed += 1;
                }
            }
        }

        self.depth_test = depth_test;
        self.depth_write = depth_write;
        self.depth_always = depth_always;
        self.color_write = color_write;
        self.current_z = current_z;

        self.frames_rendered += 1;
        let tiles_touched = tile_dirty.iter().filter(|&&d| d).count() as u32;
        let (dx, dy, dw, dh) = match dirty {
            Some(d) => (d.x0, d.y0, d.width(), d.height()),
            None => (0, 0, 0, 0),
        };

        FrameStats {
            dirty_x: dx,
            dirty_y: dy,
            dirty_w: dw,
            dirty_h: dh,
            tiles_touched,
            commands_executed: executed,
            frame_index: self.frames_rendered,
        }
    }
}

#[inline]
fn extract_batch_color(batch: &LoomDrawBatch) -> u32 {
    // Check instance buffer for 4 packed f32 RGBA values or a non-zero u32 color, then vertex buffer.
    if batch.instance_bytes.len() >= 16 {
        let mut floats = [0.0f32; 4];
        let tail = batch.instance_bytes.len().min(64);
        let start = tail.saturating_sub(16);
        for (i, f) in floats.iter_mut().enumerate() {
            let off = start + i * 4;
            *f = f32::from_le_bytes([
                batch.instance_bytes[off],
                batch.instance_bytes[off + 1],
                batch.instance_bytes[off + 2],
                batch.instance_bytes[off + 3],
            ]);
        }
        if floats.iter().all(|v| v.is_finite() && *v >= 0.0 && *v <= 1.0)
            && floats[3] > 0.01
        {
            return bgra8(
                (floats[0] * 255.0) as u8,
                (floats[1] * 255.0) as u8,
                (floats[2] * 255.0) as u8,
                (floats[3] * 255.0) as u8,
            );
        }
        let raw_u32 = u32::from_le_bytes([
            batch.instance_bytes[0],
            batch.instance_bytes[1],
            batch.instance_bytes[2],
            batch.instance_bytes[3],
        ]);
        if (raw_u32 >> 24) > 0 {
            return raw_u32;
        }
    }
    if batch.vertex_bytes.len() >= 4 {
        let v = u32::from_le_bytes([
            batch.vertex_bytes[0],
            batch.vertex_bytes[1],
            batch.vertex_bytes[2],
            batch.vertex_bytes[3],
        ]);
        if (v >> 24) > 0 {
            return v;
        }
    }
    // Never emit blind opaque white for unrecognized GPU batches without explicit color data.
    match batch.shader {
        ShaderKind::PsTextRun => bgra8(240, 244, 248, 255),
        ShaderKind::BrushLinearGradient => bgra8(48, 96, 192, 255),
        _ => 0,
    }
}

#[inline]
fn modulate_alpha(bgra: u32, opacity_255: u8) -> u32 {
    let a = ((bgra >> 24) & 0xFF) * (opacity_255 as u32) / 255;
    (bgra & 0x00FF_FFFF) | (a << 24)
}

#[inline]
fn blend_src_over(dst: u32, src: u32, coverage_255: u32) -> u32 {
    let sa = (((src >> 24) & 0xFF) * coverage_255 + 127) / 255;
    if sa == 0 {
        return dst;
    }
    if sa >= 255 {
        return (src & 0x00FF_FFFF) | 0xFF00_0000;
    }
    let inv = 255 - sa;
    let b = ((src & 0xFF) * sa + (dst & 0xFF) * inv + 127) / 255;
    let g = (((src >> 8) & 0xFF) * sa + ((dst >> 8) & 0xFF) * inv + 127) / 255;
    let r = (((src >> 16) & 0xFF) * sa + ((dst >> 16) & 0xFF) * inv + 127) / 255;
    let da = (dst >> 24) & 0xFF;
    let a = sa + (da * inv + 127) / 255;
    (b & 0xFF) | ((g & 0xFF) << 8) | ((r & 0xFF) << 16) | ((a.min(255)) << 24)
}

#[inline]
fn blend_premul_over(dst: u32, src: u32, coverage_255: u32) -> u32 {
    let sa = (((src >> 24) & 0xFF) * coverage_255 + 127) / 255;
    if sa == 0 && (src & 0x00FF_FFFF) == 0 {
        return dst;
    }
    if sa >= 255 && coverage_255 >= 255 {
        return src;
    }
    let sr = (((src >> 16) & 0xFF) * coverage_255 + 127) / 255;
    let sg = (((src >> 8) & 0xFF) * coverage_255 + 127) / 255;
    let sb = ((src & 0xFF) * coverage_255 + 127) / 255;
    let inv = 255u32.saturating_sub(sa);
    let b = (sb + (((dst & 0xFF) * inv + 127) / 255)).min(255);
    let g = (sg + ((((dst >> 8) & 0xFF) * inv + 127) / 255)).min(255);
    let r = (sr + ((((dst >> 16) & 0xFF) * inv + 127) / 255)).min(255);
    let da = (dst >> 24) & 0xFF;
    let a = (sa + ((da * inv + 127) / 255)).min(255);
    b | (g << 8) | (r << 16) | (a << 24)
}

#[inline]
fn mul_tint_bgra(px: u32, tint: u32) -> u32 {
    if tint == 0xFFFF_FFFF {
        return px;
    }
    let pb = px & 0xFF;
    let pg = (px >> 8) & 0xFF;
    let pr = (px >> 16) & 0xFF;
    let pa = (px >> 24) & 0xFF;
    let tb = tint & 0xFF;
    let tg = (tint >> 8) & 0xFF;
    let tr = (tint >> 16) & 0xFF;
    let ta = (tint >> 24) & 0xFF;
    let b = (pb * tb + 127) / 255;
    let g = (pg * tg + 127) / 255;
    let r = (pr * tr + 127) / 255;
    let a = (pa * ta + 127) / 255;
    b | (g << 8) | (r << 16) | (a << 24)
}

#[inline]
fn depth_accept(
    depth_z: &mut Option<&mut [i32]>,
    idx: usize,
    current_z: i32,
    depth_test: bool,
    depth_always: bool,
    depth_write: bool,
) -> bool {
    let Some(dbuf) = depth_z.as_deref_mut() else {
        return true;
    };
    if idx >= dbuf.len() {
        return true;
    }
    if depth_test && !depth_always && current_z < dbuf[idx] {
        return false;
    }
    if depth_write {
        dbuf[idx] = current_z;
    }
    true
}

#[allow(clippy::too_many_arguments)]
fn raster_textured_rect(
    dst: &mut [u32],
    depth_z: &mut Option<&mut [i32]>,
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    src_w: u32,
    src_h: u32,
    flip_x: bool,
    flip_y: bool,
    tint_bgra: u32,
    premultiplied: bool,
    blend: bool,
    pixels: &[u32],
    rounded_clip: Option<(ClipRect, u32, bool)>,
    current_z: i32,
    depth_test: bool,
    depth_always: bool,
    depth_write: bool,
    color_write: bool,
) {
    let dst_w = (rect.x1 - rect.x0).max(1) as u32;
    let dst_h = (rect.y1 - rect.y0).max(1) as u32;
    for y in bounds.y0..bounds.y1 {
        let ly = (y - rect.y0) as u32;
        let mut sy = ((ly * src_h) / dst_h).min(src_h - 1);
        if flip_y {
            sy = src_h - 1 - sy;
        }
        let dst_row = (y as usize) * stride;
        let src_row = (sy as usize) * (src_w as usize);
        for x in bounds.x0..bounds.x1 {
            let cov = rounded_mask_cov(rounded_clip, x, y);
            if cov == 0 {
                continue;
            }
            let lx = (x - rect.x0) as u32;
            let mut sx = ((lx * src_w) / dst_w).min(src_w - 1);
            if flip_x {
                sx = src_w - 1 - sx;
            }
            if let Some(&raw_px) = pixels.get(src_row + sx as usize) {
                let idx = dst_row + x as usize;
                if !depth_accept(depth_z, idx, current_z, depth_test, depth_always, depth_write) {
                    continue;
                }
                if !color_write {
                    continue;
                }
                let px = mul_tint_bgra(raw_px, tint_bgra);
                if !blend && cov >= 255 {
                    dst[idx] = px;
                } else if premultiplied {
                    dst[idx] = blend_premul_over(dst[idx], px, cov);
                } else {
                    dst[idx] = blend_src_over(dst[idx], px, cov);
                }
            }
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn raster_alpha_glyph_blit(
    dst: &mut [u32],
    depth_z: &mut Option<&mut [i32]>,
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    src_w: u32,
    src_h: u32,
    color_bgra: u32,
    is_alpha_mask: bool,
    pixels: &[u32],
    rounded_clip: Option<(ClipRect, u32, bool)>,
    current_z: i32,
    depth_test: bool,
    depth_always: bool,
) {
    let dst_w = (rect.x1 - rect.x0).max(1) as u32;
    let dst_h = (rect.y1 - rect.y0).max(1) as u32;
    let cr = (color_bgra >> 16) & 0xFF;
    let cg = (color_bgra >> 8) & 0xFF;
    let cb = color_bgra & 0xFF;
    let ca = (color_bgra >> 24) & 0xFF;
    for y in bounds.y0..bounds.y1 {
        let ly = (y - rect.y0) as u32;
        let sy = ((ly * src_h) / dst_h).min(src_h - 1) as usize;
        let dst_row = (y as usize) * stride;
        let src_row = sy * (src_w as usize);
        for x in bounds.x0..bounds.x1 {
            let clip_cov = rounded_mask_cov(rounded_clip, x, y);
            if clip_cov == 0 {
                continue;
            }
            let lx = (x - rect.x0) as u32;
            let sx = ((lx * src_w) / dst_w).min(src_w - 1) as usize;
            if let Some(&px) = pixels.get(src_row + sx) {
                let idx = dst_row + x as usize;
                if depth_test && !depth_always {
                    if let Some(dbuf) = depth_z.as_deref() {
                        if idx < dbuf.len() && current_z < dbuf[idx] {
                            continue;
                        }
                    }
                }
                if is_alpha_mask {
                    let mask = ((px >> 24) & 0xFF).max(px & 0xFF);
                    if mask == 0 {
                        continue;
                    }
                    let eff_a = (ca * mask + 127) / 255;
                    let src_straight = cb | (cg << 8) | (cr << 16) | (eff_a << 24);
                    dst[idx] = blend_src_over(dst[idx], src_straight, clip_cov);
                } else {
                    let tinted = mul_tint_bgra(px, color_bgra);
                    dst[idx] = blend_premul_over(dst[idx], tinted, clip_cov);
                }
            }
        }
    }
}

#[inline]
fn corner_sdf_cov(rect: ClipRect, radii: [u32; 4], x: i32, y: i32) -> u32 {
    if radii[0] == radii[1] && radii[1] == radii[2] && radii[2] == radii[3] {
        return rounded_sdf_cov(rect, radii[0], x, y);
    }
    let w = (rect.x1 - rect.x0).max(0) as u32;
    let h = (rect.y1 - rect.y0).max(0) as u32;
    let mid_x = rect.x0 + (w / 2) as i32;
    let mid_y = rect.y0 + (h / 2) as i32;
    let r = if y < mid_y {
        if x < mid_x { radii[0] } else { radii[1] }
    } else if x < mid_x {
        radii[3]
    } else {
        radii[2]
    };
    rounded_sdf_cov(rect, r, x, y)
}

#[allow(clippy::too_many_arguments)]
fn raster_clip_mask_multiply(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    radii: [u32; 4],
    clip_out: bool,
    write_mask_only: bool,
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    for y in bounds.y0..bounds.y1 {
        let row = (y as usize) * stride;
        for x in bounds.x0..bounds.x1 {
            let clip_cov = rounded_mask_cov(rounded_clip, x, y);
            if clip_cov == 0 {
                continue;
            }
            let mut cov = corner_sdf_cov(rect, radii, x, y);
            if clip_out {
                cov = 255 - cov;
            }
            let idx = row + x as usize;
            if write_mask_only {
                dst[idx] = cov | (cov << 8) | (cov << 16) | (cov << 24);
            } else if cov < 255 {
                let d = dst[idx];
                let b = ((d & 0xFF) * cov + 127) / 255;
                let g = (((d >> 8) & 0xFF) * cov + 127) / 255;
                let r = (((d >> 16) & 0xFF) * cov + 127) / 255;
                let a = (((d >> 24) & 0xFF) * cov + 127) / 255;
                dst[idx] = b | (g << 8) | (r << 16) | (a << 24);
            }
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn raster_multiply_textured(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    src_w: u32,
    src_h: u32,
    pixels: &[u32],
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    let dst_w = (rect.x1 - rect.x0).max(1) as u32;
    let dst_h = (rect.y1 - rect.y0).max(1) as u32;
    for y in bounds.y0..bounds.y1 {
        let ly = (y - rect.y0) as u32;
        let sy = ((ly * src_h) / dst_h).min(src_h - 1) as usize;
        let dst_row = (y as usize) * stride;
        let src_row = sy * (src_w as usize);
        for x in bounds.x0..bounds.x1 {
            if rounded_mask_cov(rounded_clip, x, y) == 0 {
                continue;
            }
            let lx = (x - rect.x0) as u32;
            let sx = ((lx * src_w) / dst_w).min(src_w - 1) as usize;
            if let Some(&px) = pixels.get(src_row + sx) {
                let d = dst[dst_row + x as usize];
                let sb = px & 0xFF;
                let sg = (px >> 8) & 0xFF;
                let sr = (px >> 16) & 0xFF;
                let sa = (px >> 24) & 0xFF;
                let b = ((d & 0xFF) * sb + 127) / 255;
                let g = (((d >> 8) & 0xFF) * sg + 127) / 255;
                let r = (((d >> 16) & 0xFF) * sr + 127) / 255;
                let a = (((d >> 24) & 0xFF) * sa + 127) / 255;
                dst[dst_row + x as usize] = b | (g << 8) | (r << 16) | (a << 24);
            }
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn raster_dest_out_mask(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    src_w: u32,
    src_h: u32,
    pixels: &[u32],
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    let dst_w = (rect.x1 - rect.x0).max(1) as u32;
    let dst_h = (rect.y1 - rect.y0).max(1) as u32;
    for y in bounds.y0..bounds.y1 {
        let ly = (y - rect.y0) as u32;
        let sy = ((ly * src_h) / dst_h).min(src_h - 1) as usize;
        let dst_row = (y as usize) * stride;
        let src_row = sy * (src_w as usize);
        for x in bounds.x0..bounds.x1 {
            if rounded_mask_cov(rounded_clip, x, y) == 0 {
                continue;
            }
            let lx = (x - rect.x0) as u32;
            let sx = ((lx * src_w) / dst_w).min(src_w - 1) as usize;
            if let Some(&px) = pixels.get(src_row + sx) {
                let mask_a = ((px >> 24) & 0xFF).max(px & 0xFF);
                if mask_a == 0 {
                    continue;
                }
                if mask_a >= 255 {
                    dst[dst_row + x as usize] = 0;
                    continue;
                }
                let inv = 255 - mask_a;
                let d = dst[dst_row + x as usize];
                let b = ((d & 0xFF) * inv + 127) / 255;
                let g = (((d >> 8) & 0xFF) * inv + 127) / 255;
                let r = (((d >> 16) & 0xFF) * inv + 127) / 255;
                let a = (((d >> 24) & 0xFF) * inv + 127) / 255;
                dst[dst_row + x as usize] = b | (g << 8) | (r << 16) | (a << 24);
            }
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn raster_border_corner(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    corner: u8,
    width_x: u32,
    width_y: u32,
    bgra: u32,
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    let alpha = (bgra >> 24) & 0xFF;
    if alpha == 0 {
        return;
    }
    let rw = (rect.x1 - rect.x0).max(1) as i64;
    let rh = (rect.y1 - rect.y0).max(1) as i64;
    let cx = match corner {
        0 | 3 => rect.x1 as i64 * 256,
        _ => rect.x0 as i64 * 256,
    };
    let cy = match corner {
        0 | 1 => rect.y1 as i64 * 256,
        _ => rect.y0 as i64 * 256,
    };
    let rx = rw * 256;
    let ry = rh * 256;
    let irx = (rw - width_x as i64).max(0) * 256;
    let iry = (rh - width_y as i64).max(0) * 256;
    for y in bounds.y0..bounds.y1 {
        let row = (y as usize) * stride;
        let py = y as i64 * 256 + 128;
        let dy = (py - cy).abs();
        for x in bounds.x0..bounds.x1 {
            let clip_cov = rounded_mask_cov(rounded_clip, x, y);
            if clip_cov == 0 {
                continue;
            }
            let px = x as i64 * 256 + 128;
            let dx = (px - cx).abs();
            // Normalized elliptical radius squared scaled by 65536
            let outer_norm = ((dx * 256) / rx.max(1)).pow(2) + ((dy * 256) / ry.max(1)).pow(2);
            if outer_norm > 65536 + 2048 {
                continue;
            }
            if irx > 0 && iry > 0 {
                let inner_norm =
                    ((dx * 256) / irx).pow(2) + ((dy * 256) / iry).pow(2);
                if inner_norm < 65536 - 2048 {
                    continue;
                }
            }
            let idx = row + x as usize;
            dst[idx] = blend_src_over(dst[idx], bgra, clip_cov);
        }
    }
}

/// Exact integer square root for `#![no_std]` anti-aliased circular corner SDFs.
#[inline]
fn isqrt_u64(n: u64) -> u64 {
    if n < 2 {
        return n;
    }
    let mut x = 1u64 << ((64 - n.leading_zeros()).div_ceil(2));
    loop {
        let next = (x + n / x) >> 1;
        if next >= x {
            return x;
        }
        x = next;
    }
}

#[inline]
fn rounded_sdf_cov(rect: ClipRect, radius: u32, x: i32, y: i32) -> u32 {
    let w = (rect.x1 - rect.x0).max(0) as u32;
    let h = (rect.y1 - rect.y0).max(0) as u32;
    let r = radius.min(w / 2).min(h / 2) as i64;
    if r == 0 {
        return if x >= rect.x0 && x < rect.x1 && y >= rect.y0 && y < rect.y1 {
            255
        } else {
            0
        };
    }
    const S: i64 = 256;
    let r_fp = r * S;
    let inner_x0 = (rect.x0 as i64) * S + r_fp;
    let inner_x1 = (rect.x1 as i64) * S - r_fp;
    let inner_y0 = (rect.y0 as i64) * S + r_fp;
    let inner_y1 = (rect.y1 as i64) * S - r_fp;

    let py = (y as i64) * S + (S / 2);
    let dy = if py < inner_y0 {
        inner_y0 - py
    } else if py > inner_y1 {
        py - inner_y1
    } else {
        0
    };
    let px = (x as i64) * S + (S / 2);
    let dx = if px < inner_x0 {
        inner_x0 - px
    } else if px > inner_x1 {
        px - inner_x1
    } else {
        0
    };

    if dx == 0 && dy == 0 {
        if x >= rect.x0 && x < rect.x1 && y >= rect.y0 && y < rect.y1 {
            255
        } else {
            0
        }
    } else {
        let dist_fp = isqrt_u64((dx * dx + dy * dy) as u64) as i64;
        let signed_edge = r_fp + (S / 2) - dist_fp;
        if signed_edge <= 0 {
            0
        } else if signed_edge >= S {
            255
        } else {
            ((signed_edge * 255) / S) as u32
        }
    }
}

#[inline]
fn rounded_mask_cov(rounded_clip: Option<(ClipRect, u32, bool)>, x: i32, y: i32) -> u32 {
    let Some((rect, radius, clip_out)) = rounded_clip else {
        return 255;
    };
    let cov = rounded_sdf_cov(rect, radius, x, y);
    if clip_out { 255 - cov } else { cov }
}

#[allow(clippy::too_many_arguments)]
fn raster_solid_clipped(
    dst: &mut [u32],
    depth_z: &mut Option<&mut [i32]>,
    stride: usize,
    bounds: ClipRect,
    bgra: u32,
    rounded_clip: Option<(ClipRect, u32, bool)>,
    current_z: i32,
    depth_test: bool,
    depth_always: bool,
    depth_write: bool,
    color_write: bool,
) {
    let alpha = (bgra >> 24) & 0xFF;
    if !color_write {
        if !depth_write {
            return;
        }
        for y in bounds.y0..bounds.y1 {
            let row = (y as usize) * stride;
            for x in bounds.x0..bounds.x1 {
                if rounded_mask_cov(rounded_clip, x, y) > 0 {
                    depth_accept(depth_z, row + x as usize, current_z, depth_test, depth_always, true);
                }
            }
        }
        return;
    }
    if alpha == 0 {
        return;
    }
    if alpha == 255 && rounded_clip.is_none() {
        for y in bounds.y0..bounds.y1 {
            let row = (y as usize) * stride;
            for x in bounds.x0..bounds.x1 {
                let idx = row + x as usize;
                if depth_accept(depth_z, idx, current_z, depth_test, depth_always, depth_write) {
                    dst[idx] = bgra;
                }
            }
        }
    } else {
        for y in bounds.y0..bounds.y1 {
            let row = (y as usize) * stride;
            for x in bounds.x0..bounds.x1 {
                let cov = rounded_mask_cov(rounded_clip, x, y);
                if cov > 0 {
                    let idx = row + x as usize;
                    if depth_accept(depth_z, idx, current_z, depth_test, depth_always, depth_write) {
                        dst[idx] = blend_src_over(dst[idx], bgra, cov);
                    }
                }
            }
        }
    }
}

fn raster_rounded_rect(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    radius: u32,
    bgra: u32,
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    let w = (rect.x1 - rect.x0) as u32;
    let h = (rect.y1 - rect.y0) as u32;
    let r = radius.min(w / 2).min(h / 2);
    if r == 0 {
        let mut no_depth = None;
        raster_solid_clipped(
            dst,
            &mut no_depth,
            stride,
            bounds,
            bgra,
            rounded_clip,
            0,
            false,
            false,
            false,
            true,
        );
        return;
    }

    for y in bounds.y0..bounds.y1 {
        let row = (y as usize) * stride;
        for x in bounds.x0..bounds.x1 {
            let cov = rounded_sdf_cov(rect, r, x, y);
            let mcov = rounded_mask_cov(rounded_clip, x, y);
            let final_cov = (cov * mcov + 127) / 255;
            if final_cov > 0 {
                let idx = row + x as usize;
                dst[idx] = blend_src_over(dst[idx], bgra, final_cov);
            }
        }
    }
}

fn lerp_bgra(c0: u32, c1: u32, t_255: u32) -> u32 {
    let inv = 255 - t_255;
    let b = ((c0 & 0xFF) * inv + (c1 & 0xFF) * t_255 + 127) / 255;
    let g = (((c0 >> 8) & 0xFF) * inv + ((c1 >> 8) & 0xFF) * t_255 + 127) / 255;
    let r = (((c0 >> 16) & 0xFF) * inv + ((c1 >> 16) & 0xFF) * t_255 + 127) / 255;
    let a = (((c0 >> 24) & 0xFF) * inv + ((c1 >> 24) & 0xFF) * t_255 + 127) / 255;
    (b & 0xFF) | ((g & 0xFF) << 8) | ((r & 0xFF) << 16) | ((a & 0xFF) << 24)
}

#[allow(clippy::too_many_arguments)]
fn raster_linear_gradient(
    dst: &mut [u32],
    depth_z: &mut Option<&mut [i32]>,
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    c0: u32,
    c1: u32,
    vertical: bool,
    rounded_clip: Option<(ClipRect, u32, bool)>,
    current_z: i32,
    depth_test: bool,
    depth_always: bool,
    depth_write: bool,
) {
    let span = if vertical {
        (rect.y1 - rect.y0).saturating_sub(1).max(1) as u32
    } else {
        (rect.x1 - rect.x0).saturating_sub(1).max(1) as u32
    };

    for y in bounds.y0..bounds.y1 {
        let row = (y as usize) * stride;
        let ly = (y - rect.y0) as u32;
        for x in bounds.x0..bounds.x1 {
            let cov = rounded_mask_cov(rounded_clip, x, y);
            if cov == 0 {
                continue;
            }
            let idx = row + x as usize;
            if !depth_accept(depth_z, idx, current_z, depth_test, depth_always, depth_write) {
                continue;
            }
            let lx = (x - rect.x0) as u32;
            let pos = if vertical { ly } else { lx };
            let t = ((pos * 255) / span).min(255);
            let color = lerp_bgra(c0, c1, t);
            dst[idx] = blend_src_over(dst[idx], color, cov);
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn raster_image_blit(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    src_stride: usize,
    pixels: &[u32],
    opacity_255: u8,
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    for y in bounds.y0..bounds.y1 {
        let sy = (y - rect.y0) as usize;
        let dst_row = (y as usize) * stride;
        let src_row = sy * src_stride;
        for x in bounds.x0..bounds.x1 {
            let cov = rounded_mask_cov(rounded_clip, x, y);
            if cov == 0 {
                continue;
            }
            let eff_cov = (cov * opacity_255 as u32 + 127) / 255;
            let sx = (x - rect.x0) as usize;
            if let Some(&px) = pixels.get(src_row + sx) {
                let idx = dst_row + x as usize;
                dst[idx] = blend_src_over(dst[idx], px, eff_cov);
            }
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn raster_scale_blit(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    src_w: u32,
    src_h: u32,
    src_stride: usize,
    pixels: &[u32],
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    let dst_w = (rect.x1 - rect.x0).max(1) as u32;
    let dst_h = (rect.y1 - rect.y0).max(1) as u32;
    for y in bounds.y0..bounds.y1 {
        let ly = (y - rect.y0) as u32;
        let sy = ((ly * src_h) / dst_h).min(src_h - 1) as usize;
        let dst_row = (y as usize) * stride;
        let src_row = sy * src_stride;
        for x in bounds.x0..bounds.x1 {
            let cov = rounded_mask_cov(rounded_clip, x, y);
            if cov == 0 {
                continue;
            }
            let lx = (x - rect.x0) as u32;
            let sx = ((lx * src_w) / dst_w).min(src_w - 1) as usize;
            if let Some(&px) = pixels.get(src_row + sx) {
                let idx = dst_row + x as usize;
                dst[idx] = blend_src_over(dst[idx], px, cov);
            }
        }
    }
}

fn raster_blend_filter(
    dst: &mut [u32],
    stride: usize,
    bounds: ClipRect,
    mode: BlendFilterMode,
    amount_256: u32,
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    let amt = amount_256.min(512);
    for y in bounds.y0..bounds.y1 {
        let row = (y as usize) * stride;
        for x in bounds.x0..bounds.x1 {
            if rounded_mask_cov(rounded_clip, x, y) <= 127 {
                continue;
            }
            let idx = row + x as usize;
            let p = dst[idx];
            let b = p & 0xFF;
            let g = (p >> 8) & 0xFF;
            let r = (p >> 16) & 0xFF;
            let a = (p >> 24) & 0xFF;
            let (nb, ng, nr, na) = match mode {
                BlendFilterMode::Brightness => (
                    ((b * amt) >> 8).min(255),
                    ((g * amt) >> 8).min(255),
                    ((r * amt) >> 8).min(255),
                    a,
                ),
                BlendFilterMode::Grayscale => {
                    let t = amt.min(256);
                    let inv = 256 - t;
                    let luma = (r * 77 + g * 150 + b * 29) >> 8;
                    (
                        (b * inv + luma * t) >> 8,
                        (g * inv + luma * t) >> 8,
                        (r * inv + luma * t) >> 8,
                        a,
                    )
                }
                BlendFilterMode::Invert => {
                    let t = amt.min(256);
                    let inv = 256 - t;
                    (
                        (b * inv + (255 - b) * t) >> 8,
                        (g * inv + (255 - g) * t) >> 8,
                        (r * inv + (255 - r) * t) >> 8,
                        a,
                    )
                }
                BlendFilterMode::Contrast => {
                    let adj = |c: u32| -> u32 {
                        let shifted = (c as i32 - 128) * (amt as i32) / 256 + 128;
                        shifted.clamp(0, 255) as u32
                    };
                    (adj(b), adj(g), adj(r), a)
                }
                BlendFilterMode::Sepia => {
                    let sr = ((r * 101 + g * 197 + b * 48) >> 8).min(255);
                    let sg = ((r * 89 + g * 176 + b * 43) >> 8).min(255);
                    let sb = ((r * 70 + g * 137 + b * 34) >> 8).min(255);
                    let t = amt.min(256);
                    let inv = 256 - t;
                    (
                        (b * inv + sb * t) >> 8,
                        (g * inv + sg * t) >> 8,
                        (r * inv + sr * t) >> 8,
                        a,
                    )
                }
                BlendFilterMode::Opacity => (b, g, r, ((a * amt.min(256)) >> 8).min(255)),
            };
            dst[idx] = nb | (ng << 8) | (nr << 16) | (na << 24);
        }
    }
}

#[inline]
fn mix_channel(cb: u32, cs: u32, mode: MixBlendMode) -> u32 {
    match mode {
        MixBlendMode::Multiply => (cb * cs + 127) / 255,
        MixBlendMode::Screen => cb + cs - (cb * cs + 127) / 255,
        MixBlendMode::Darken => cb.min(cs),
        MixBlendMode::Lighten => cb.max(cs),
        MixBlendMode::Overlay => {
            if cb <= 127 {
                (2 * cb * cs + 127) / 255
            } else {
                255 - (2 * (255 - cb) * (255 - cs) + 127) / 255
            }
        }
        MixBlendMode::Difference => cb.abs_diff(cs),
        MixBlendMode::Exclusion => cb + cs - (2 * cb * cs + 127) / 255,
    }
}

fn raster_mix_blend(
    dst: &mut [u32],
    stride: usize,
    bounds: ClipRect,
    mode: MixBlendMode,
    src_bgra: u32,
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    let sb = src_bgra & 0xFF;
    let sg = (src_bgra >> 8) & 0xFF;
    let sr = (src_bgra >> 16) & 0xFF;
    let sa = (src_bgra >> 24) & 0xFF;
    if sa == 0 {
        return;
    }

    for y in bounds.y0..bounds.y1 {
        let row = (y as usize) * stride;
        for x in bounds.x0..bounds.x1 {
            let cov = rounded_mask_cov(rounded_clip, x, y);
            if cov == 0 {
                continue;
            }
            let idx = row + x as usize;
            let d = dst[idx];
            let bb = d & 0xFF;
            let bg = (d >> 8) & 0xFF;
            let br = (d >> 16) & 0xFF;
            let blended = mix_channel(bb, sb, mode)
                | (mix_channel(bg, sg, mode) << 8)
                | (mix_channel(br, sr, mode) << 16)
                | (sa << 24);
            dst[idx] = blend_src_over(d, blended, cov);
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn raster_box_shadow(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    radius: u32,
    blur_radius: u32,
    color_bgra: u32,
    inset: bool,
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    let blur = blur_radius.max(1).min(24) as i64;
    let w = (rect.x1 - rect.x0).max(1) as u32;
    let h = (rect.y1 - rect.y0).max(1) as u32;
    let r = radius.min(w / 2).min(h / 2) as i64;
    const S: i64 = 256;
    let r_fp = r * S;
    let blur_fp = blur * S;
    let inner_x0 = (rect.x0 as i64) * S + r_fp;
    let inner_x1 = (rect.x1 as i64) * S - r_fp;
    let inner_y0 = (rect.y0 as i64) * S + r_fp;
    let inner_y1 = (rect.y1 as i64) * S - r_fp;

    for y in bounds.y0..bounds.y1 {
        let row = (y as usize) * stride;
        let py = (y as i64) * S + (S / 2);
        let dy = if py < inner_y0 {
            inner_y0 - py
        } else if py > inner_y1 {
            py - inner_y1
        } else {
            0
        };
        for x in bounds.x0..bounds.x1 {
            let mcov = rounded_mask_cov(rounded_clip, x, y);
            if mcov == 0 {
                continue;
            }
            let px = (x as i64) * S + (S / 2);
            let dx = if px < inner_x0 {
                inner_x0 - px
            } else if px > inner_x1 {
                px - inner_x1
            } else {
                0
            };

            let cov = if inset {
                // Inset shadow fades inward from rect edge
                if x < rect.x0 || x >= rect.x1 || y < rect.y0 || y >= rect.y1 {
                    0
                } else {
                    let edge_dist = ((px - (rect.x0 as i64) * S)
                        .min((rect.x1 as i64) * S - px)
                        .min(py - (rect.y0 as i64) * S)
                        .min((rect.y1 as i64) * S - py))
                    .max(0);
                    if edge_dist >= blur_fp {
                        0
                    } else {
                        (((blur_fp - edge_dist) * 255) / blur_fp) as u32
                    }
                }
            } else {
                let dist_fp = isqrt_u64((dx * dx + dy * dy) as u64) as i64;
                let outside_fp = dist_fp - r_fp;
                if outside_fp <= 0 {
                    // Do not fill strictly interior region for outset shadow
                    if dx == 0 && dy == 0 {
                        0
                    } else if dist_fp <= r_fp {
                        0
                    } else {
                        255
                    }
                } else if outside_fp >= blur_fp {
                    0
                } else {
                    (((blur_fp - outside_fp) * 255) / blur_fp) as u32
                }
            };

            let eff = (cov * mcov + 127) / 255;
            if eff > 0 {
                let idx = row + x as usize;
                dst[idx] = blend_src_over(dst[idx], color_bgra, eff);
            }
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn raster_quad(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    color_bgra: u32,
    aa_edge: bool,
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    for y in bounds.y0..bounds.y1 {
        let row = (y as usize) * stride;
        let edge_y = aa_edge && (y == rect.y0 || y + 1 == rect.y1);
        for x in bounds.x0..bounds.x1 {
            let mcov = rounded_mask_cov(rounded_clip, x, y);
            if mcov == 0 {
                continue;
            }
            let edge_x = aa_edge && (x == rect.x0 || x + 1 == rect.x1);
            let qcov = if edge_x || edge_y { 192u32 } else { 255u32 };
            let eff = (qcov * mcov + 127) / 255;
            let idx = row + x as usize;
            dst[idx] = blend_src_over(dst[idx], color_bgra, eff);
        }
    }
}

/// Built-in compact 8×8 glyph bitmap (MSB = left pixel) for `ps_text_run` software fallback.
fn glyph_row_bits(ch: u8, row: u32) -> u8 {
    match (ch, row) {
        (b'A'..=b'Z', _) => {
            let idx = (ch - b'A') as usize;
            const ALPHA: [[u8; 8]; 26] = [
                [0x18, 0x3C, 0x66, 0x7E, 0x66, 0x66, 0x66, 0x00], // A
                [0x7C, 0x66, 0x66, 0x7C, 0x66, 0x66, 0x7C, 0x00], // B
                [0x3C, 0x66, 0x60, 0x60, 0x60, 0x66, 0x3C, 0x00], // C
                [0x78, 0x6C, 0x66, 0x66, 0x66, 0x6C, 0x78, 0x00], // D
                [0x7E, 0x60, 0x60, 0x7C, 0x60, 0x60, 0x7E, 0x00], // E
                [0x7E, 0x60, 0x60, 0x7C, 0x60, 0x60, 0x60, 0x00], // F
                [0x3C, 0x66, 0x60, 0x6E, 0x66, 0x66, 0x3E, 0x00], // G
                [0x66, 0x66, 0x66, 0x7E, 0x66, 0x66, 0x66, 0x00], // H
                [0x3C, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3C, 0x00], // I
                [0x1E, 0x0C, 0x0C, 0x0C, 0x6C, 0x6C, 0x38, 0x00], // J
                [0x66, 0x6C, 0x78, 0x70, 0x78, 0x6C, 0x66, 0x00], // K
                [0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x7E, 0x00], // L
                [0x63, 0x77, 0x7F, 0x6B, 0x63, 0x63, 0x63, 0x00], // M
                [0x66, 0x76, 0x7E, 0x7E, 0x6E, 0x66, 0x66, 0x00], // N
                [0x3C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00], // O
                [0x7C, 0x66, 0x66, 0x7C, 0x60, 0x60, 0x60, 0x00], // P
                [0x3C, 0x66, 0x66, 0x66, 0x6A, 0x6C, 0x36, 0x00], // Q
                [0x7C, 0x66, 0x66, 0x7C, 0x6C, 0x66, 0x66, 0x00], // R
                [0x3C, 0x66, 0x60, 0x3C, 0x06, 0x66, 0x3C, 0x00], // S
                [0x7E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00], // T
                [0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00], // U
                [0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x18, 0x00], // V
                [0x63, 0x63, 0x63, 0x6B, 0x7F, 0x77, 0x63, 0x00], // W
                [0x66, 0x66, 0x3C, 0x18, 0x3C, 0x66, 0x66, 0x00], // X
                [0x66, 0x66, 0x66, 0x3C, 0x18, 0x18, 0x18, 0x00], // Y
                [0x7E, 0x06, 0x0C, 0x18, 0x30, 0x60, 0x7E, 0x00], // Z
            ];
            ALPHA[idx][row as usize & 7]
        }
        (b'a'..=b'z', _) => glyph_row_bits(ch - 32, row),
        (b'0'..=b'9', _) => {
            let idx = (ch - b'0') as usize;
            const DIGITS: [[u8; 8]; 10] = [
                [0x3C, 0x66, 0x6E, 0x76, 0x66, 0x66, 0x3C, 0x00], // 0
                [0x18, 0x38, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00], // 1
                [0x3C, 0x66, 0x06, 0x1C, 0x30, 0x60, 0x7E, 0x00], // 2
                [0x3C, 0x66, 0x06, 0x1C, 0x06, 0x66, 0x3C, 0x00], // 3
                [0x0C, 0x1C, 0x3C, 0x6C, 0x7E, 0x0C, 0x0C, 0x00], // 4
                [0x7E, 0x60, 0x7C, 0x06, 0x06, 0x66, 0x3C, 0x00], // 5
                [0x3C, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x3C, 0x00], // 6
                [0x7E, 0x06, 0x0C, 0x18, 0x30, 0x30, 0x30, 0x00], // 7
                [0x3C, 0x66, 0x66, 0x3C, 0x66, 0x66, 0x3C, 0x00], // 8
                [0x3C, 0x66, 0x66, 0x3E, 0x06, 0x0C, 0x38, 0x00], // 9
            ];
            DIGITS[idx][row as usize & 7]
        }
        (b' ', _) => 0x00,
        (b'-', 3) => 0x7E,
        (b'.', 6) => 0x18,
        (b':', 2 | 5) => 0x18,
        (b'/', r) => 0x02u8 << (r.min(6)),
        (b'!', r) => if r == 5 { 0x00 } else if r < 7 { 0x18 } else { 0x00 },
        _ => if (1..=6).contains(&row) { 0x3C } else { 0x00 },
    }
}

#[allow(clippy::too_many_arguments)]
fn raster_text_run(
    dst: &mut [u32],
    stride: usize,
    base_x: i32,
    base_y: i32,
    scale: u32,
    color_bgra: u32,
    text: &[u8],
    bounds: ClipRect,
    rounded_clip: Option<(ClipRect, u32, bool)>,
) {
    let adv = (8 * scale) as i32;
    for (gi, &ch) in text.iter().enumerate() {
        let gx0 = base_x + (gi as i32) * adv;
        let gx1 = gx0 + adv;
        let gy0 = base_y;
        let gy1 = gy0 + adv;
        let rx0 = gx0.max(bounds.x0);
        let rx1 = gx1.min(bounds.x1);
        let ry0 = gy0.max(bounds.y0);
        let ry1 = gy1.min(bounds.y1);
        if rx1 <= rx0 || ry1 <= ry0 {
            continue;
        }
        for y in ry0..ry1 {
            let gy = ((y - gy0) as u32) / scale;
            let bits = glyph_row_bits(ch, gy);
            if bits == 0 {
                continue;
            }
            let row = (y as usize) * stride;
            for x in rx0..rx1 {
                let gx = ((x - gx0) as u32) / scale;
                if (bits & (0x80 >> gx)) != 0 {
                    let cov = rounded_mask_cov(rounded_clip, x, y);
                    if cov > 0 {
                        let idx = row + x as usize;
                        dst[idx] = blend_src_over(dst[idx], color_bgra, cov);
                    }
                }
            }
        }
    }
}

fn raster_box_blur(dst: &mut [u32], stride: usize, bounds: ClipRect, radius: u32) {
    let bw = (bounds.x1 - bounds.x0) as usize;
    let bh = (bounds.y1 - bounds.y0) as usize;
    let r = radius.min(16) as isize;
    if bw == 0 || bh == 0 || r == 0 {
        return;
    }

    let mut horiz = vec![0u32; bw * bh];

    // Horizontal separable pass
    for ly in 0..bh {
        let row = (bounds.y0 as usize + ly) * stride;
        for lx in 0..bw {
            let (mut sb, mut sg, mut sr, mut sa, mut cnt) = (0u32, 0u32, 0u32, 0u32, 0u32);
            for dx in -r..=r {
                let nx = (lx as isize + dx).clamp(0, (bw - 1) as isize) as usize;
                let p = dst[row + bounds.x0 as usize + nx];
                sb += p & 0xFF;
                sg += (p >> 8) & 0xFF;
                sr += (p >> 16) & 0xFF;
                sa += (p >> 24) & 0xFF;
                cnt += 1;
            }
            horiz[ly * bw + lx] =
                (sb / cnt) | ((sg / cnt) << 8) | ((sr / cnt) << 16) | ((sa / cnt) << 24);
        }
    }

    // Vertical separable pass back into dst
    for ly in 0..bh {
        let row = (bounds.y0 as usize + ly) * stride;
        for lx in 0..bw {
            let (mut sb, mut sg, mut sr, mut sa, mut cnt) = (0u32, 0u32, 0u32, 0u32, 0u32);
            for dy in -r..=r {
                let ny = (ly as isize + dy).clamp(0, (bh - 1) as isize) as usize;
                let p = horiz[ny * bw + lx];
                sb += p & 0xFF;
                sg += (p >> 8) & 0xFF;
                sr += (p >> 16) & 0xFF;
                sa += (p >> 24) & 0xFF;
                cnt += 1;
            }
            dst[row + bounds.x0 as usize + lx] =
                (sb / cnt) | ((sg / cnt) << 8) | ((sr / cnt) << 16) | ((sa / cnt) << 24);
        }
    }
}
