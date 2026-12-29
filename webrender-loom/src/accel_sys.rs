//! DinoForgeOS Kernel Accelerator (`AccelQuery`/`AccelCreateQueue`/`AccelMapVmo`/`AccelSubmit`)
//! bridge for `webrender-loom` (`#![no_std]`-compatible).

use core::mem::size_of;
use core::ptr;
use core::sync::atomic::{Ordering, fence};

#[cfg(target_os = "dinoforge")]
const SYS_VMO_CREATE: u64 = 16;
#[cfg(target_os = "dinoforge")]
const SYS_VMO_MAP: u64 = 17;
#[cfg(target_os = "dinoforge")]
const SYS_VMO_UNMAP: u64 = 18;
#[cfg(target_os = "dinoforge")]
const SYS_DEV_LIST: u64 = 24;
#[cfg(target_os = "dinoforge")]
const SYS_FS_CLOSE: u64 = 51;
#[cfg(target_os = "dinoforge")]
const SYS_ACCEL_QUERY: u64 = 64;
#[cfg(target_os = "dinoforge")]
const SYS_ACCEL_CREATE_QUEUE: u64 = 65;
#[cfg(target_os = "dinoforge")]
const SYS_ACCEL_MAP_VMO: u64 = 66;
#[cfg(target_os = "dinoforge")]
const SYS_ACCEL_SUBMIT: u64 = 67;

const DEV_CLASS_GPU: u32 = 3;
pub const LOOM_FASTPATH_KERNEL_THRESHOLD: u64 = 0x1_0000;

pub const HSA_PACKET_TYPE_KERNEL_DISPATCH: u16 = 2;
pub const HSA_PACKET_BARRIER_BIT: u16 = 1 << 8;

/// Matches `runtime_abi::syscall::DeviceRecord` byte-for-byte (92 bytes).
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct DeviceRecordAbi {
    pub id: u32,
    pub class: u32,
    pub pci_vendor: u16,
    pub pci_device: u16,
    pub name: [u8; 24],
    pub driver: [u8; 24],
    pub mount_or_iface: [u8; 32],
}

impl Default for DeviceRecordAbi {
    fn default() -> Self {
        Self {
            id: 0,
            class: 0,
            pci_vendor: 0,
            pci_device: 0,
            name: [0; 24],
            driver: [0; 24],
            mount_or_iface: [0; 32],
        }
    }
}

const _: () = assert!(size_of::<DeviceRecordAbi>() == 92);

/// Returns `true` when `payload` is a valid ELF64 `.hsaco` code object rather than a `LOOM` v1 container.
#[inline]
pub fn is_hsaco_elf64(payload: &[u8]) -> bool {
    payload.len() >= 64 && &payload[..4] == b"\x7fELF" && payload[4] == 2
}

/// Computes the `HsaAqlDispatchPacket::kernel_object` value:
/// - Real `.hsaco` ELF64 code objects use `code_iova` (`>= 0x1_0000`).
/// - Non-ELF `LOOM` v1 containers use a fast-path ID `< 0x1_0000` so in-kernel simulators
///   never interpret container header bytes as raw AMDGCN instructions.
#[inline]
pub fn resolve_kernel_object(op_id: u32, payload: &[u8], code_iova: u64) -> u64 {
    if is_hsaco_elf64(payload) && code_iova >= LOOM_FASTPATH_KERNEL_THRESHOLD {
        code_iova
    } else {
        (op_id as u64).min(LOOM_FASTPATH_KERNEL_THRESHOLD - 1)
    }
}

/// Returns `true` if `devices` contains at least one non-simulator physical GPU
/// (i.e. `class == 3` and driver does not start with `"rocjitsu"`).
pub fn has_physical_gpu_device(devices: &[DeviceRecordAbi]) -> bool {
    devices.iter().any(|d| {
        if d.class != DEV_CLASS_GPU {
            return false;
        }
        let drv_len = d
            .driver
            .iter()
            .position(|&b| b == 0)
            .unwrap_or(d.driver.len());
        let drv = &d.driver[..drv_len];
        !drv.is_empty() && !drv.starts_with(b"rocjitsu")
    })
}

fn force_sim_gpu_enabled() -> bool {
    #[cfg(feature = "std")]
    {
        std::env::var("DINOFORGE_LOOM_FORCE_SIM_GPU").as_deref() == Ok("1")
    }
    #[cfg(not(feature = "std"))]
    {
        false
    }
}

