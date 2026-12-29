#![cfg_attr(not(feature = "std"), no_std)]

//! Mozilla WebRender GPU Shader Compiler, Loom Device Backend & Tiled Rasterizer for DinoForgeOS.
//!
//! Replaces OpenGL/EGL/Vulkan/ANGLE in Firefox with direct Loom `.loom` -> `.lbin` multi-ISA
//! shader compilation (`AMD RDNA`, `Apple M5 AGX`, `Qualcomm Adreno 810/830`,
//! `NVIDIA Maxwell GM20B`, and portable CPU tile fallback) plus dirty-rect BGRA8 compositing.

extern crate alloc;

pub mod accel_sys;
pub mod ffi;
pub mod loom_device;
pub mod pipeline;
pub mod shaders;

pub use accel_sys::{
    AccelBridge, AccelDescAbi, AccelSubmitHook, HsaAqlDispatchPacket, LoomKernArgs,
};
pub use ffi::{WrLoomDevice, WrLoomExecStats, WrLoomFrameReport};
pub use loom_device::{
    DfWindowHandleAbi, DfWindowPresentAbi, LoomBlendState, LoomDevice, LoomGpuDrawPacket,
    LoomTextureId, RenderTargetId, RenderTargetPass, TextureAtlasVmo, TextureFormat,
    TimelineFence, WIN_FLAG_BGR8, WIN_FLAG_GLASS_CHROME, WIN_FLAG_LOOM_GPU,
};
pub use pipeline::{
    BlendFilterMode, ClipRect, DirtyRect, DisplayCommand, FrameStats, LoomDrawBatch, MixBlendMode,
    TILE_SIZE, WebRenderLoomPipeline, bgra8,
};
pub use shaders::{
    CompiledShaderBinary, LBIN_FLAG_CPU_FALLBACK, LBIN_FLAG_LOOM_V1_EMBEDDED,
    LBIN_FLAG_NATIVE_ISA, LBIN_HEADER_SIZE, LBIN_MAGIC, LBIN_VERSION, LbinHeader, LoomTargetIsa,
    SHADER_COUNT, ShaderCompileError, ShaderKind, WebRenderShaderSource, builtin_shaders,
    compile_all_shaders, compile_shader, crc32c,
};
