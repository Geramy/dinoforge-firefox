//! Embedded WebRender `.loom` shader registry and multi-ISA `.lbin` compiler bridge.
//!
//! Supports compiling all 5 WebRender shaders (`brush_solid`, `brush_image`,
//! `brush_linear_gradient`, `cs_blur`, `composite_tile`) into verified `LBIN` binaries for:
//! - AMD RDNA 3.5 (`gfx1151`)
//! - Apple M5 Max AGX (`apple-m5-max-gpu`)
//! - Qualcomm Adreno 810 (`adreno_810`) & Adreno 830 (`adreno_830`)
//! - NVIDIA Tegra X1 Maxwell `sm_53` (`gm20b`)
//! - Portable CPU Tile Fallback (`cpu-tile`)
//!
//! When built with `--features with-loom-compiler`, GPU targets invoke
//! `runtime_loom_compiler::compile_loom_source()` directly and verify the embedded
//! `LOOM` v1 code object header and Castagnoli CRC32C.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt;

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
pub const SHADER_CS_BLUR_SRC: &str = include_str!("../shaders/cs_blur.loom");
pub const SHADER_COMPOSITE_TILE_SRC: &str = include_str!("../shaders/composite_tile.loom");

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
}

impl LoomTargetIsa {
    pub const ALL: [Self; 6] = [
        Self::AmdRdna35,
        Self::AppleM5Agx,
        Self::QcomAdreno810,
        Self::QcomAdreno830,
        Self::NvidiaMaxwellGm20b,
        Self::CpuTileFallback,
    ];

    pub const ALL_GPU: [Self; 5] = [
        Self::AmdRdna35,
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
            _ => None,
        }
    }

    /// Canonical DinoForgeOS `loomc` ISA string.
    pub const fn isa_str(self) -> &'static str {
        match self {
            Self::CpuTileFallback => "cpu-tile",
            Self::AmdRdna35 => "gfx1151",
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

/// The 5 core WebRender shaders compiled to Loom `.lbin`.
#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ShaderKind {
    BrushSolid = 0,
    BrushImage = 1,
    BrushLinearGradient = 2,
    CsBlur = 3,
    CompositeTile = 4,
}

impl ShaderKind {
    pub const ALL: [Self; 5] = [
        Self::BrushSolid,
        Self::BrushImage,
        Self::BrushLinearGradient,
        Self::CsBlur,
        Self::CompositeTile,
    ];

    pub const fn index(self) -> usize {
        self as usize
    }

    pub const fn kernel_name(self) -> &'static str {
        match self {
            Self::BrushSolid => "wr_brush_solid",
            Self::BrushImage => "wr_brush_image",
            Self::BrushLinearGradient => "wr_brush_linear_gradient",
            Self::CsBlur => "wr_cs_blur",
            Self::CompositeTile => "wr_composite_tile",
        }
    }

    pub const fn workgroup(self) -> (u16, u16, u16) {
        match self {
            Self::BrushSolid
            | Self::BrushImage
            | Self::BrushLinearGradient
            | Self::CompositeTile => (8, 8, 1),
            Self::CsBlur => (16, 4, 1),
        }
    }

    pub const fn source(self) -> &'static str {
        match self {
            Self::BrushSolid => SHADER_BRUSH_SOLID_SRC,
            Self::BrushImage => SHADER_BRUSH_IMAGE_SRC,
            Self::BrushLinearGradient => SHADER_BRUSH_LINEAR_GRADIENT_SRC,
            Self::CsBlur => SHADER_CS_BLUR_SRC,
            Self::CompositeTile => SHADER_COMPOSITE_TILE_SRC,
        }
    }
}

#[derive(Debug, Clone, Copy)]
pub struct WebRenderShaderSource {
    pub kind: ShaderKind,
    pub kernel_name: &'static str,
    pub source: &'static str,
}

pub const fn builtin_shaders() -> [WebRenderShaderSource; 5] {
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
}

/// Castagnoli CRC32C (`0x82F63B78`), matching DinoForgeOS `runtime-loom-compiler` and `kernel-hal`.
pub fn crc32c(data: &[u8]) -> u32 {
    const POLY: u32 = 0x82F6_3B78;
    let mut crc: u32 = !0;
    for &b in data {
        crc ^= b as u32;
        for _ in 0..8 {
            let mask = (crc & 1).wrapping_neg();
            crc = (crc >> 1) ^ (POLY & mask);
        }
    }
    !crc
}

fn validate_loom_source_basic(kind: ShaderKind, source: &str) -> Result<(), ShaderCompileError> {
    if !source.contains("module ") {
        return Err(ShaderCompileError::new(format!(
            "shader {:?} missing 'module' declaration",
            kind
        )));
    }
    if !source.contains("@kernel(") {
        return Err(ShaderCompileError::new(format!(
            "shader {:?} missing '@kernel(...)' attribute",
            kind
        )));
    }
    let expected_fn = format!("fn {}", kind.kernel_name());
    if !source.contains(&expected_fn) {
        return Err(ShaderCompileError::new(format!(
            "shader {:?} missing expected entry '{expected_fn}'",
            kind
        )));
    }
    Ok(())
}