/// Matches `runtime_abi::syscall::AccelDesc` byte-for-byte.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct AccelDescAbi {
    pub compute_units: u32,
    pub max_queues: u16,
    pub unified_memory: u8,
    pub rebar_supported: u8,
    pub vram_bytes: u64,
    pub isa_name: [u8; 32],
}

/// Exact 64-byte HSA/ROCm AQL Kernel Dispatch Packet (`hsa_kernel_dispatch_packet_t`).
#[repr(C, align(64))]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct HsaAqlDispatchPacket {
    pub header: u16,
    pub setup: u16,
    pub workgroup_size_x: u16,
    pub workgroup_size_y: u16,
    pub workgroup_size_z: u16,
    pub reserved0: u16,
    pub grid_size_x: u32,
    pub grid_size_y: u32,
    pub grid_size_z: u32,
    pub private_segment_size: u32,
    pub group_segment_size: u32,
    pub kernel_object: u64,
    pub kernarg_address: u64,
    pub reserved2: u64,
    pub completion_signal: u64,
}

const _: () = assert!(size_of::<HsaAqlDispatchPacket>() == 64);

/// Exact 40-byte Loom GPU compute kernel argument block.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct LoomKernArgs {
    pub op: u32,
    pub count: u32,
    pub buf_a_iova: u64,
    pub buf_b_iova: u64,
    pub buf_out_iova: u64,
    pub scalar0: u32,
    pub scalar1: u32,
}

const _: () = assert!(size_of::<LoomKernArgs>() == 40);

/// Optional host/integration hook invoked when submitting a compiled `.lbin` GPU dispatch.
pub type AccelSubmitHook = fn(&HsaAqlDispatchPacket, &LoomKernArgs, &[u8]) -> Option<u64>;

/// Staging VMO geometry:
/// `[0..32 KiB)`: compiled `.lbin` shader payload,
/// `[32 KiB..36 KiB)`: `LoomKernArgs` (40B),
/// `[36 KiB..40 KiB)`: `HsaAqlDispatchPacket` (64B),
/// `[40 KiB..40 KiB+8)`: completion signal (`u64`),
/// `[44 KiB..64 KiB)`: vertex/instance staging upload.
const STAGING_VMO_BYTES: usize = 64 * 1024;
const OFF_SHADER_CODE: usize = 0;
const MAX_SHADER_CODE: usize = 32 * 1024;
const OFF_KERNARGS: usize = 32 * 1024;
const OFF_AQL_PKT: usize = 36 * 1024;
const OFF_SIGNAL: usize = 40 * 1024;

#[cfg(target_os = "dinoforge")]
#[inline(always)]
unsafe fn raw_syscall6(
    nr: u64,
    a0: u64,
    a1: u64,
    a2: u64,
    a3: u64,
    a4: u64,
    a5: u64,
) -> isize {
    #[cfg(target_arch = "x86_64")]
    {
        let ret: isize;
        unsafe {
            core::arch::asm!(
                "syscall",
                inlateout("rax") nr => ret,
                in("rdi") a0,
                in("rsi") a1,
                in("rdx") a2,
                in("r10") a3,
                in("r8") a4,
                in("r9") a5,
                out("rcx") _,
                out("r11") _,
                options(nostack)
            );
        }
        ret
    }
    #[cfg(target_arch = "aarch64")]
    {
        let ret: isize;
        unsafe {
            core::arch::asm!(
                "svc #0",
                in("x8") nr,
                inlateout("x0") a0 => ret,
                in("x1") a1,
                in("x2") a2,
                in("x3") a3,
                in("x4") a4,
                in("x5") a5,
                options(nostack)
            );
        }
        ret
    }
    #[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
    {
        let _ = (nr, a0, a1, a2, a3, a4, a5);
        -38
    }
}

/// Manages hardware GPU detection (`AccelQuery`), queue creation (`AccelCreateQueue`),
/// GPUVM staging VMO mapping (`AccelMapVmo`), and 64-byte packet submission (`AccelSubmit`).
pub struct AccelBridge {
    hw_available: bool,
    desc: AccelDescAbi,
    queue_id: u16,
    vmo_cap: u32,
    vmo_va: *mut u8,
    vmo_iova: u64,
    hook: Option<AccelSubmitHook>,
    pub hw_submits: u64,
    pub last_hw_fence: u64,
}

impl Default for AccelBridge {
    fn default() -> Self {
        Self::probe()
    }
}

