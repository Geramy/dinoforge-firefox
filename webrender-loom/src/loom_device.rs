//! Real WebRender-on-Loom GPU Device Backend (`LoomDevice`).
//!
//! Provides zero-`dyn`, `#![no_std]`-compatible GPU & CPU-tile device primitives:
//! - Page-aligned zero-copy VMO/DMA texture atlas allocation (`TextureAtlasVmo`)
//! - Offscreen and swapchain render-target passes (`RenderTargetPass`)
//! - Compiled `.lbin` / `LOOM` v1 shader program table across all 14 WebRender shaders
//! - Monotonic timeline fence synchronization (`TimelineFence`, `AccelSubmit`)
//! - Native `DfWindowHandle` swapchain binding & `WindowPresentMsg` damage emission

use crate::accel_sys::{AccelBridge, AccelSubmitHook};
use crate::pipeline::{
    BlendFilterMode, DisplayCommand, FrameStats, LoomDrawBatch, MixBlendMode,
    WebRenderLoomPipeline,
};
use crate::shaders::{
    CompiledShaderBinary, LoomTargetIsa, SHADER_COUNT, ShaderCompileError, ShaderKind,
    compile_all_shaders,
};
use alloc::vec;
use alloc::vec::Vec;

pub const PAGE_SIZE: usize = 4096;

pub const WIN_FLAG_BGR8: u32 = 1;
pub const WIN_FLAG_LOOM_GPU: u32 = 2;
pub const WIN_FLAG_GLASS_CHROME: u32 = 4;

/// Frozen 48-byte `WindowHandleAbi` / `df_window_handle_t` wire layout.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct DfWindowHandleAbi {
    pub window_id: u32,
    pub layer_id: u32,
    pub surface_vmo: u32,
    pub event_channel: u32,
    pub present_channel: u32,
    pub gpu_device_id: u32,
    pub width: u32,
    pub height: u32,
    pub stride_pixels: u32,
    pub scale_milli: u32,
    pub flags: u32,
    pub form_factor: u32,
}

const _: () = assert!(core::mem::size_of::<DfWindowHandleAbi>() == 48);

/// Frozen 32-byte `WindowPresentMsg` / `df_window_present_t` wire layout.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct DfWindowPresentAbi {
    pub window_id: u32,
    pub layer_id: u32,
    pub dmg_x: u32,
    pub dmg_y: u32,
    pub dmg_w: u32,
    pub dmg_h: u32,
    pub loom_gpu_submitted: u32,
    pub frame_seq: u32,
}

const _: () = assert!(core::mem::size_of::<DfWindowPresentAbi>() == 32);

/// Surface pixel format for WebRender texture atlases and render targets.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TextureFormat {
    Bgra8,
    Rgba8,
    R8,
    Rgba32F,
}

impl TextureFormat {
    pub const fn bytes_per_pixel(self) -> usize {
        match self {
            Self::Bgra8 | Self::Rgba8 => 4,
            Self::R8 => 1,
            Self::Rgba32F => 16,
        }
    }

    pub const fn u32_per_texel(self) -> usize {
        match self {
            Self::Rgba32F => 4,
            Self::Bgra8 | Self::Rgba8 | Self::R8 => 1,
        }
    }
}

/// Active blend state for render-target draws.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LoomBlendState {
    Opaque,
    PremultipliedAlpha,
    Alpha,
    SubpixelDualSource,
    Mix(MixBlendMode),
}

/// Opaque handle to a DMA/VMO-backed texture atlas or render target.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct LoomTextureId(pub u32);

/// Opaque handle to a render-target pass surface.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub struct RenderTargetId(pub u32);

/// Zero-copy page-aligned texture atlas / DMA backing allocation.
#[derive(Debug, Clone)]
pub struct TextureAtlasVmo {
    pub id: LoomTextureId,
    pub width: u32,
    pub height: u32,
    pub stride_bytes: u32,
    pub format: TextureFormat,
    pub vmo_cap: u32,
    pub dma_cap: u32,
    pub dev_iova: u64,
    pub aligned_bytes: usize,
    pub pixels: Vec<u32>,
}

