//! Embedded WebRender `.loom` shader registry and multi-ISA `.lbin` compiler bridge.
//!
//! Compiles all 14 WebRender shaders (`brush_solid`, `brush_image`, `brush_linear_gradient`,
//! `brush_blend`, `brush_mix_blend`, `brush_opacity`, `cs_blur`, `cs_clip_rectangle`,
//! `cs_clip_box_shadow`, `cs_scale`, `ps_text_run`, `ps_quad`, `composite`, `composite_tile`)
//! through `runtime-loom-compiler` (`loomc`) into verified `LBIN` binaries wrapping `LOOM` v1
//! code objects for:
//! - AMD RDNA 3.5 / RDNA 4 (`gfx1151`, `gfx1201`)
//! - Apple M5 Max AGX (`apple-m5-max-gpu`)
//! - Qualcomm Adreno 810 (`adreno_810`) & Adreno 830 (`adreno_830`)
//! - NVIDIA Tegra X1 Maxwell `sm_53` (`gm20b`)
//! - Portable CPU Tile Fallback (`cpu-tile`)

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt;
use runtime_loom_compiler::{
    LoomCodeObjectHeader, compile_loom_source, crc32c_sw, parse_loom_source,
};

pub const LBIN_MAGIC: [u8; 4] = *b"LBIN";
pub const LBIN_VERSION: u32 = 1;
pub const LBIN_HEADER_SIZE: usize = 64;

pub const LBIN_FLAG_NATIVE_ISA: u16 = 0x0001;
pub const LBIN_FLAG_LOOM_V1_EMBEDDED: u16 = 0x0002;
pub const LBIN_FLAG_CPU_FALLBACK: u16 = 0x0004;

pub const SHADER_BRUSH_SOLID_SRC: &str = include_str!("../shaders/brush_solid.loom");
pub const SHADER_BRUSH_IMAGE_SRC: &str = include_str!("../shaders/brush_image.loom");
pub const SHADER_BRUSH_LINEAR_GRADIENT_SRC: &str =
    include_str!("../shaders/brush_linear_gradient.loom");
pub const SHADER_BRUSH_BLEND_SRC: &str = include_str!("../shaders/brush_blend.loom");
pub const SHADER_BRUSH_MIX_BLEND_SRC: &str = include_str!("../shaders/brush_mix_blend.loom");
pub const SHADER_BRUSH_OPACITY_SRC: &str = include_str!("../shaders/brush_opacity.loom");
pub const SHADER_CS_BLUR_SRC: &str = include_str!("../shaders/cs_blur.loom");
pub const SHADER_CS_CLIP_RECTANGLE_SRC: &str = include_str!("../shaders/cs_clip_rectangle.loom");
pub const SHADER_CS_CLIP_BOX_SHADOW_SRC: &str = include_str!("../shaders/cs_clip_box_shadow.loom");
pub const SHADER_CS_SCALE_SRC: &str = include_str!("../shaders/cs_scale.loom");
pub const SHADER_PS_TEXT_RUN_SRC: &str = include_str!("../shaders/ps_text_run.loom");
pub const SHADER_PS_QUAD_SRC: &str = include_str!("../shaders/ps_quad.loom");
pub const SHADER_COMPOSITE_SRC: &str = include_str!("../shaders/composite.loom");
pub const SHADER_COMPOSITE_TILE_SRC: &str = include_str!("../shaders/composite_tile.loom");

pub const SHADER_COUNT: usize = 14;

/// Supported GPU/CPU execution targets for WebRender-on-Loom.
#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LoomTargetIsa {
    CpuTileFallback = 0,
    AmdRdna35 = 1,
    AppleM5Agx = 2,
    QcomAdreno810 = 3,
    QcomAdreno830 = 4,
    NvidiaMaxwellGm20b = 5,
    AmdRdna4 = 6,
}

impl LoomTargetIsa {
    pub const ALL: [Self; 7] = [
        Self::AmdRdna35,
        Self::AmdRdna4,
        Self::AppleM5Agx,
        Self::QcomAdreno810,
        Self::QcomAdreno830,
        Self::NvidiaMaxwellGm20b,
        Self::CpuTileFallback,
    ];