impl AccelBridge {
    /// Probes kernel `AccelQuery` (on DinoForgeOS) and creates a GPU command queue + mapped staging VMO
    /// when GPU hardware is present. Returns `hw_available == false` cleanly when absent (e.g. QEMU `virtio-gpu` or host).
    pub fn probe() -> Self {
        #[cfg_attr(not(target_os = "dinoforge"), allow(unused_mut))]
        let mut bridge = Self {
            hw_available: false,
            desc: AccelDescAbi::default(),
            queue_id: 0,
            vmo_cap: 0,
            vmo_va: ptr::null_mut(),
            vmo_iova: 0,
            hook: None,
            hw_submits: 0,
            last_hw_fence: 0,
        };

        #[cfg(target_os = "dinoforge")]
        {
            let mut devs = [DeviceRecordAbi::default(); 32];
            let drc = unsafe {
                raw_syscall6(
                    SYS_DEV_LIST,
                    devs.as_mut_ptr() as u64,
                    devs.len() as u64,
                    0,
                    0,
                    0,
                    0,
                )
            };
            let physical_gpu = if drc > 0 {
                let n = (drc as usize).min(devs.len());
                has_physical_gpu_device(&devs[..n])
            } else {
                false
            };

            if physical_gpu || force_sim_gpu_enabled() {
                let mut desc = AccelDescAbi::default();
                let qrc = unsafe {
                    raw_syscall6(
                        SYS_ACCEL_QUERY,
                        (&mut desc as *mut AccelDescAbi) as u64,
                        0,
                        0,
                        0,
                        0,
                        0,
                    )
                };
                if qrc == 0 && desc.compute_units > 0 {
                    let qid = unsafe { raw_syscall6(SYS_ACCEL_CREATE_QUEUE, 0, 0, 0, 0, 0, 0) };
                    if qid >= 0 {
                        let cap = unsafe {
                            raw_syscall6(SYS_VMO_CREATE, STAGING_VMO_BYTES as u64, 0, 0, 0, 0, 0)
                        };
                        if cap > 0 {
                            let va = unsafe {
                                raw_syscall6(SYS_VMO_MAP, cap as u64, 3 /* R|W */, 0, 0, 0, 0)
                            };
                            let iova = unsafe {
                                raw_syscall6(SYS_ACCEL_MAP_VMO, cap as u64, 1, 0, 0, 0, 0)
                            };
                            if va > 0 && iova > 0 {
                                bridge.hw_available = true;
                                bridge.desc = desc;
                                bridge.queue_id = qid as u16;
                                bridge.vmo_cap = cap as u32;
                                bridge.vmo_va = va as *mut u8;
                                bridge.vmo_iova = iova as u64;
                            } else {
                                if va > 0 {
                                    unsafe {
                                        raw_syscall6(
                                            SYS_VMO_UNMAP,
                                            va as u64,
                                            STAGING_VMO_BYTES as u64,
                                            0,
                                            0,
                                            0,
                                            0,
                                        );
                                    }
                                }
                                unsafe {
                                    raw_syscall6(SYS_FS_CLOSE, cap as u64, 0, 0, 0, 0, 0);
                                }
                            }
                        }
                    }
                }
            }
        }

        let _ = (DEV_CLASS_GPU, has_physical_gpu_device, force_sim_gpu_enabled);
        bridge
    }

    pub const fn is_hw_available(&self) -> bool {
        self.hw_available || self.hook.is_some()
    }

    pub const fn has_kernel_accel(&self) -> bool {
        self.hw_available
    }

    pub const fn desc(&self) -> AccelDescAbi {
        self.desc
    }

    pub const fn queue_id(&self) -> u16 {
        self.queue_id
    }

    pub const fn vmo_cap(&self) -> u32 {
        self.vmo_cap
    }

    pub fn set_submit_hook(&mut self, hook: AccelSubmitHook) {
        self.hook = Some(hook);
    }