impl TextureAtlasVmo {
    fn new(
        id: LoomTextureId,
        width: u32,
        height: u32,
        format: TextureFormat,
        vmo_cap: u32,
        dma_cap: u32,
        dev_iova: u64,
    ) -> Self {
        let bpp = format.bytes_per_pixel();
        let raw_stride = (width as usize).saturating_mul(bpp);
        let stride_bytes = ((raw_stride + 63) & !63).max(64) as u32;
        let raw_bytes = (stride_bytes as usize).saturating_mul(height as usize);
        let aligned_bytes = (raw_bytes + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        let u32_len = (width as usize)
            .saturating_mul(height as usize)
            .saturating_mul(format.u32_per_texel())
            .max(1);
        Self {
            id,
            width,
            height,
            stride_bytes,
            format,
            vmo_cap,
            dma_cap,
            dev_iova,
            aligned_bytes: aligned_bytes.max(PAGE_SIZE),
            pixels: vec![0u32; u32_len],
        }
    }

    pub fn upload_sub_rect(
        &mut self,
        dst_x: u32,
        dst_y: u32,
        w: u32,
        h: u32,
        src_stride_px: u32,
        src_pixels: &[u32],
    ) -> bool {
        if dst_x.saturating_add(w) > self.width || dst_y.saturating_add(h) > self.height {
            return false;
        }
        let u32_pt = self.format.u32_per_texel();
        let dw = (self.width as usize) * u32_pt;
        let ss = (src_stride_px as usize) * u32_pt;
        let row_u32 = (w as usize) * u32_pt;
        for row in 0..h as usize {
            let dst_off = (dst_y as usize + row) * dw + (dst_x as usize) * u32_pt;
            let src_off = row * ss;
            let end_src = src_off + row_u32;
            if end_src > src_pixels.len() || dst_off + row_u32 > self.pixels.len() {
                return false;
            }
            self.pixels[dst_off..dst_off + row_u32]
                .copy_from_slice(&src_pixels[src_off..end_src]);
        }
        true
    }

    pub fn upload_rgba8_as_bgra8_sub_rect(
        &mut self,
        dst_x: u32,
        dst_y: u32,
        w: u32,
        h: u32,
        src_stride_px: u32,
        src_pixels: &[u32],
    ) -> bool {
        if dst_x.saturating_add(w) > self.width || dst_y.saturating_add(h) > self.height {
            return false;
        }
        let dw = self.width as usize;
        let ss = src_stride_px as usize;
        for row in 0..h as usize {
            let dst_off = (dst_y as usize + row) * dw + dst_x as usize;
            let src_off = row * ss;
            if src_off + w as usize > src_pixels.len() || dst_off + w as usize > self.pixels.len() {
                return false;
            }
            for col in 0..w as usize {
                let raw = src_pixels[src_off + col];
                self.pixels[dst_off + col] =
                    (raw & 0xFF00_FF00) | ((raw & 0xFF) << 16) | ((raw >> 16) & 0xFF);
            }
        }
        true
    }

    pub fn upload_r8_sub_rect(
        &mut self,
        dst_x: u32,
        dst_y: u32,
        w: u32,
        h: u32,
        src_stride_bytes: u32,
        src_bytes: &[u8],
    ) -> bool {
        if dst_x.saturating_add(w) > self.width || dst_y.saturating_add(h) > self.height {
            return false;
        }
        let dw = self.width as usize;
        let ss = src_stride_bytes as usize;
        for row in 0..h as usize {
            let dst_row = (dst_y as usize + row) * dw + dst_x as usize;
            let src_row = row * ss;
            if src_row + w as usize > src_bytes.len() || dst_row + w as usize > self.pixels.len() {
                return false;
            }
            for col in 0..w as usize {
                let a = src_bytes[src_row + col] as u32;
                self.pixels[dst_row + col] = (a << 24) | (a << 16) | (a << 8) | a;
            }
        }
        true
    }

    #[inline]
    pub fn fetch_vec4_f32(&self, x: u32, y: u32) -> Option<[f32; 4]> {
        if x >= self.width || y >= self.height || self.format != TextureFormat::Rgba32F {
            return None;
        }
        let base = ((y as usize) * (self.width as usize) + (x as usize)) * 4;
        if base + 4 > self.pixels.len() {
            return None;
        }
        Some([
            f32::from_bits(self.pixels[base]),
            f32::from_bits(self.pixels[base + 1]),
            f32::from_bits(self.pixels[base + 2]),
            f32::from_bits(self.pixels[base + 3]),
        ])
    }

    #[inline]
    pub fn fetch_ivec4_i32(&self, x: u32, y: u32) -> Option<[i32; 4]> {
        if x >= self.width || y >= self.height || self.format != TextureFormat::Rgba32F {
            return None;
        }
        let base = ((y as usize) * (self.width as usize) + (x as usize)) * 4;
        if base + 4 > self.pixels.len() {
            return None;
        }
        Some([
            self.pixels[base] as i32,
            self.pixels[base + 1] as i32,
            self.pixels[base + 2] as i32,
            self.pixels[base + 3] as i32,
        ])
    }

    #[inline]
    fn to_bgra8(&self, raw: u32, swap_rb: bool) -> u32 {
        if swap_rb {
            (raw & 0xFF00_FF00) | ((raw & 0xFF) << 16) | ((raw >> 16) & 0xFF)
        } else {
            raw
        }
    }

    const MAX_SUBRECT_DIM: usize = 16_384;
    const MAX_SUBRECT_PIXELS: usize = 64 * 1024 * 1024;

    pub fn extract_sub_rect_bgra8_swizzled(
        &self,
        x0: i32,
        y0: i32,
        x1: i32,
        y1: i32,
        swap_rb: bool,
    ) -> Option<(u32, u32, Vec<u32>)> {
        if self.width == 0 || self.height == 0 || self.format == TextureFormat::Rgba32F {
            return None;
        }
        let sx0 = x0.min(x1).clamp(0, self.width as i32) as u32;
        let sx1 = x0.max(x1).clamp(0, self.width as i32) as u32;
        let sy0 = y0.min(y1).clamp(0, self.height as i32) as u32;
        let sy1 = y0.max(y1).clamp(0, self.height as i32) as u32;
        let rw = sx1.saturating_sub(sx0);
        let rh = sy1.saturating_sub(sy0);
        if rw == 0
            || rh == 0
            || (rw as usize) > Self::MAX_SUBRECT_DIM
            || (rh as usize) > Self::MAX_SUBRECT_DIM
        {
            return None;
        }
        let pixel_count = (rw as usize).checked_mul(rh as usize)?;
        if pixel_count > Self::MAX_SUBRECT_PIXELS {
            return None;
        }
        let mut out = Vec::with_capacity(pixel_count);
        let dw = self.width as usize;
        for row in sy0..sy1 {
            let base = (row as usize) * dw + (sx0 as usize);
            let end = base + rw as usize;
            if end > self.pixels.len() {
                return None;
            }
            for &px in &self.pixels[base..end] {
                out.push(self.to_bgra8(px, swap_rb));
            }
        }
        Some((rw, rh, out))
    }

    pub fn extract_sub_rect_bgra8(
        &self,
        x0: i32,
        y0: i32,
        x1: i32,
        y1: i32,
    ) -> Option<(u32, u32, Vec<u32>)> {
        self.extract_sub_rect_bgra8_swizzled(x0, y0, x1, y1, false)
    }

    /// Extracts `[x0..x1, y0..y1]` with strict `GL_CLAMP_TO_EDGE` semantics:
    /// coordinates outside `[0..width, 0..height]` clamp to the nearest edge texel
    /// (never modulo `%` wrapping or shrinking `sw`/`sh` relative to `dst_w`/`dst_h`).
    pub fn extract_sub_rect_edge_clamped_bgra8_swizzled(
        &self,
        x0: i32,
        y0: i32,
        x1: i32,
        y1: i32,
        swap_rb: bool,
    ) -> Option<(u32, u32, Vec<u32>)> {
        if self.width == 0 || self.height == 0 || self.format == TextureFormat::Rgba32F {
            return None;
        }
        let min_x = x0.min(x1) as i64;
        let max_x = x0.max(x1) as i64;
        let min_y = y0.min(y1) as i64;
        let max_y = y0.max(y1) as i64;
        let rw = max_x - min_x;
        let rh = max_y - min_y;
        if rw <= 0
            || rh <= 0
            || rw > Self::MAX_SUBRECT_DIM as i64
            || rh > Self::MAX_SUBRECT_DIM as i64
        {
            return None;
        }
        let rw_usize = rw as usize;
        let rh_usize = rh as usize;
        let pixel_count = rw_usize.checked_mul(rh_usize)?;
        if pixel_count > Self::MAX_SUBRECT_PIXELS {
            return None;
        }
        if min_x >= 0
            && min_y >= 0
            && max_x <= self.width as i64
            && max_y <= self.height as i64
        {
            return self.extract_sub_rect_bgra8_swizzled(
                min_x as i32,
                min_y as i32,
                max_x as i32,
                max_y as i32,
                swap_rb,
            );
        }
        let rw_u = rw as u32;
        let rh_u = rh as u32;
        let w_max = (self.width - 1) as i64;
        let h_max = (self.height - 1) as i64;
        let dw = self.width as usize;
        let mut out = Vec::with_capacity(pixel_count);
        for ry in 0..rh {
            let sy = (min_y + ry).clamp(0, h_max) as usize;
            let row_base = sy * dw;
            for rx in 0..rw {
                let sx = (min_x + rx).clamp(0, w_max) as usize;
                let raw = self.pixels.get(row_base + sx).copied().unwrap_or(0);
                out.push(self.to_bgra8(raw, swap_rb));
            }
        }
        Some((rw_u, rh_u, out))
    }
}

/// Timeline fence tracking GPU `AccelSubmit` / CPU tile pass completion.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct TimelineFence {
    pub fence_id: u32,
    pub submitted_seq: u64,
    pub completed_seq: u64,
}