    pub const ALL_GPU: [Self; 6] = [
        Self::AmdRdna35,
        Self::AmdRdna4,
        Self::AppleM5Agx,
        Self::QcomAdreno810,
        Self::QcomAdreno830,
        Self::NvidiaMaxwellGm20b,
    ];

    pub fn from_u32(val: u32) -> Option<Self> {
        match val {
            0 => Some(Self::CpuTileFallback),
            1 => Some(Self::AmdRdna35),
            2 => Some(Self::AppleM5Agx),
            3 => Some(Self::QcomAdreno810),
            4 => Some(Self::QcomAdreno830),
            5 => Some(Self::NvidiaMaxwellGm20b),
            6 => Some(Self::AmdRdna4),
            _ => None,
        }
    }

    /// Parses canonical ISA strings or short family names (`rdna`, `apple_agx`, `adreno_810`, `maxwell_gm20b`, etc.).
    pub fn from_isa_str(s: &str) -> Option<Self> {
        match s.trim().to_ascii_lowercase().as_str() {
            "cpu-tile" | "cpu" | "loom-cpu" => Some(Self::CpuTileFallback),
            "gfx1151" | "gfx1100" | "rdna" | "rdna3.5" => Some(Self::AmdRdna35),
            "gfx1201" | "rdna4" => Some(Self::AmdRdna4),
            "apple-m5-max-gpu" | "apple_agx" | "agx" => Some(Self::AppleM5Agx),
            "adreno_810" | "adreno810" => Some(Self::QcomAdreno810),
            "adreno_830" | "adreno830" => Some(Self::QcomAdreno830),
            "gm20b" | "maxwell_gm20b" | "sm_53" | "maxwell" => Some(Self::NvidiaMaxwellGm20b),
            _ => None,
        }
    }

    /// Canonical DinoForgeOS `loomc` ISA string.
    pub const fn isa_str(self) -> &'static str {
        match self {
            Self::CpuTileFallback => "cpu-tile",
            Self::AmdRdna35 => "gfx1151",
            Self::AmdRdna4 => "gfx1201",
            Self::AppleM5Agx => "apple-m5-max-gpu",
            Self::QcomAdreno810 => "adreno_810",
            Self::QcomAdreno830 => "adreno_830",
            Self::NvidiaMaxwellGm20b => "gm20b",
        }
    }

    pub const fn is_gpu(self) -> bool {
        !matches!(self, Self::CpuTileFallback)
    }
}

/// All 14 WebRender shaders compiled to Loom `.lbin`.
#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ShaderKind {
    BrushSolid = 0,
    BrushImage = 1,
    BrushLinearGradient = 2,
    CsBlur = 3,
    CompositeTile = 4,
    BrushBlend = 5,
    BrushMixBlend = 6,
    BrushOpacity = 7,
    CsClipRectangle = 8,
    CsClipBoxShadow = 9,
    CsScale = 10,
    PsTextRun = 11,
    PsQuad = 12,
    Composite = 13,
}

impl ShaderKind {
    pub const ALL: [Self; SHADER_COUNT] = [
        Self::BrushSolid,
        Self::BrushImage,
        Self::BrushLinearGradient,
        Self::CsBlur,
        Self::CompositeTile,
        Self::BrushBlend,
        Self::BrushMixBlend,
        Self::BrushOpacity,
        Self::CsClipRectangle,
        Self::CsClipBoxShadow,
        Self::CsScale,
        Self::PsTextRun,
        Self::PsQuad,
        Self::Composite,
    ];

    pub const fn index(self) -> usize {
        self as usize
    }

