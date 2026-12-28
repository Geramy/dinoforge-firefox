#![cfg_attr(not(feature = "std"), no_std)]

//! Mozilla WebRender GPU Shader Compiler & Tiled Rasterizer Backend for DinoForgeOS Loom.
//!
//! Replaces OpenGL/EGL/Vulkan/ANGLE in Firefox with direct Loom `.loom` -> `.lbin` multi-ISA
//! shader compilation (`AMD RDNA`, `Apple M5 AGX`, `Qualcomm Adreno 810/830`,
//! `NVIDIA Maxwell GM20B`, and portable CPU tile fallback) plus dirty-rect BGRA8 compositing.

extern crate alloc;

pub mod ffi;
pub mod pipeline;
pub mod shaders;

pub use ffi::{WrLoomDevice, WrLoomFrameReport};
pub use pipeline::{
    ClipRect, DirtyRect, DisplayCommand, FrameStats, TILE_SIZE, WebRenderLoomPipeline, bgra8,
};
pub use shaders::{
    CompiledShaderBinary, LBIN_HEADER_SIZE, LBIN_MAGIC, LBIN_VERSION, LbinHeader, LoomTargetIsa,
    ShaderCompileError, ShaderKind, WebRenderShaderSource, builtin_shaders, compile_all_shaders,
    compile_shader, crc32c,
};