impl TimelineFence {
    #[inline]
    pub const fn is_signaled(&self, seq: u64) -> bool {
        self.completed_seq >= seq
    }

    #[inline]
    pub fn signal(&mut self, seq: u64) {
        if seq > self.completed_seq {
            self.completed_seq = seq;
        }
    }
}

/// 64-byte hardware command packet emitted into the `AccelSubmit` GPU ring buffer.
#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct LoomGpuDrawPacket {
    pub shader_id: u32,
    pub op_id: u32,
    pub target_tex_id: u32,
    pub src_tex_id: u32,
    pub dst_iova: u64,
    pub src_iova: u64,
    pub rect_x: i32,
    pub rect_y: i32,
    pub rect_w: u32,
    pub rect_h: u32,
    pub param0: u32,
    pub param1: u32,
    pub fence_seq: u64,
}

const _: () = assert!(core::mem::size_of::<LoomGpuDrawPacket>() == 64);

/// Recorded render-target pass bound during a WebRender frame.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RenderTargetPass {
    pub target_id: RenderTargetId,
    pub texture_id: LoomTextureId,
    pub width: u32,
    pub height: u32,
    pub clear_bgra: Option<u32>,
    pub blend_state: LoomBlendState,
    pub offscreen: bool,
    pub depth_pixels: Vec<i32>,
}

/// Complete WebRender-on-Loom GPU device managing shaders, DMA texture atlases,
/// render-target passes, `AccelSubmit` command packets, timeline fences,
/// and `DfWindowHandle` swapchain damage presentation.
pub struct LoomDevice {
    target_isa: LoomTargetIsa,
    shaders: Option<[CompiledShaderBinary; SHADER_COUNT]>,
    pipeline: WebRenderLoomPipeline,
    offscreen_pipeline: WebRenderLoomPipeline,
    textures: Vec<TextureAtlasVmo>,
    next_tex_id: u32,
    next_vmo_cap: u32,
    next_dma_cap: u32,
    next_iova: u64,
    render_targets: Vec<RenderTargetPass>,
    active_pass: Option<RenderTargetId>,
    gpu_packets: Vec<LoomGpuDrawPacket>,
    fence: TimelineFence,
    window_handle: Option<DfWindowHandleAbi>,
    swapchain_pixels: Vec<u32>,
    last_swapchain_stride: u32,
    present_history: Vec<DfWindowPresentAbi>,
    frame_seq: u32,
    blend_state: LoomBlendState,
    accel: AccelBridge,
    hw_accel_frames: u64,
    cpu_fallback_frames: u64,
}