    /// Maps an upstream WebRender GLSL shader base name (`"brush_solid"`, `"ps_text_run"`, etc.)
    /// to the corresponding Loom shader program.
    pub fn from_wr_name(name: &str) -> Option<Self> {
        match name {
            "brush_solid" => Some(Self::BrushSolid),
            "brush_image" | "brush_yuv_image" => Some(Self::BrushImage),
            "brush_linear_gradient" | "cs_linear_gradient" | "cs_fast_linear_gradient" => {
                Some(Self::BrushLinearGradient)
            }
            "brush_blend" | "cs_svg_filter" | "cs_svg_filter_node" => Some(Self::BrushBlend),
            "brush_mix_blend" => Some(Self::BrushMixBlend),
            "brush_opacity" => Some(Self::BrushOpacity),
            "cs_blur" => Some(Self::CsBlur),
            "cs_clip_rectangle" | "cs_border_segment" | "cs_border_solid" => {
                Some(Self::CsClipRectangle)
            }
            "cs_clip_box_shadow" => Some(Self::CsClipBoxShadow),
            "cs_scale" | "ps_copy" => Some(Self::CsScale),
            "ps_text_run" | "debug_font" => Some(Self::PsTextRun),
            "ps_quad"
            | "ps_quad_textured"
            | "ps_quad_mask"
            | "ps_quad_radial_gradient"
            | "ps_quad_conic_gradient"
            | "ps_clear"
            | "ps_split_composite"
            | "debug_color" => Some(Self::PsQuad),
            "composite" => Some(Self::Composite),
            "composite_tile" => Some(Self::CompositeTile),
            _ => None,
        }
    }

    pub const fn wr_name(self) -> &'static str {
        match self {
            Self::BrushSolid => "brush_solid",
            Self::BrushImage => "brush_image",
            Self::BrushLinearGradient => "brush_linear_gradient",
            Self::CsBlur => "cs_blur",
            Self::CompositeTile => "composite_tile",
            Self::BrushBlend => "brush_blend",
            Self::BrushMixBlend => "brush_mix_blend",
            Self::BrushOpacity => "brush_opacity",
            Self::CsClipRectangle => "cs_clip_rectangle",
            Self::CsClipBoxShadow => "cs_clip_box_shadow",
            Self::CsScale => "cs_scale",
            Self::PsTextRun => "ps_text_run",
            Self::PsQuad => "ps_quad",
            Self::Composite => "composite",
        }
    }

    pub const fn kernel_name(self) -> &'static str {
        match self {
            Self::BrushSolid => "wr_brush_solid",
            Self::BrushImage => "wr_brush_image",
            Self::BrushLinearGradient => "wr_brush_linear_gradient",
            Self::CsBlur => "wr_cs_blur",
            Self::CompositeTile => "wr_composite_tile",
            Self::BrushBlend => "wr_brush_blend",
            Self::BrushMixBlend => "wr_brush_mix_blend",
            Self::BrushOpacity => "wr_brush_opacity",
            Self::CsClipRectangle => "wr_cs_clip_rectangle",
            Self::CsClipBoxShadow => "wr_cs_clip_box_shadow",
            Self::CsScale => "wr_cs_scale",
            Self::PsTextRun => "wr_ps_text_run",
            Self::PsQuad => "wr_ps_quad",
            Self::Composite => "wr_composite",
        }
    }

    pub const fn workgroup(self) -> (u16, u16, u16) {
        match self {
            Self::CsBlur => (16, 4, 1),
            _ => (8, 8, 1),
        }
    }

    pub const fn source(self) -> &'static str {
        match self {
            Self::BrushSolid => SHADER_BRUSH_SOLID_SRC,
            Self::BrushImage => SHADER_BRUSH_IMAGE_SRC,
            Self::BrushLinearGradient => SHADER_BRUSH_LINEAR_GRADIENT_SRC,
            Self::CsBlur => SHADER_CS_BLUR_SRC,
            Self::CompositeTile => SHADER_COMPOSITE_TILE_SRC,
            Self::BrushBlend => SHADER_BRUSH_BLEND_SRC,
            Self::BrushMixBlend => SHADER_BRUSH_MIX_BLEND_SRC,
            Self::BrushOpacity => SHADER_BRUSH_OPACITY_SRC,
            Self::CsClipRectangle => SHADER_CS_CLIP_RECTANGLE_SRC,
            Self::CsClipBoxShadow => SHADER_CS_CLIP_BOX_SHADOW_SRC,
            Self::CsScale => SHADER_CS_SCALE_SRC,
            Self::PsTextRun => SHADER_PS_TEXT_RUN_SRC,
            Self::PsQuad => SHADER_PS_QUAD_SRC,
            Self::Composite => SHADER_COMPOSITE_SRC,
        }
    }
}

#[derive(Debug, Clone, Copy)]
pub struct WebRenderShaderSource {
    pub kind: ShaderKind,
    pub kernel_name: &'static str,
    pub source: &'static str,
}