    /// Submits a compiled `.lbin` shader code object + `LoomKernArgs` + 64-byte dispatch packet
    /// to hardware via `AccelSubmit` (or installed `AccelSubmitHook`).
    #[allow(clippy::too_many_arguments)]
    pub fn submit_packet(
        &mut self,
        op_id: u32,
        shader_payload: &[u8],
        grid_pixels: u32,
        workgroup_lanes: u16,
        buf_a_iova: u64,
        buf_b_iova: u64,
        buf_out_iova: u64,
        scalar0: u32,
        scalar1: u32,
    ) -> Option<u64> {
        let args = LoomKernArgs {
            op: op_id,
            count: grid_pixels.max(1),
            buf_a_iova,
            buf_b_iova,
            buf_out_iova,
            scalar0,
            scalar1,
        };

        if let Some(hook) = self.hook {
            let pkt = HsaAqlDispatchPacket {
                header: HSA_PACKET_TYPE_KERNEL_DISPATCH | HSA_PACKET_BARRIER_BIT,
                setup: 1,
                workgroup_size_x: workgroup_lanes.max(1),
                workgroup_size_y: 1,
                workgroup_size_z: 1,
                reserved0: 0,
                grid_size_x: grid_pixels.max(1),
                grid_size_y: 1,
                grid_size_z: 1,
                private_segment_size: 0,
                group_segment_size: 0,
                kernel_object: op_id as u64,
                kernarg_address: buf_out_iova,
                reserved2: 0,
                completion_signal: self.last_hw_fence + 1,
            };
            if let Some(fence_val) = hook(&pkt, &args, shader_payload) {
                self.hw_submits = self.hw_submits.saturating_add(1);
                self.last_hw_fence = fence_val;
                return Some(fence_val);
            }
        }

        if !self.hw_available || self.vmo_va.is_null() || self.vmo_iova == 0 {
            return None;
        }

        let code_len = shader_payload.len().min(MAX_SHADER_CODE);
        let code_iova = if is_hsaco_elf64(shader_payload) && code_len > 0 {
            unsafe {
                ptr::copy_nonoverlapping(
                    shader_payload.as_ptr(),
                    self.vmo_va.add(OFF_SHADER_CODE),
                    code_len,
                );
            }
            self.vmo_iova + (OFF_SHADER_CODE as u64)
        } else {
            0
        };
        let kernel_obj = resolve_kernel_object(op_id, shader_payload, code_iova);

        let kernargs_iova = self.vmo_iova + (OFF_KERNARGS as u64);
        let pkt_iova = self.vmo_iova + (OFF_AQL_PKT as u64);
        let sig_iova = self.vmo_iova + (OFF_SIGNAL as u64);

        unsafe {
            ptr::write_unaligned(self.vmo_va.add(OFF_KERNARGS) as *mut LoomKernArgs, args);
            ptr::write_volatile(self.vmo_va.add(OFF_SIGNAL) as *mut u64, 1);
            let pkt = HsaAqlDispatchPacket {
                header: HSA_PACKET_TYPE_KERNEL_DISPATCH | HSA_PACKET_BARRIER_BIT,
                setup: 1,
                workgroup_size_x: workgroup_lanes.max(1),
                workgroup_size_y: 1,
                workgroup_size_z: 1,
                reserved0: 0,
                grid_size_x: grid_pixels.max(1),
                grid_size_y: 1,
                grid_size_z: 1,
                private_segment_size: 0,
                group_segment_size: 0,
                kernel_object: kernel_obj,
                kernarg_address: kernargs_iova,
                reserved2: 0,
                completion_signal: sig_iova,
            };
            ptr::write_unaligned(self.vmo_va.add(OFF_AQL_PKT) as *mut HsaAqlDispatchPacket, pkt);
        }
        fence(Ordering::Release);

        #[cfg(target_os = "dinoforge")]
        {
            let rc = unsafe {
                raw_syscall6(
                    SYS_ACCEL_SUBMIT,
                    self.queue_id as u64,
                    pkt_iova,
                    size_of::<HsaAqlDispatchPacket>() as u64,
                    0,
                    0,
                    0,
                )
            };
            if rc > 0 {
                let f = rc as u64;
                self.hw_submits = self.hw_submits.saturating_add(1);
                self.last_hw_fence = f;
                return Some(f);
            }
        }

        let _ = (pkt_iova, kernargs_iova, sig_iova, STAGING_VMO_BYTES);
        None
    }
}

impl Drop for AccelBridge {
    fn drop(&mut self) {
        #[cfg(target_os = "dinoforge")]
        {
            if !self.vmo_va.is_null() {
                unsafe {
                    raw_syscall6(
                        SYS_VMO_UNMAP,
                        self.vmo_va as u64,
                        STAGING_VMO_BYTES as u64,
                        0,
                        0,
                        0,
                        0,
                    );
                }
                self.vmo_va = ptr::null_mut();
            }
            if self.vmo_cap != 0 {
                unsafe {
                    raw_syscall6(SYS_FS_CLOSE, self.vmo_cap as u64, 0, 0, 0, 0, 0);
                }
                self.vmo_cap = 0;
            }
        }
    }
}