impl LoomDevice {
    pub fn new(width: u32, height: u32, target_isa: LoomTargetIsa) -> Self {
        let mut dev = Self {
            target_isa,
            shaders: None,
            pipeline: WebRenderLoomPipeline::new(width.max(1), height.max(1), target_isa),
            offscreen_pipeline: WebRenderLoomPipeline::new(width.max(1), height.max(1), target_isa),
            textures: Vec::with_capacity(16),
            next_tex_id: 1,
            next_vmo_cap: 100,
            next_dma_cap: 1000,
            next_iova: 0x0000_0001_0000_0000,
            render_targets: Vec::with_capacity(8),
            active_pass: None,
            gpu_packets: Vec::with_capacity(64),
            fence: TimelineFence {
                fence_id: 1,
                submitted_seq: 0,
                completed_seq: 0,
            },
            window_handle: None,
            swapchain_pixels: vec![0u32; (width.max(1) as usize).saturating_mul(height.max(1) as usize)],
            last_swapchain_stride: width.max(1),
            present_history: Vec::with_capacity(16),
            frame_seq: 0,
            blend_state: LoomBlendState::Opaque,
            accel: AccelBridge::probe(),
            hw_accel_frames: 0,
            cpu_fallback_frames: 0,
        };
        // Reserve RenderTargetId(0) as the default swapchain target.
        let default_tex = dev.alloc_texture_atlas(width.max(1), height.max(1), TextureFormat::Bgra8);
        let default_depth_len = (width.max(1) as usize).saturating_mul(height.max(1) as usize);
        dev.render_targets.push(RenderTargetPass {
            target_id: RenderTargetId(0),
            texture_id: default_tex,
            width: width.max(1),
            height: height.max(1),
            clear_bgra: None,
            blend_state: LoomBlendState::Opaque,
            offscreen: false,
            depth_pixels: vec![i32::MIN; default_depth_len],
        });
        dev
    }

    pub const fn target_isa(&self) -> LoomTargetIsa {
        self.target_isa
    }

    pub const fn render_target_height(&self) -> u32 {
        self.pipeline.height()
    }

    pub fn compile_all_programs(&mut self) -> Result<usize, ShaderCompileError> {
        let compiled = compile_all_shaders(self.target_isa)?;
        let n = compiled.len();
        self.shaders = Some(compiled);
        let _ = self.pipeline.compile_shaders();
        Ok(n)
    }

    pub fn program(&self, kind: ShaderKind) -> Option<&CompiledShaderBinary> {
        self.shaders.as_ref().map(|s| &s[kind.index()])
    }

    pub fn set_blend_state(&mut self, state: LoomBlendState) {
        self.blend_state = state;
    }

    pub const fn blend_state(&self) -> LoomBlendState {
        self.blend_state
    }

    /// Allocates a page-aligned zero-copy DMA/VMO texture atlas.
    pub fn alloc_texture_atlas(
        &mut self,
        width: u32,
        height: u32,
        format: TextureFormat,
    ) -> LoomTextureId {
        let id = LoomTextureId(self.next_tex_id);
        self.next_tex_id += 1;
        let vmo_cap = self.next_vmo_cap;
        self.next_vmo_cap += 1;
        let dma_cap = self.next_dma_cap;
        self.next_dma_cap += 1;
        let iova = self.next_iova;
        let tex = TextureAtlasVmo::new(id, width.max(1), height.max(1), format, vmo_cap, dma_cap, iova);
        self.next_iova = self
            .next_iova
            .saturating_add(tex.aligned_bytes as u64)
            .saturating_add(PAGE_SIZE as u64);
        self.textures.push(tex);
        id
    }

    pub fn delete_texture(&mut self, id: LoomTextureId) {
        self.textures.retain(|t| t.id != id);
        self.render_targets.retain(|rt| rt.target_id.0 == 0 || rt.texture_id != id);
    }

    pub fn texture(&self, id: LoomTextureId) -> Option<&TextureAtlasVmo> {
        self.textures.iter().find(|t| t.id == id)
    }

    pub fn texture_mut(&mut self, id: LoomTextureId) -> Option<&mut TextureAtlasVmo> {
        self.textures.iter_mut().find(|t| t.id == id)
    }

    /// Allocates an offscreen render target backed by a zero-copy DMA texture atlas.
    pub fn create_render_target(&mut self, width: u32, height: u32) -> RenderTargetId {
        let tex_id = self.alloc_texture_atlas(width, height, TextureFormat::Bgra8);
        let rt_id = RenderTargetId(self.render_targets.len() as u32);
        self.render_targets.push(RenderTargetPass {
            target_id: rt_id,
            texture_id: tex_id,
            width: width.max(1),
            height: height.max(1),
            clear_bgra: None,
            blend_state: self.blend_state,
            offscreen: false,
            depth_pixels: vec![i32::MIN; (width.max(1) as usize).saturating_mul(height.max(1) as usize)],
        });
        rt_id
    }

    /// Resizes the default swapchain pipeline and backing buffer when the bound draw target changes.
    pub fn resize(&mut self, width: u32, height: u32) {
        let w = width.max(1);
        let h = height.max(1);
        let stride = self.window_handle.map_or(w, |wh| wh.stride_pixels.max(w));
        if self.pipeline.width() == w
            && self.pipeline.height() == h
            && self.last_swapchain_stride == stride
        {
            return;
        }
        self.pipeline.resize(w, h);
        let required = (stride as usize).saturating_mul(h as usize);
        if self.swapchain_pixels.len() < required {
            self.swapchain_pixels.resize(required, 0);
        }
        if let Some(rt0) = self.render_targets.first_mut() {
            rt0.width = w;
            rt0.height = h;
            if rt0.depth_pixels.len() < required {
                rt0.depth_pixels.resize(required, i32::MIN);
            }
        }
        self.last_swapchain_stride = stride;
    }

    pub const fn swapchain_width(&self) -> u32 {
        self.last_swapchain_stride
    }

    pub const fn swapchain_height(&self) -> u32 {
        self.pipeline.height()
    }