pub const fn builtin_shaders() -> [WebRenderShaderSource; SHADER_COUNT] {
    [
        WebRenderShaderSource {
            kind: ShaderKind::BrushSolid,
            kernel_name: ShaderKind::BrushSolid.kernel_name(),
            source: SHADER_BRUSH_SOLID_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::BrushImage,
            kernel_name: ShaderKind::BrushImage.kernel_name(),
            source: SHADER_BRUSH_IMAGE_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::BrushLinearGradient,
            kernel_name: ShaderKind::BrushLinearGradient.kernel_name(),
            source: SHADER_BRUSH_LINEAR_GRADIENT_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::CsBlur,
            kernel_name: ShaderKind::CsBlur.kernel_name(),
            source: SHADER_CS_BLUR_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::CompositeTile,
            kernel_name: ShaderKind::CompositeTile.kernel_name(),
            source: SHADER_COMPOSITE_TILE_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::BrushBlend,
            kernel_name: ShaderKind::BrushBlend.kernel_name(),
            source: SHADER_BRUSH_BLEND_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::BrushMixBlend,
            kernel_name: ShaderKind::BrushMixBlend.kernel_name(),
            source: SHADER_BRUSH_MIX_BLEND_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::BrushOpacity,
            kernel_name: ShaderKind::BrushOpacity.kernel_name(),
            source: SHADER_BRUSH_OPACITY_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::CsClipRectangle,
            kernel_name: ShaderKind::CsClipRectangle.kernel_name(),
            source: SHADER_CS_CLIP_RECTANGLE_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::CsClipBoxShadow,
            kernel_name: ShaderKind::CsClipBoxShadow.kernel_name(),
            source: SHADER_CS_CLIP_BOX_SHADOW_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::CsScale,
            kernel_name: ShaderKind::CsScale.kernel_name(),
            source: SHADER_CS_SCALE_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::PsTextRun,
            kernel_name: ShaderKind::PsTextRun.kernel_name(),
            source: SHADER_PS_TEXT_RUN_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::PsQuad,
            kernel_name: ShaderKind::PsQuad.kernel_name(),
            source: SHADER_PS_QUAD_SRC,
        },
        WebRenderShaderSource {
            kind: ShaderKind::Composite,
            kernel_name: ShaderKind::Composite.kernel_name(),
            source: SHADER_COMPOSITE_SRC,
        },
    ]
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ShaderCompileError {
    pub message: String,
}

impl ShaderCompileError {
    pub fn new(msg: impl Into<String>) -> Self {
        Self {
            message: msg.into(),
        }
    }
}

impl fmt::Display for ShaderCompileError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}

/// 64-byte `#[repr(C)]` header for WebRender-on-Loom `.lbin` compiled shader binaries.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct LbinHeader {
    pub magic: [u8; 4],
    pub version: u32,
    pub target_tag: [u8; 24],
    pub shader_id: u32,
    pub workgroup_x: u16,
    pub workgroup_y: u16,
    pub workgroup_z: u16,
    pub flags: u16,
    pub bytecode_len: u32,
    pub crc32c: u32,
    pub reserved: [u8; 12],
}

const _: () = assert!(core::mem::size_of::<LbinHeader>() == LBIN_HEADER_SIZE);

impl LbinHeader {
    pub fn to_le_bytes(&self) -> [u8; LBIN_HEADER_SIZE] {
        let mut out = [0u8; LBIN_HEADER_SIZE];
        out[0..4].copy_from_slice(&self.magic);
        out[4..8].copy_from_slice(&self.version.to_le_bytes());
        out[8..32].copy_from_slice(&self.target_tag);
        out[32..36].copy_from_slice(&self.shader_id.to_le_bytes());
        out[36..38].copy_from_slice(&self.workgroup_x.to_le_bytes());
        out[38..40].copy_from_slice(&self.workgroup_y.to_le_bytes());
        out[40..42].copy_from_slice(&self.workgroup_z.to_le_bytes());
        out[42..44].copy_from_slice(&self.flags.to_le_bytes());
        out[44..48].copy_from_slice(&self.bytecode_len.to_le_bytes());
        out[48..52].copy_from_slice(&self.crc32c.to_le_bytes());
        out[52..64].copy_from_slice(&self.reserved);
        out
    }

