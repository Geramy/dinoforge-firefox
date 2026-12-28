//! WebRender display-list compiler and tiled BGRA8 rasterizer with anti-aliased
//! circular rounded corners, linear gradients, separable box blur, clip stack,
//! and exact dirty-rect damage tracking.

use crate::shaders::{
    CompiledShaderBinary, LoomTargetIsa, ShaderCompileError, ShaderKind, compile_all_shaders,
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

/// WebRender frame display-list primitives executed by the Loom pipeline.
#[derive(Debug, Clone, PartialEq, Eq)]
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
    ClipPop,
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
    shaders: Option<[CompiledShaderBinary; 5]>,
    commands: Vec<DisplayCommand>,
    frames_rendered: u64,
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
    }

    pub fn push(&mut self, cmd: DisplayCommand) {
        self.commands.push(cmd);
    }

    /// Executes the recorded WebRender display list into `dst_bgra` and returns dirty bounds.
    pub fn end_frame_into(&mut self, dst_bgra: &mut [u32], stride_px: u32) -> FrameStats {
        let stride = stride_px as usize;
        if self.width == 0 || self.height == 0 || stride < self.width as usize {
            return FrameStats::default();
        }
        let required = stride.saturating_mul(self.height as usize);
        if dst_bgra.len() < required {
            return FrameStats::default();
        }

        let screen = ClipRect::from_xywh(0, 0, self.width, self.height);
        let mut clip_stack = vec![screen];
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

        for cmd in &self.commands {
            let clip = *clip_stack.last().unwrap_or(&screen);
            match cmd {
                DisplayCommand::ClipPush { x, y, w, h } => {
                    let next = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    clip_stack.push(next);
                    executed += 1;
                }
                DisplayCommand::ClipPop => {
                    if clip_stack.len() > 1 {
                        clip_stack.pop();
                    }
                    executed += 1;
                }
                DisplayCommand::Clear { bgra } => {
                    if !clip.is_empty() {
                        for y in clip.y0..clip.y1 {
                            let row = (y as usize) * stride;
                            for x in clip.x0..clip.x1 {
                                dst_bgra[row + x as usize] = *bgra;
                            }
                        }
                        mark_dirty(clip);
                    }
                    executed += 1;
                }
                DisplayCommand::SolidRect { x, y, w, h, bgra } => {
                    let bounds = clip.intersect(ClipRect::from_xywh(*x, *y, *w, *h));
                    if !bounds.is_empty() {
                        raster_solid(dst_bgra, stride, bounds, *bgra);
                        mark_dirty(bounds);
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
                        raster_rounded_rect(dst_bgra, stride, rect, bounds, *radius, *bgra);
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
                    if !bounds.is_empty() {
                        raster_linear_gradient(
                            dst_bgra,
                            stride,
                            rect,
                            bounds,
                            *start_bgra,
                            *end_bgra,
                            *vertical,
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
            }
        }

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

fn raster_solid(dst: &mut [u32], stride: usize, bounds: ClipRect, bgra: u32) {
    let alpha = (bgra >> 24) & 0xFF;
    if alpha == 0 {
        return;
    }
    if alpha == 255 {
        for y in bounds.y0..bounds.y1 {
            let row = (y as usize) * stride;
            for x in bounds.x0..bounds.x1 {
                dst[row + x as usize] = bgra;
            }
        }
    } else {
        for y in bounds.y0..bounds.y1 {
            let row = (y as usize) * stride;
            for x in bounds.x0..bounds.x1 {
                let idx = row + x as usize;
                dst[idx] = blend_src_over(dst[idx], bgra, 255);
            }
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

fn raster_rounded_rect(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    radius: u32,
    bgra: u32,
) {
    let w = (rect.x1 - rect.x0) as u32;
    let h = (rect.y1 - rect.y0) as u32;
    let r = radius.min(w / 2).min(h / 2) as i64;
    if r == 0 {
        raster_solid(dst, stride, bounds, bgra);
        return;
    }

    // 8-bit fixed-point (scale = 256) circular distance SDF for true smooth anti-aliased corners
    const S: i64 = 256;
    let r_fp = r * S;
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
            let px = (x as i64) * S + (S / 2);
            let dx = if px < inner_x0 {
                inner_x0 - px
            } else if px > inner_x1 {
                px - inner_x1
            } else {
                0
            };

            let cov = if dx == 0 && dy == 0 {
                255u32
            } else {
                let dist_fp = isqrt_u64((dx * dx + dy * dy) as u64) as i64;
                // Smooth 1px anti-aliasing transition across [r_fp - S/2, r_fp + S/2]
                let signed_edge = r_fp + (S / 2) - dist_fp;
                if signed_edge <= 0 {
                    0u32
                } else if signed_edge >= S {
                    255u32
                } else {
                    ((signed_edge * 255) / S) as u32
                }
            };

            if cov > 0 {
                let idx = row + x as usize;
                dst[idx] = blend_src_over(dst[idx], bgra, cov);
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

fn raster_linear_gradient(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    c0: u32,
    c1: u32,
    vertical: bool,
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
            let lx = (x - rect.x0) as u32;
            let pos = if vertical { ly } else { lx };
            let t = ((pos * 255) / span).min(255);
            let color = lerp_bgra(c0, c1, t);
            let idx = row + x as usize;
            dst[idx] = blend_src_over(dst[idx], color, 255);
        }
    }
}

fn raster_image_blit(
    dst: &mut [u32],
    stride: usize,
    rect: ClipRect,
    bounds: ClipRect,
    src_stride: usize,
    pixels: &[u32],
) {
    for y in bounds.y0..bounds.y1 {
        let sy = (y - rect.y0) as usize;
        let dst_row = (y as usize) * stride;
        let src_row = sy * src_stride;
        for x in bounds.x0..bounds.x1 {
            let sx = (x - rect.x0) as usize;
            if let Some(&px) = pixels.get(src_row + sx) {
                let idx = dst_row + x as usize;
                dst[idx] = blend_src_over(dst[idx], px, 255);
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