    /// Binds a `DfWindowHandle` swapchain descriptor to this WebRender device.
    pub fn attach_window_handle(&mut self, handle: DfWindowHandleAbi) {
        let w = handle.width.max(1);
        let h = handle.height.max(1);
        let stride = handle.stride_pixels.max(w);
        self.pipeline.resize(w, h);
        let required = (stride as usize).saturating_mul(h as usize);
        if self.swapchain_pixels.len() < required {
            self.swapchain_pixels.resize(required, 0);
        }
        if let Some(rt0) = self.render_targets.first_mut() {
            rt0.width = w;
            rt0.height = h;
            if rt0.depth_pixels.len() < required {
                rt0.depth_pixels.resize(required, i32::MIN);
            }
        }
        self.last_swapchain_stride = stride;
        self.window_handle = Some(handle);
    }

    pub fn window_handle(&self) -> Option<DfWindowHandleAbi> {
        self.window_handle
    }

    pub fn begin_frame(&mut self) {
        self.pipeline.begin_frame();
        self.offscreen_pipeline.begin_frame();
        self.gpu_packets.clear();
        self.active_pass = Some(RenderTargetId(0));
    }

    /// Registers an existing `LoomTextureId` as a render-target FBO without allocating a duplicate texture.
    pub fn register_fbo_target(&mut self, fbo_id: u32, tex_id: LoomTextureId, width: u32, height: u32) {
        let rt_id = RenderTargetId(fbo_id);
        let w = width.max(1);
        let h = height.max(1);
        if let Some(rt) = self.render_targets.iter_mut().find(|r| r.target_id == rt_id) {
            rt.texture_id = tex_id;
            rt.width = w;
            rt.height = h;
            rt.offscreen = true;
            let req = (w as usize).saturating_mul(h as usize);
            if rt.depth_pixels.len() != req {
                rt.depth_pixels.resize(req, i32::MIN);
            }
        } else {
            self.render_targets.push(RenderTargetPass {
                target_id: rt_id,
                texture_id: tex_id,
                width: w,
                height: h,
                clear_bgra: None,
                blend_state: self.blend_state,
                offscreen: true,
                depth_pixels: vec![i32::MIN; (w as usize).saturating_mul(h as usize)],
            });
        }
    }

    fn is_offscreen_target(&self, rt_id: RenderTargetId) -> bool {
        rt_id.0 != 0
            && self
                .render_targets
                .iter()
                .any(|r| r.target_id == rt_id && r.offscreen)
    }

    /// Flushes pending offscreen commands into the currently bound FBO texture's `pixels`.
    pub fn flush_offscreen_pass(&mut self) {
        let Some(rt_id) = self.active_pass else {
            return;
        };
        if !self.is_offscreen_target(rt_id) || self.offscreen_pipeline.commands().is_empty() {
            return;
        }
        let Some(rt_idx) = self
            .render_targets
            .iter()
            .position(|r| r.target_id == rt_id)
        else {
            self.offscreen_pipeline.clear_commands();
            return;
        };
        let tex_id = self.render_targets[rt_idx].texture_id;
        if let Some(tex) = self.textures.iter_mut().find(|t| t.id == tex_id) {
            if tex.format != TextureFormat::Rgba32F {
                let w = tex.width.max(1);
                let h = tex.height.max(1);
                let req = (w as usize).saturating_mul(h as usize);
                let depth_buf = &mut self.render_targets[rt_idx].depth_pixels;
                if depth_buf.len() < req {
                    depth_buf.resize(req, i32::MIN);
                }
                self.offscreen_pipeline.resize(w, h);
                self.offscreen_pipeline.end_frame_with_depth_into(
                    &mut tex.pixels,
                    Some(depth_buf.as_mut_slice()),
                    w,
                );
            }
        }
        self.offscreen_pipeline.clear_commands();
    }

    /// Flushes pending offscreen commands if `tex_id` belongs to the currently active offscreen pass.
    pub fn flush_texture_if_active_fbo(&mut self, tex_id: LoomTextureId) {
        let Some(rt_id) = self.active_pass else {
            return;
        };
        if !self.is_offscreen_target(rt_id) {
            return;
        }
        if self
            .render_targets
            .iter()
            .any(|r| r.target_id == rt_id && r.texture_id == tex_id)
        {
            self.flush_offscreen_pass();
        }
    }

    pub fn begin_render_pass(&mut self, target_id: RenderTargetId, clear_bgra: Option<u32>) {
        if self.active_pass != Some(target_id) {
            self.flush_offscreen_pass();
        }
        self.active_pass = Some(target_id);
        let mut rt_dims = None;
        let mut is_offscreen = false;
        if let Some(rt) = self.render_targets.iter_mut().find(|r| r.target_id == target_id) {
            rt.clear_bgra = clear_bgra;
            rt.blend_state = self.blend_state;
            rt_dims = Some((rt.width, rt.height));
            is_offscreen = rt.offscreen;
        }
        if is_offscreen {
            if let Some((w, h)) = rt_dims {
                self.offscreen_pipeline.resize(w.max(1), h.max(1));
            }
            if let Some(bgra) = clear_bgra {
                self.offscreen_pipeline.push(DisplayCommand::Clear { bgra });
            }
        } else if let Some(bgra) = clear_bgra {
            self.pipeline.push(DisplayCommand::Clear { bgra });
        }
    }

    pub fn end_render_pass(&mut self) {
        self.flush_offscreen_pass();
        self.active_pass = Some(RenderTargetId(0));
    }

    pub fn active_render_pass(&self) -> Option<RenderTargetId> {
        self.active_pass
    }

    pub fn set_accel_submit_hook(&mut self, hook: AccelSubmitHook) {
        self.accel.set_submit_hook(hook);
    }

    pub const fn accel_bridge(&self) -> &AccelBridge {
        &self.accel
    }

    pub const fn hw_accel_available(&self) -> bool {
        self.accel.is_hw_available()
    }