    pub fn target_tag_str(&self) -> &str {
        let end = self
            .target_tag
            .iter()
            .position(|&b| b == 0)
            .unwrap_or(self.target_tag.len());
        core::str::from_utf8(&self.target_tag[..end]).unwrap_or("")
    }

    pub fn parse_and_verify(bytes: &[u8]) -> Result<Self, ShaderCompileError> {
        if bytes.len() < LBIN_HEADER_SIZE {
            return Err(ShaderCompileError::new(format!(
                "LBIN binary truncated: {} < {}",
                bytes.len(),
                LBIN_HEADER_SIZE
            )));
        }
        let magic: [u8; 4] = bytes[0..4].try_into().unwrap();
        if magic != LBIN_MAGIC {
            return Err(ShaderCompileError::new(format!(
                "invalid LBIN magic: {:?}",
                magic
            )));
        }
        let version = u32::from_le_bytes(bytes[4..8].try_into().unwrap());
        if version != LBIN_VERSION {
            return Err(ShaderCompileError::new(format!(
                "unsupported LBIN version: {version}"
            )));
        }
        let target_tag: [u8; 24] = bytes[8..32].try_into().unwrap();
        let shader_id = u32::from_le_bytes(bytes[32..36].try_into().unwrap());
        let workgroup_x = u16::from_le_bytes(bytes[36..38].try_into().unwrap());
        let workgroup_y = u16::from_le_bytes(bytes[38..40].try_into().unwrap());
        let workgroup_z = u16::from_le_bytes(bytes[40..42].try_into().unwrap());
        let flags = u16::from_le_bytes(bytes[42..44].try_into().unwrap());
        let bytecode_len = u32::from_le_bytes(bytes[44..48].try_into().unwrap());
        let expected_crc = u32::from_le_bytes(bytes[48..52].try_into().unwrap());
        let reserved: [u8; 12] = bytes[52..64].try_into().unwrap();

        let end = LBIN_HEADER_SIZE
            .checked_add(bytecode_len as usize)
            .ok_or_else(|| ShaderCompileError::new("LBIN bytecode_len overflow"))?;
        let payload = bytes.get(LBIN_HEADER_SIZE..end).ok_or_else(|| {
            ShaderCompileError::new(format!("LBIN payload truncated: need {end} bytes"))
        })?;
        let computed = crc32c(payload);
        if computed != expected_crc {
            return Err(ShaderCompileError::new(format!(
                "LBIN CRC32C mismatch: header={expected_crc:#010x}, computed={computed:#010x}"
            )));
        }

        Ok(Self {
            magic,
            version,
            target_tag,
            shader_id,
            workgroup_x,
            workgroup_y,
            workgroup_z,
            flags,
            bytecode_len,
            crc32c: expected_crc,
            reserved,
        })
    }
}

/// Verified compiled shader artifact ready for GPU upload or CPU tile dispatch.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct CompiledShaderBinary {
    pub kind: ShaderKind,
    pub target: LoomTargetIsa,
    pub header: LbinHeader,
    pub bytes: Vec<u8>,
    pub used_loom_compiler: bool,
}

impl CompiledShaderBinary {
    pub fn payload(&self) -> &[u8] {
        &self.bytes[LBIN_HEADER_SIZE..]
    }

    /// Parses the embedded `LOOM` v1 code object header for GPU targets (`used_loom_compiler == true`).
    pub fn loom_code_object_header(&self) -> Option<LoomCodeObjectHeader> {
        if (self.header.flags & LBIN_FLAG_LOOM_V1_EMBEDDED) != 0 {
            LoomCodeObjectHeader::parse(self.payload()).ok()
        } else {
            None
        }
    }
}

/// Castagnoli CRC32C (`0x82F63B78`), matching DinoForgeOS `runtime-loom-compiler` and `kernel-hal`.
#[inline]
pub fn crc32c(data: &[u8]) -> u32 {
    crc32c_sw(data)
}