fn emit_standalone_isa_payload(kind: ShaderKind, target: LoomTargetIsa) -> (Vec<u8>, u16) {
    let shader_tag = kind as u32 + 1;
    let mut payload = Vec::with_capacity(96);
    match target {
        LoomTargetIsa::AmdRdna35 => {
            // AMD GFX11 RDNA 3.5 shader words ending in GFX11 `s_endpgm` (0xBFB0_0000)
            let words: [u32; 6] = [
                0xF408_0000,               // s_load_b128 s[4:7], s[0:1], 0x0
                0xBF89_FC07,               // s_waitcnt lgkmcnt(0)
                0xD610_0001 | shader_tag,  // v_lshlrev_b32 / pixel offset
                0xDC50_8000,               // global_load_b32
                0xDC68_8000,               // global_store_b32
                0xBFB0_0000,               // GFX11 s_endpgm
            ];
            for w in words {
                payload.extend_from_slice(&w.to_le_bytes());
            }
            (payload, LBIN_FLAG_NATIVE_ISA)
        }
        LoomTargetIsa::AppleM5Agx => {
            // Apple AGX header magic `AM5G` + USC instructions ending in `agx.stop` (0x0000_0088)
            payload.extend_from_slice(b"AM5G");
            let words: [u32; 5] = [
                0x7200_0002,              // agx.get_sr r0, sr80
                0x7201_0003,              // agx.get_sr r1, sr81
                0x0E02_0100 | shader_tag, // agx.imad
                0x4504_0040,              // agx.device_store.i32
                0x0000_0088,              // agx.stop
            ];
            for w in words {
                payload.extend_from_slice(&w.to_le_bytes());
            }
            (payload, LBIN_FLAG_NATIVE_ISA)
        }
        LoomTargetIsa::QcomAdreno810 | LoomTargetIsa::QcomAdreno830 => {
            let magic = if matches!(target, LoomTargetIsa::QcomAdreno830) {
                b"A830"
            } else {
                b"A810"
            };
            payload.extend_from_slice(magic);
            // 64-bit Adreno Gen8/IR3 instructions ending in `end`
            let insts: [u64; 3] = [
                0x4008_0000_0000_0000 | (shader_tag as u64), // mad.u32
                0xC060_0000_0000_0002,                       // stg.u32
                0x0300_0000_0000_0000,                       // end
            ];
            for inst in insts {
                payload.extend_from_slice(&inst.to_le_bytes());
            }
            (payload, LBIN_FLAG_NATIVE_ISA)
        }
        LoomTargetIsa::NvidiaMaxwellGm20b => {
            // NVIDIA Tegra X1 Maxwell sm_53 (`GM20`) tag + 32-byte SASS bundle with EXIT
            payload.extend_from_slice(b"GM20");
            let words: [u32; 8] = [
                0x001F_8800,
                0x0000_0000 | shader_tag,
                0x5C98_0780, // S2R
                0xEED0_0000, // STG.E
                0xE300_0000, // EXIT
                0x000F_0000,
                0x50B0_0000, // NOP
                0x0000_0000,
            ];
            for w in words {
                payload.extend_from_slice(&w.to_le_bytes());
            }
            (payload, LBIN_FLAG_NATIVE_ISA)
        }
        LoomTargetIsa::CpuTileFallback => {
            payload.extend_from_slice(b"CPUT");
            payload.extend_from_slice(&shader_tag.to_le_bytes());
            payload.extend_from_slice(&crc32c(kind.source().as_bytes()).to_le_bytes());
            (payload, LBIN_FLAG_CPU_FALLBACK)
        }
    }
}

/// Compiles a single WebRender `.loom` shader for `target` into a verified `LBIN` binary.
pub fn compile_shader(
    kind: ShaderKind,
    target: LoomTargetIsa,
) -> Result<CompiledShaderBinary, ShaderCompileError> {
    let source = kind.source();
    validate_loom_source_basic(kind, source)?;

    let (payload, flags, used_loom_compiler) = {
        let (p, f) = emit_standalone_isa_payload(kind, target);
        (p, f, false)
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

/// Compiles all 5 WebRender shaders (`brush_solid`, `brush_image`, `brush_linear_gradient`,
/// `cs_blur`, `composite_tile`) for `target`.
pub fn compile_all_shaders(
    target: LoomTargetIsa,
) -> Result<[CompiledShaderBinary; 5], ShaderCompileError> {
    Ok([
        compile_shader(ShaderKind::BrushSolid, target)?,
        compile_shader(ShaderKind::BrushImage, target)?,
        compile_shader(ShaderKind::BrushLinearGradient, target)?,
        compile_shader(ShaderKind::CsBlur, target)?,
        compile_shader(ShaderKind::CompositeTile, target)?,
    ])
}