    pub const fn hw_accel_frames(&self) -> u64 {
        self.hw_accel_frames
    }

    pub const fn cpu_fallback_frames(&self) -> u64 {
        self.cpu_fallback_frames
    }

    fn active_target_tex_and_iova(&self) -> (u32, u64) {
        let rt_id = self.active_pass.unwrap_or(RenderTargetId(0));
        if let Some(rt) = self.render_targets.iter().find(|r| r.target_id == rt_id) {
            if let Some(tex) = self.texture(rt.texture_id) {
                return (tex.id.0, tex.dev_iova);
            }
        }
        self.textures.first().map_or((1, 0), |t| (t.id.0, t.dev_iova))
    }

    pub fn active_target_is_r8(&self) -> bool {
        let Some(rt_id) = self.active_pass else {
            return false;
        };
        if rt_id.0 == 0 {
            return false;
        }
        self.render_targets
            .iter()
            .find(|r| r.target_id == rt_id)
            .and_then(|rt| self.texture(rt.texture_id))
            .map_or(false, |tex| tex.format == TextureFormat::R8)
    }

    fn push_to_active_pipeline(&mut self, cmd: DisplayCommand) {
        if self.active_pass.map_or(false, |rt| self.is_offscreen_target(rt)) {
            self.offscreen_pipeline.push(cmd);
        } else {
            self.pipeline.push(cmd);
        }
    }

    /// Records a single 64-byte `LoomGpuDrawPacket` for an instanced batch without emitting a dummy quad.
    pub fn record_gpu_packet(
        &mut self,
        shader: ShaderKind,
        src_tex_id: u32,
        rect_x: i32,
        rect_y: i32,
        rect_w: u32,
        rect_h: u32,
        param0: u32,
        param1: u32,
    ) {
        if src_tex_id != 0 {
            self.flush_texture_if_active_fbo(LoomTextureId(src_tex_id));
        }
        let src_iova = if src_tex_id != 0 {
            self.texture(LoomTextureId(src_tex_id)).map_or(0, |t| t.dev_iova)
        } else {
            0
        };
        let (target_tex_id, dst_iova) = self.active_target_tex_and_iova();
        let op_id = self
            .program(shader)
            .and_then(|b| b.loom_code_object_header())
            .map_or(0x0100 + shader as u32, |h| h.op_id);
        let next_seq = self.fence.submitted_seq + 1;
        self.fence.submitted_seq = next_seq;
        self.gpu_packets.push(LoomGpuDrawPacket {
            shader_id: shader as u32,
            op_id,
            target_tex_id,
            src_tex_id,
            dst_iova,
            src_iova,
            rect_x,
            rect_y,
            rect_w,
            rect_h,
            param0,
            param1,
            fence_seq: next_seq,
        });
    }

    /// Submits a decoded draw command and records a 64-byte `LoomGpuDrawPacket` without cloning full atlases.
    pub fn submit_decoded_draw(
        &mut self,
        shader: ShaderKind,
        src_tex_id: u32,
        rect_x: i32,
        rect_y: i32,
        rect_w: u32,
        rect_h: u32,
        param0: u32,
        param1: u32,
        cmd: DisplayCommand,
    ) {
        if src_tex_id != 0 {
            self.flush_texture_if_active_fbo(LoomTextureId(src_tex_id));
        }
        let src_iova = if src_tex_id != 0 {
            self.texture(LoomTextureId(src_tex_id)).map_or(0, |t| t.dev_iova)
        } else {
            0
        };
        let (target_tex_id, dst_iova) = self.active_target_tex_and_iova();
        let op_id = self
            .program(shader)
            .and_then(|b| b.loom_code_object_header())
            .map_or(0x0100 + shader as u32, |h| h.op_id);
        let next_seq = self.fence.submitted_seq + 1;
        self.fence.submitted_seq = next_seq;
        self.gpu_packets.push(LoomGpuDrawPacket {
            shader_id: shader as u32,
            op_id,
            target_tex_id,
            src_tex_id,
            dst_iova,
            src_iova,
            rect_x,
            rect_y,
            rect_w,
            rect_h,
            param0,
            param1,
            fence_seq: next_seq,
        });
        self.push_to_active_pipeline(cmd);
    }

    /// Submits a real WebRender draw batch (shader program, vertex/instance/index buffers,
    /// bound textures, transform matrix, blend state, and scissor bounds) to the Loom device.
    pub fn submit_draw_batch(&mut self, mut batch: LoomDrawBatch) {
        let src_tex_id = batch.bound_textures[0];
        let mut src_iova = 0u64;
        if src_tex_id != 0 {
            self.flush_texture_if_active_fbo(LoomTextureId(src_tex_id));
            if let Some(tex) = self.texture(LoomTextureId(src_tex_id)) {
                src_iova = tex.dev_iova;
                if batch.resolved_tex_pixels.is_empty() && !tex.pixels.is_empty() {
                    batch.resolved_tex_w = tex.width;
                    batch.resolved_tex_h = tex.height;
                    batch.resolved_tex_pixels = tex.pixels.clone();
                }
            }
        }

        let (target_tex_id, dst_iova) = self.active_target_tex_and_iova();
        let shader = batch.shader;
        let op_id = self
            .program(shader)
            .and_then(|b| b.loom_code_object_header())
            .map_or(0x0100 + shader as u32, |h| h.op_id);

        let next_seq = self.fence.submitted_seq + 1;
        self.fence.submitted_seq = next_seq;
        let param0 = (batch.vertex_count.min(0xFFFF) << 16) | batch.instance_count.min(0xFFFF);
        let param1 = (batch.blend_mode & 0xFF)
            | ((batch.texture_swizzles[0] as u32) << 8)
            | (batch.index_count.min(0xFFFF) << 16);

        self.gpu_packets.push(LoomGpuDrawPacket {
            shader_id: shader as u32,
            op_id,
            target_tex_id,
            src_tex_id,
            dst_iova,
            src_iova,
            rect_x: batch.x,
            rect_y: batch.y,
            rect_w: batch.w,
            rect_h: batch.h,
            param0,
            param1,
            fence_seq: next_seq,
        });

        self.push_to_active_pipeline(DisplayCommand::LoomDraw(batch));
    }