/// Compiles a single WebRender `.loom` shader for `target` into a verified `LBIN` binary
/// via `runtime-loom-compiler` (`loomc`).
pub fn compile_shader(
    kind: ShaderKind,
    target: LoomTargetIsa,
) -> Result<CompiledShaderBinary, ShaderCompileError> {
    let source = kind.source();

    let (payload, flags, used_loom_compiler) = if target.is_gpu() {
        let compiled = compile_loom_source(source, target.isa_str()).map_err(|e| {
            ShaderCompileError::new(format!(
                "loomc compile failed for {:?} on {}: {}",
                kind,
                target.isa_str(),
                e
            ))
        })?;
        let kernel = compiled
            .into_iter()
            .find(|k| k.name == kind.kernel_name())
            .ok_or_else(|| {
                ShaderCompileError::new(format!(
                    "loomc output missing kernel '{}'",
                    kind.kernel_name()
                ))
            })?;
        LoomCodeObjectHeader::parse(&kernel.code_object).map_err(|e| {
            ShaderCompileError::new(format!("invalid LOOM v1 header for {:?}: {e}", kind))
        })?;
        (
            kernel.code_object,
            LBIN_FLAG_NATIVE_ISA | LBIN_FLAG_LOOM_V1_EMBEDDED,
            true,
        )
    } else {
        let module = parse_loom_source(source).map_err(|e| {
            ShaderCompileError::new(format!("loom AST parse failed for {:?}: {e}", kind))
        })?;
        if !module.kernels.iter().any(|k| k.name == kind.kernel_name()) {
            return Err(ShaderCompileError::new(format!(
                "shader {:?} missing expected entry '{}'",
                kind,
                kind.kernel_name()
            )));
        }
        let mut p = Vec::with_capacity(16);
        p.extend_from_slice(b"CPUT");
        p.extend_from_slice(&(kind as u32 + 1).to_le_bytes());
        p.extend_from_slice(&crc32c(source.as_bytes()).to_le_bytes());
        (p, LBIN_FLAG_CPU_FALLBACK, false)
    };

    let mut tag = [0u8; 24];
    let isa_bytes = target.isa_str().as_bytes();
    let copy_len = isa_bytes.len().min(tag.len() - 1);
    tag[..copy_len].copy_from_slice(&isa_bytes[..copy_len]);

    let wg = kind.workgroup();
    let header = LbinHeader {
        magic: LBIN_MAGIC,
        version: LBIN_VERSION,
        target_tag: tag,
        shader_id: kind as u32,
        workgroup_x: wg.0,
        workgroup_y: wg.1,
        workgroup_z: wg.2,
        flags,
        bytecode_len: payload.len() as u32,
        crc32c: crc32c(&payload),
        reserved: [0u8; 12],
    };

    let mut bytes = Vec::with_capacity(LBIN_HEADER_SIZE + payload.len());
    bytes.extend_from_slice(&header.to_le_bytes());
    bytes.extend_from_slice(&payload);

    let verified = LbinHeader::parse_and_verify(&bytes)?;

    Ok(CompiledShaderBinary {
        kind,
        target,
        header: verified,
        bytes,
        used_loom_compiler,
    })
}

/// Compiles all 14 WebRender shaders for `target` through `runtime-loom-compiler`.
pub fn compile_all_shaders(
    target: LoomTargetIsa,
) -> Result<[CompiledShaderBinary; SHADER_COUNT], ShaderCompileError> {
    Ok([
        compile_shader(ShaderKind::BrushSolid, target)?,
        compile_shader(ShaderKind::BrushImage, target)?,
        compile_shader(ShaderKind::BrushLinearGradient, target)?,
        compile_shader(ShaderKind::CsBlur, target)?,
        compile_shader(ShaderKind::CompositeTile, target)?,
        compile_shader(ShaderKind::BrushBlend, target)?,
        compile_shader(ShaderKind::BrushMixBlend, target)?,
        compile_shader(ShaderKind::BrushOpacity, target)?,
        compile_shader(ShaderKind::CsClipRectangle, target)?,
        compile_shader(ShaderKind::CsClipBoxShadow, target)?,
        compile_shader(ShaderKind::CsScale, target)?,
        compile_shader(ShaderKind::PsTextRun, target)?,
        compile_shader(ShaderKind::PsQuad, target)?,
        compile_shader(ShaderKind::Composite, target)?,
    ])
}