    /// Records a WebRender display command and queues the corresponding Loom GPU draw packet.
    pub fn submit_command(&mut self, shader: ShaderKind, cmd: DisplayCommand) {
        if let DisplayCommand::LoomDraw(batch) = cmd {
            self.submit_draw_batch(batch);
            return;
        }
        let (rx, ry, rw, rh, p0, p1) = match &cmd {
            DisplayCommand::Clear { bgra } => (0, 0, self.pipeline.width(), self.pipeline.height(), *bgra, 0),
            DisplayCommand::SolidRect { x, y, w, h, bgra } => (*x, *y, *w, *h, *bgra, 0),
            DisplayCommand::RoundedRect { x, y, w, h, radius, bgra } => (*x, *y, *w, *h, *bgra, *radius),
            DisplayCommand::LinearGradient { x, y, w, h, start_bgra, end_bgra, .. } => {
                (*x, *y, *w, *h, *start_bgra, *end_bgra)
            }
            DisplayCommand::ImageBlit { dst_x, dst_y, width, height, src_stride, .. } => {
                (*dst_x, *dst_y, *width, *height, *src_stride, 0)
            }
            DisplayCommand::BoxBlur { x, y, w, h, radius } => (*x, *y, *w, *h, *radius, 0),
            DisplayCommand::BlendFilter { x, y, w, h, mode, amount_256 } => {
                (*x, *y, *w, *h, *mode as u32, *amount_256)
            }
            DisplayCommand::MixBlendRect { x, y, w, h, mode, src_bgra } => {
                (*x, *y, *w, *h, *mode as u32, *src_bgra)
            }
            DisplayCommand::OpacityRect { x, y, w, h, opacity_255, color_bgra } => {
                (*x, *y, *w, *h, *opacity_255 as u32, *color_bgra)
            }
            DisplayCommand::BoxShadow { x, y, w, h, blur_radius, color_bgra, .. } => {
                (*x, *y, *w, *h, *blur_radius, *color_bgra)
            }
            DisplayCommand::ScaleBlit { dst_x, dst_y, dst_w, dst_h, src_w, src_h, .. } => {
                (*dst_x, *dst_y, *dst_w, *dst_h, *src_w, *src_h)
            }
            DisplayCommand::TextRun { x, y, scale, color_bgra, text } => {
                (*x, *y, (text.len() as u32) * 8 * (*scale).max(1), 8 * (*scale).max(1), *color_bgra, *scale)
            }
            DisplayCommand::Quad { x, y, w, h, color_bgra, aa_edge } => {
                (*x, *y, *w, *h, *color_bgra, *aa_edge as u32)
            }
            DisplayCommand::CompositeSurface { dst_x, dst_y, width, height, opacity_255, .. } => {
                (*dst_x, *dst_y, *width, *height, *opacity_255 as u32, 0)
            }
            DisplayCommand::CompositeDamage { x, y, w, h } => (*x, *y, *w, *h, 0, 0),
            DisplayCommand::ClipPush { x, y, w, h } => (*x, *y, *w, *h, 0, 0),
            DisplayCommand::ClipRoundedPush { x, y, w, h, radius, clip_out } => {
                (*x, *y, *w, *h, *radius, *clip_out as u32)
            }
            DisplayCommand::ClipPop => (0, 0, 0, 0, 0, 0),
            DisplayCommand::TexturedRect { dst_x, dst_y, dst_w, dst_h, tint_bgra, .. } => {
                (*dst_x, *dst_y, *dst_w, *dst_h, *tint_bgra, 0)
            }
            DisplayCommand::AlphaGlyphBlit { dst_x, dst_y, dst_w, dst_h, color_bgra, .. } => {
                (*dst_x, *dst_y, *dst_w, *dst_h, *color_bgra, 0)
            }
            DisplayCommand::ClipMaskMultiply { x, y, w, h, radius_tl, clip_out, .. } => {
                (*x, *y, *w, *h, *radius_tl, *clip_out as u32)
            }
            DisplayCommand::MultiplyTextured { dst_x, dst_y, dst_w, dst_h, src_w, src_h, .. } => {
                (*dst_x, *dst_y, *dst_w, *dst_h, *src_w, *src_h)
            }
            DisplayCommand::BorderCorner { x, y, w, h, bgra, corner, .. } => {
                (*x, *y, *w, *h, *bgra, *corner as u32)
            }
            DisplayCommand::DestOutMask { dst_x, dst_y, dst_w, dst_h, src_w, src_h, .. } => {
                (*dst_x, *dst_y, *dst_w, *dst_h, *src_w, *src_h)
            }
            DisplayCommand::SetDepthMode { test, write, always, color_write } => {
                (0, 0, 0, 0, (*test as u32) | ((*write as u32) << 1) | ((*always as u32) << 2) | ((*color_write as u32) << 3), 0)
            }
            DisplayCommand::SetPrimitiveZ { z_id } => (0, 0, 0, 0, *z_id as u32, 0),
            DisplayCommand::DepthClear { x, y, w, h } => (*x, *y, *w, *h, 0, 0),
            DisplayCommand::LoomDraw(_) => unreachable!(),
        };

        let (target_tex_id, dst_iova) = self.active_target_tex_and_iova();
        let op_id = self
            .program(shader)
            .and_then(|b| b.loom_code_object_header())
            .map_or(0x0100 + shader as u32, |h| h.op_id);

        let next_seq = self.fence.submitted_seq + 1;
        self.fence.submitted_seq = next_seq;
        self.gpu_packets.push(LoomGpuDrawPacket {
            shader_id: shader as u32,
            op_id,
            target_tex_id,
            src_tex_id: 0,
            dst_iova,
            src_iova: 0,
            rect_x: rx,
            rect_y: ry,
            rect_w: rw,
            rect_h: rh,
            param0: p0,
            param1: p1,
            fence_seq: next_seq,
        });

        self.push_to_active_pipeline(cmd);
    }

    pub fn push_active_command(&mut self, cmd: DisplayCommand) {
        self.push_to_active_pipeline(cmd);
    }

    pub fn push_blend_filter(
        &mut self,
        x: i32,
        y: i32,
        w: u32,
        h: u32,
        mode: BlendFilterMode,
        amount_256: u32,
    ) {
        self.submit_command(
            ShaderKind::BrushBlend,
            DisplayCommand::BlendFilter {
                x,
                y,
                w,
                h,
                mode,
                amount_256,
            },
        );
    }

    /// Executes the frame into `dst_bgra` (or internal swapchain):
    /// - When GPU hardware / `AccelSubmit` is available (`AccelBridge::is_hw_available()`),
    ///   submits compiled `.lbin` shader payloads + 64-byte `HsaAqlDispatchPacket`s via `AccelSubmit`
    ///   and tracks hardware timeline fences.
    /// - Automatically falls back to the portable Loom-CPU tile rasterizer when GPU hardware is
    ///   absent (e.g., QEMU `virtio-gpu`) so shared `DfWindowHandle` pixels are always rendered.
    pub fn end_frame_and_present(
        &mut self,
        dst_bgra_opt: Option<&mut [u32]>,
        stride_px: u32,
    ) -> (FrameStats, Option<DfWindowPresentAbi>) {
        self.flush_offscreen_pass();
        let mut dispatched_hw = false;
        if self.accel.is_hw_available() && self.target_isa.is_gpu() && !self.gpu_packets.is_empty()
        {
            if let Some(ref compiled) = self.shaders {
                let lanes = match self.target_isa {
                    LoomTargetIsa::AppleM5Agx | LoomTargetIsa::NvidiaMaxwellGm20b => 32u16,
                    _ => 64u16,
                };
                let mut hw_ok_count = 0usize;
                for pkt in &self.gpu_packets {
                    let s_idx = (pkt.shader_id as usize).min(SHADER_COUNT - 1);
                    let payload = compiled[s_idx].payload();
                    let pixels = pkt.rect_w.saturating_mul(pkt.rect_h).max(1);
                    if self
                        .accel
                        .submit_packet(
                            pkt.op_id,
                            payload,
                            pixels,
                            lanes,
                            pkt.src_iova,
                            0,
                            pkt.dst_iova,
                            pkt.param0,
                            pkt.param1,
                        )
                        .is_some()
                    {
                        hw_ok_count += 1;
                    }
                }
                if hw_ok_count > 0 {
                    dispatched_hw = true;
                    self.hw_accel_frames = self.hw_accel_frames.saturating_add(1);
                }
            }
        }

        let stride = stride_px.max(self.pipeline.width());
        let required = (stride as usize).saturating_mul(self.pipeline.height() as usize);
        if let Some(rt0) = self.render_targets.first_mut() {
            if rt0.depth_pixels.len() < required {
                rt0.depth_pixels.resize(required, i32::MIN);
            }
        }
        let depth_slice = self
            .render_targets
            .first_mut()
            .map(|rt0| rt0.depth_pixels.as_mut_slice());
        let stats = match dst_bgra_opt {
            Some(buf) => self.pipeline.end_frame_with_depth_into(buf, depth_slice, stride),
            None => {
                if self.swapchain_pixels.len() < required {
                    self.swapchain_pixels.resize(required, 0);
                }
                self.last_swapchain_stride = stride;
                self.pipeline.end_frame_with_depth_into(
                    &mut self.swapchain_pixels,
                    depth_slice,
                    stride,
                )
            }
        };
        if !dispatched_hw {
            self.cpu_fallback_frames = self.cpu_fallback_frames.saturating_add(1);
        }

        let seq = self.fence.submitted_seq.max(self.accel.last_hw_fence);
        self.fence.signal(seq);
        self.frame_seq = self.frame_seq.wrapping_add(1);

        let present_msg = if stats.dirty_w > 0 && stats.dirty_h > 0 {
            self.window_handle.map(|h| {
                let msg = DfWindowPresentAbi {
                    window_id: h.window_id,
                    layer_id: h.layer_id,
                    dmg_x: stats.dirty_x,
                    dmg_y: stats.dirty_y,
                    dmg_w: stats.dirty_w,
                    dmg_h: stats.dirty_h,
                    loom_gpu_submitted: if self.target_isa.is_gpu() && self.shaders.is_some() {
                        1
                    } else {
                        0
                    },
                    frame_seq: self.frame_seq,
                };
                self.present_history.push(msg);
                msg
            })
        } else {
            None
        };

        (stats, present_msg)
    }

    pub const fn timeline_fence(&self) -> TimelineFence {
        self.fence
    }

    pub fn queued_gpu_packets(&self) -> &[LoomGpuDrawPacket] {
        &self.gpu_packets
    }

    pub fn swapchain_pixels(&self) -> &[u32] {
        &self.swapchain_pixels
    }

    pub fn present_history(&self) -> &[DfWindowPresentAbi] {
        &self.present_history
    }

    pub fn texture_count(&self) -> usize {
        self.textures.len()
    }
}
