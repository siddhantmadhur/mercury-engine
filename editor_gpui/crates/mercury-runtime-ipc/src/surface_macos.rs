// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! macOS zero-copy `IOSurface` Mach port handoff and 3-slot `CVPixelBuffer` ring
//! receiver.
//!
//! Handoff protocol (entitlement-free):
//! 1. Editor allocates a Mach receive right + send right and exposes it to the
//!    child via both `bootstrap_register` (`--mach-service <name>`) and
//!    `mach_ports_register` (under a spawn mutex) for `mach_ports_lookup`.
//! 2. On `ResizeSurface`, `mercury_runtime_host` exports 3 Mach send rights via
//!    `IOSurfaceCreateMachPort` and sends ONE complex Mach message (80-byte
//!    header + body + 3 port descriptors + `generation`, `surface_id`,
//!    `slot_count`) right before sending `SurfaceAllocated` on the Unix socket.
//! 3. Editor receives the 3 Mach ports, calls `IOSurfaceLookupFromMachPort` ->
//!    `CVPixelBufferCreateWithIOSurface`, deallocates the received Mach send
//!    rights, and caches the 3-slot ring per `(SurfaceKind, generation)`.

#![cfg(target_os = "macos")]

use crate::protocol::{SURFACE_SLOTS, SurfaceKind, fnv1a64_init, fnv1a64_update};
use core_foundation::base::{CFAllocatorRef, CFRelease, TCFType, kCFAllocatorDefault};
use core_foundation::dictionary::CFDictionaryRef;
use core_video::pixel_buffer::{CVPixelBuffer, CVPixelBufferRef};
use std::collections::{HashMap, VecDeque};
use std::ffi::{CString, c_char, c_int, c_void};
use std::io;
use std::mem::{offset_of, size_of};
use std::ptr;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;

type KernReturn = c_int;
type MachPort = u32;
type MachMsgBits = u32;
type MachMsgSize = u32;
type MachMsgId = i32;
type MachMsgOption = i32;
type MachMsgTimeout = u32;
type IOSurfaceRef = *mut c_void;
type CVReturn = i32;

const KERN_SUCCESS: KernReturn = 0;
const MACH_PORT_NULL: MachPort = 0;
const MACH_PORT_RIGHT_RECEIVE: u32 = 1;
const MACH_MSG_TYPE_MAKE_SEND: u32 = 20;
const MACH_MSGH_BITS_COMPLEX: u32 = 0x8000_0000;
const MACH_RCV_MSG: MachMsgOption = 0x0000_0002;
const MACH_RCV_TIMEOUT: MachMsgOption = 0x0000_0100;
const MACH_RCV_TIMED_OUT: KernReturn = 0x1000_4003;
const TASK_BOOTSTRAP_PORT: c_int = 4;
const K_IO_SURFACE_LOCK_READ_ONLY: u32 = 0x0000_0001;
const K_CV_RETURN_SUCCESS: CVReturn = 0;

/// Accepted `msgh_id` magic values (`'MERC'` and `'MRCS'`).
const MACH_MSG_ID_MERC: MachMsgId = 0x4D45_5243;
const MACH_MSG_ID_MRCS: MachMsgId = 0x4D52_4353;

#[repr(C)]
#[derive(Clone, Copy)]
struct MachMsgHeader {
    msgh_bits: MachMsgBits,
    msgh_size: MachMsgSize,
    msgh_remote_port: MachPort,
    msgh_local_port: MachPort,
    msgh_voucher_port: MachPort,
    msgh_id: MachMsgId,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct MachMsgBody {
    msgh_descriptor_count: MachMsgSize,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct MachMsgPortDescriptor {
    name: MachPort,
    pad1: MachMsgSize,
    pad2: u16,
    disposition: u8,
    type_: u8,
}

#[repr(C)]
struct MachSurfacePortsRecvMsg {
    header: MachMsgHeader,
    body: MachMsgBody,
    ports: [MachMsgPortDescriptor; SURFACE_SLOTS],
    generation: u64,
    surface_id: u32,
    slot_count: u32,
    trailer: [u8; 64],
}

// Verify exact ABI layout matches C++ `MachSurfacePortsMsg` (80-byte send layout).
const _: () = {
    assert!(size_of::<MachMsgHeader>() == 24);
    assert!(size_of::<MachMsgBody>() == 4);
    assert!(size_of::<MachMsgPortDescriptor>() == 12);
    assert!(offset_of!(MachSurfacePortsRecvMsg, body) == 24);
    assert!(offset_of!(MachSurfacePortsRecvMsg, ports) == 28);
    assert!(offset_of!(MachSurfacePortsRecvMsg, generation) == 64);
    assert!(offset_of!(MachSurfacePortsRecvMsg, surface_id) == 72);
    assert!(offset_of!(MachSurfacePortsRecvMsg, slot_count) == 76);
    assert!(offset_of!(MachSurfacePortsRecvMsg, trailer) == 80);
};

unsafe extern "C" {
    fn mach_task_self() -> MachPort;
    fn mach_port_allocate(task: MachPort, right: u32, name: *mut MachPort) -> KernReturn;
    fn mach_port_insert_right(
        task: MachPort,
        name: MachPort,
        poly: MachPort,
        poly_poly: u32,
    ) -> KernReturn;
    fn mach_port_deallocate(task: MachPort, name: MachPort) -> KernReturn;
    fn mach_port_destroy(task: MachPort, name: MachPort) -> KernReturn;
    fn mach_ports_register(
        target_task: MachPort,
        init_port_set: *const MachPort,
        init_port_set_cnt: u32,
    ) -> KernReturn;
    fn task_get_special_port(
        task: MachPort,
        which_port: c_int,
        special_port: *mut MachPort,
    ) -> KernReturn;
    fn bootstrap_register(
        bp: MachPort,
        service_name: *const c_char,
        sp: MachPort,
    ) -> KernReturn;
    fn mach_msg(
        msg: *mut c_void,
        option: MachMsgOption,
        send_size: MachMsgSize,
        rcv_size: MachMsgSize,
        rcv_name: MachPort,
        timeout: MachMsgTimeout,
        notify: MachPort,
    ) -> KernReturn;
}

#[link(name = "IOSurface", kind = "framework")]
unsafe extern "C" {
    fn IOSurfaceLookupFromMachPort(port: MachPort) -> IOSurfaceRef;
    fn IOSurfaceLock(buffer: IOSurfaceRef, options: u32, seed: *mut u32) -> KernReturn;
    fn IOSurfaceUnlock(buffer: IOSurfaceRef, options: u32, seed: *mut u32) -> KernReturn;
    fn IOSurfaceGetPlaneCount(buffer: IOSurfaceRef) -> usize;
    fn IOSurfaceGetWidth(buffer: IOSurfaceRef) -> usize;
    fn IOSurfaceGetHeight(buffer: IOSurfaceRef) -> usize;
    fn IOSurfaceGetBytesPerRow(buffer: IOSurfaceRef) -> usize;
    fn IOSurfaceGetBytesPerElement(buffer: IOSurfaceRef) -> usize;
    fn IOSurfaceGetBaseAddress(buffer: IOSurfaceRef) -> *mut c_void;
    fn IOSurfaceGetWidthOfPlane(buffer: IOSurfaceRef, plane_index: usize) -> usize;
    fn IOSurfaceGetHeightOfPlane(buffer: IOSurfaceRef, plane_index: usize) -> usize;
    fn IOSurfaceGetBytesPerRowOfPlane(buffer: IOSurfaceRef, plane_index: usize) -> usize;
    fn IOSurfaceGetBytesPerElementOfPlane(buffer: IOSurfaceRef, plane_index: usize) -> usize;
    fn IOSurfaceGetBaseAddressOfPlane(buffer: IOSurfaceRef, plane_index: usize) -> *mut c_void;
}

#[link(name = "CoreVideo", kind = "framework")]
unsafe extern "C" {
    fn CVPixelBufferCreateWithIOSurface(
        allocator: CFAllocatorRef,
        surface: IOSurfaceRef,
        pixel_buffer_attributes: CFDictionaryRef,
        pixel_buffer_out: *mut CVPixelBufferRef,
    ) -> CVReturn;
}

static SERVICE_SEQ: AtomicU64 = AtomicU64::new(1);

/// Owned Mach receive port endpoint used to receive `IOSurface` Mach port sets
/// from a `mercury_runtime_host` child process.
pub struct MachPortReceiver {
    port: MachPort,
    service_name: String,
    bootstrap_registered: bool,
}

impl MachPortReceiver {
    /// Allocate a Mach receive right + send right and attempt entitlement-free
    /// `bootstrap_register` under a unique per-process service name.
    pub fn new() -> io::Result<Self> {
        let task = unsafe { mach_task_self() };
        let mut port: MachPort = MACH_PORT_NULL;

        let kr = unsafe { mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &mut port) };
        if kr != KERN_SUCCESS || port == MACH_PORT_NULL {
            return Err(io::Error::other(format!(
                "mach_port_allocate failed: kr={kr}"
            )));
        }

        let kr = unsafe { mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND) };
        if kr != KERN_SUCCESS {
            unsafe {
                let _ = mach_port_destroy(task, port);
            }
            return Err(io::Error::other(format!(
                "mach_port_insert_right failed: kr={kr}"
            )));
        }

        let seq = SERVICE_SEQ.fetch_add(1, Ordering::Relaxed);
        let service_name = format!("com.mercury.editor.ipc.{}.{seq}", std::process::id());
        let mut bootstrap_registered = false;

        let mut bootstrap_port: MachPort = MACH_PORT_NULL;
        let bp_kr =
            unsafe { task_get_special_port(task, TASK_BOOTSTRAP_PORT, &mut bootstrap_port) };
        if bp_kr == KERN_SUCCESS
            && bootstrap_port != MACH_PORT_NULL
            && let Ok(c_name) = CString::new(service_name.as_str())
        {
            let reg_kr = unsafe { bootstrap_register(bootstrap_port, c_name.as_ptr(), port) };
            if reg_kr == KERN_SUCCESS {
                bootstrap_registered = true;
            }
        }

        Ok(Self {
            port,
            service_name,
            bootstrap_registered,
        })
    }

    pub fn service_name(&self) -> &str {
        &self.service_name
    }

    pub fn is_bootstrap_registered(&self) -> bool {
        self.bootstrap_registered
    }

    /// Register this port in the current task's inherited `mach_ports_register`
    /// table right before spawning a child process (caller must hold a spawn mutex).
    pub fn register_for_spawn(&self) -> io::Result<()> {
        let task = unsafe { mach_task_self() };
        let kr = unsafe { mach_ports_register(task, &self.port, 1) };
        if kr != KERN_SUCCESS {
            return Err(io::Error::other(format!(
                "mach_ports_register failed: kr={kr}"
            )));
        }
        Ok(())
    }

    /// Clear the task's inherited `mach_ports_register` table immediately after spawn.
    pub fn unregister_for_spawn(&self) {
        let task = unsafe { mach_task_self() };
        unsafe {
            let _ = mach_ports_register(task, ptr::null(), 0);
        }
    }

    /// Receive one 3-slot `IOSurface` Mach port message with `timeout`.
    pub fn recv_surface_ring(&self, timeout: Duration) -> io::Result<MacosSurfaceRing> {
        let mut msg: MachSurfacePortsRecvMsg = unsafe { std::mem::zeroed() };
        msg.header.msgh_size = size_of::<MachSurfacePortsRecvMsg>() as MachMsgSize;
        msg.header.msgh_local_port = self.port;

        let timeout_ms = timeout.as_millis().clamp(1, u32::MAX as u128) as MachMsgTimeout;
        let kr = unsafe {
            mach_msg(
                &mut msg as *mut MachSurfacePortsRecvMsg as *mut c_void,
                MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                0,
                size_of::<MachSurfacePortsRecvMsg>() as MachMsgSize,
                self.port,
                timeout_ms,
                MACH_PORT_NULL,
            )
        };
        if kr == MACH_RCV_TIMED_OUT {
            return Err(io::Error::new(
                io::ErrorKind::TimedOut,
                "timed out waiting for Mach IOSurface port message",
            ));
        }
        if kr != KERN_SUCCESS {
            return Err(io::Error::other(format!(
                "mach_msg receive failed: kr=0x{:x}",
                kr as u32
            )));
        }

        let task = unsafe { mach_task_self() };
        let received_ports = [
            msg.ports[0].name,
            msg.ports[1].name,
            msg.ports[2].name,
        ];

        let deallocate_all = |ports: &[MachPort]| {
            for &p in ports {
                if p != MACH_PORT_NULL {
                    unsafe {
                        let _ = mach_port_deallocate(task, p);
                    }
                }
            }
        };

        if msg.header.msgh_id != MACH_MSG_ID_MERC && msg.header.msgh_id != MACH_MSG_ID_MRCS {
            deallocate_all(&received_ports);
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("unexpected Mach msgh_id: 0x{:08x}", msg.header.msgh_id as u32),
            ));
        }
        if (msg.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) == 0
            || msg.body.msgh_descriptor_count != SURFACE_SLOTS as u32
            || msg.slot_count != SURFACE_SLOTS as u32
        {
            deallocate_all(&received_ports);
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!(
                    "invalid Mach surface descriptor count={} slot_count={}",
                    msg.body.msgh_descriptor_count, msg.slot_count
                ),
            ));
        }

        let Some(surface) = SurfaceKind::from_mach_id(msg.surface_id) else {
            deallocate_all(&received_ports);
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("unknown Mach surface_id {}", msg.surface_id),
            ));
        };

        let mut slots = Vec::with_capacity(SURFACE_SLOTS);
        for (idx, &port) in received_ports.iter().enumerate() {
            if port == MACH_PORT_NULL {
                deallocate_all(&received_ports[idx..]);
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    format!("slot {idx} had MACH_PORT_NULL"),
                ));
            }
            let iosurface = unsafe { IOSurfaceLookupFromMachPort(port) };
            unsafe {
                let _ = mach_port_deallocate(task, port);
            }
            if iosurface.is_null() {
                deallocate_all(&received_ports[idx + 1..]);
                return Err(io::Error::other(format!(
                    "IOSurfaceLookupFromMachPort failed for slot {idx}"
                )));
            }

            let mut pb_raw: CVPixelBufferRef = ptr::null_mut();
            let cv_rc = unsafe {
                CVPixelBufferCreateWithIOSurface(
                    kCFAllocatorDefault,
                    iosurface,
                    ptr::null(),
                    &mut pb_raw,
                )
            };
            if cv_rc != K_CV_RETURN_SUCCESS || pb_raw.is_null() {
                unsafe {
                    CFRelease(iosurface);
                }
                deallocate_all(&received_ports[idx + 1..]);
                return Err(io::Error::other(format!(
                    "CVPixelBufferCreateWithIOSurface failed for slot {idx}: cv_rc={cv_rc}"
                )));
            }

            let pixel_buffer = unsafe { CVPixelBuffer::wrap_under_create_rule(pb_raw) };
            slots.push(MacosSurfaceSlot {
                pixel_buffer,
                iosurface,
            });
        }

        let width = unsafe { IOSurfaceGetWidth(slots[0].iosurface) } as u32;
        let height = unsafe { IOSurfaceGetHeight(slots[0].iosurface) } as u32;

        Ok(MacosSurfaceRing {
            surface,
            generation: msg.generation,
            width,
            height,
            slots,
        })
    }
}

impl Drop for MachPortReceiver {
    fn drop(&mut self) {
        if self.port != MACH_PORT_NULL {
            let task = unsafe { mach_task_self() };
            unsafe {
                let _ = mach_port_destroy(task, self.port);
            }
            self.port = MACH_PORT_NULL;
        }
    }
}

/// One imported macOS `IOSurface` + zero-copy `CVPixelBuffer` slot.
pub struct MacosSurfaceSlot {
    pixel_buffer: CVPixelBuffer,
    iosurface: IOSurfaceRef,
}

impl MacosSurfaceSlot {
    pub fn pixel_buffer(&self) -> &CVPixelBuffer {
        &self.pixel_buffer
    }

    /// Raw retained `IOSurfaceRef` backing this slot. Valid for the lifetime of `&self`.
    pub fn iosurface_raw(&self) -> *mut c_void {
        self.iosurface
    }

    /// Lock the backing `IOSurface` read-only and compute its 64-bit FNV-1a
    /// pixel checksum (matching `mercury_runtime_host`'s active-row hash).
    pub fn checksum(&self) -> io::Result<u64> {
        // SAFETY: `self.iosurface` is a valid retained IOSurfaceRef owned by this slot.
        unsafe { iosurface_checksum(self.iosurface) }
    }
}

impl Drop for MacosSurfaceSlot {
    fn drop(&mut self) {
        if !self.iosurface.is_null() {
            unsafe {
                CFRelease(self.iosurface);
            }
            self.iosurface = ptr::null_mut();
        }
    }
}

/// Imported 3-slot `IOSurface` / `CVPixelBuffer` ring for one `(surface, generation)`.
pub struct MacosSurfaceRing {
    surface: SurfaceKind,
    generation: u64,
    width: u32,
    height: u32,
    slots: Vec<MacosSurfaceSlot>,
}

impl MacosSurfaceRing {
    pub const fn surface(&self) -> SurfaceKind {
        self.surface
    }

    pub const fn generation(&self) -> u64 {
        self.generation
    }

    pub const fn width(&self) -> u32 {
        self.width
    }

    pub const fn height(&self) -> u32 {
        self.height
    }

    pub fn slot_count(&self) -> usize {
        self.slots.len()
    }

    pub fn pixel_buffer(&self, slot: usize) -> Option<&CVPixelBuffer> {
        self.slots.get(slot).map(MacosSurfaceSlot::pixel_buffer)
    }

    pub fn iosurface_raw(&self, slot: usize) -> Option<*mut c_void> {
        self.slots.get(slot).map(MacosSurfaceSlot::iosurface_raw)
    }

    pub fn slot_checksum(&self, slot: usize) -> Option<u64> {
        self.slots.get(slot)?.checksum().ok()
    }
}

/// Cache of imported 3-slot macOS `IOSurface` rings keyed by `(SurfaceKind, generation)`.
/// Evicts stale generations per surface so repeated resize cycles do not accumulate surfaces.
#[derive(Default)]
pub struct MacosSurfaceCache {
    rings: HashMap<(SurfaceKind, u64), MacosSurfaceRing>,
    pending: VecDeque<MacosSurfaceRing>,
}

impl MacosSurfaceCache {
    pub fn new() -> Self {
        Self::default()
    }

    /// Insert a ring and prune older generations for the same `SurfaceKind`.
    pub fn insert(&mut self, ring: MacosSurfaceRing) {
        let surface = ring.surface;
        let generation = ring.generation;
        self.rings
            .retain(|&(s, g), _| s != surface || g >= generation);
        self.rings.insert((surface, generation), ring);
    }

    /// Ensure `(surface, generation)` is present in the cache by draining
    /// `receiver` if needed.
    pub fn receive_for_generation(
        &mut self,
        receiver: &MachPortReceiver,
        surface: SurfaceKind,
        generation: u64,
        timeout: Duration,
    ) -> io::Result<()> {
        if self.rings.contains_key(&(surface, generation)) {
            return Ok(());
        }
        if let Some(pos) = self
            .pending
            .iter()
            .position(|r| r.surface == surface && r.generation == generation)
            && let Some(ring) = self.pending.remove(pos)
        {
            self.insert(ring);
            return Ok(());
        }

        let deadline = std::time::Instant::now() + timeout;
        loop {
            let remaining = deadline.saturating_duration_since(std::time::Instant::now());
            if remaining.is_zero() {
                return Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    format!(
                        "timed out waiting for Mach IOSurface ports for {:?} gen={generation}",
                        surface
                    ),
                ));
            }
            let ring = receiver.recv_surface_ring(remaining)?;
            if ring.surface == surface && ring.generation == generation {
                self.insert(ring);
                return Ok(());
            }
            self.pending.push_back(ring);
        }
    }

    pub fn get(&self, surface: SurfaceKind, generation: u64) -> Option<&MacosSurfaceRing> {
        self.rings.get(&(surface, generation))
    }

    pub fn clear(&mut self) {
        self.rings.clear();
        self.pending.clear();
    }
}

/// Lock an `IOSurfaceRef` read-only and compute the deterministic 64-bit FNV-1a
/// checksum over active pixel bytes (skipping row-stride padding).
///
/// For bi-planar NV12 (`420f`), hashes Plane 0 (`h` rows of `w` bytes) followed
/// by Plane 1 (`h/2` rows of `w1 * bytes_per_element_1` == `w` bytes).
///
/// # Safety
/// `surf` must be a valid `IOSurfaceRef` (or null, which returns `InvalidInput`).
pub unsafe fn iosurface_checksum(surf: IOSurfaceRef) -> io::Result<u64> {
    if surf.is_null() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "null IOSurfaceRef",
        ));
    }

    let lock_kr = unsafe { IOSurfaceLock(surf, K_IO_SURFACE_LOCK_READ_ONLY, ptr::null_mut()) };
    if lock_kr != KERN_SUCCESS {
        return Err(io::Error::other(format!(
            "IOSurfaceLock failed: kr={lock_kr}"
        )));
    }

    let mut hash = fnv1a64_init();
    let plane_count = unsafe { IOSurfaceGetPlaneCount(surf) };
    if plane_count >= 2 {
        for plane in 0..2usize {
            let w = unsafe { IOSurfaceGetWidthOfPlane(surf, plane) };
            let h = unsafe { IOSurfaceGetHeightOfPlane(surf, plane) };
            let bpe = unsafe { IOSurfaceGetBytesPerElementOfPlane(surf, plane) }.max(1);
            let bpr = unsafe { IOSurfaceGetBytesPerRowOfPlane(surf, plane) };
            let base = unsafe { IOSurfaceGetBaseAddressOfPlane(surf, plane) } as *const u8;
            let active_row = w * bpe;
            if !base.is_null() && bpr >= active_row && h > 0 && active_row > 0 {
                let total = bpr * h;
                let slice = unsafe { std::slice::from_raw_parts(base, total) };
                for y in 0..h {
                    let start = y * bpr;
                    hash = fnv1a64_update(hash, &slice[start..start + active_row]);
                }
            }
        }
    } else {
        let w = unsafe { IOSurfaceGetWidth(surf) };
        let h = unsafe { IOSurfaceGetHeight(surf) };
        let bpe = unsafe { IOSurfaceGetBytesPerElement(surf) }.max(1);
        let bpr = unsafe { IOSurfaceGetBytesPerRow(surf) };
        let base = unsafe { IOSurfaceGetBaseAddress(surf) } as *const u8;
        let active_row = w * bpe;
        if !base.is_null() && bpr >= active_row && h > 0 && active_row > 0 {
            let total = bpr * h;
            let slice = unsafe { std::slice::from_raw_parts(base, total) };
            for y in 0..h {
                let start = y * bpr;
                hash = fnv1a64_update(hash, &slice[start..start + active_row]);
            }
        }
    }

    unsafe {
        let _ = IOSurfaceUnlock(surf, K_IO_SURFACE_LOCK_READ_ONLY, ptr::null_mut());
    }
    Ok(hash)
}

#[cfg(test)]
mod tests {
    use super::*;
    use core_foundation::base::TCFType;
    use core_foundation::dictionary::CFDictionary;
    use core_foundation::string::CFString;

    const MACH_SEND_MSG: MachMsgOption = 0x0000_0001;
    const MACH_MSG_TYPE_COPY_SEND: u8 = 19;
    const MACH_MSG_PORT_DESCRIPTOR: u8 = 0;
    const K_CV_PIXEL_FORMAT_420F: u32 = u32::from_be_bytes(*b"420f");

    #[repr(C)]
    struct MachSurfacePortsSendMsg {
        header: MachMsgHeader,
        body: MachMsgBody,
        ports: [MachMsgPortDescriptor; SURFACE_SLOTS],
        generation: u64,
        surface_id: u32,
        slot_count: u32,
    }

    const _: () = assert!(size_of::<MachSurfacePortsSendMsg>() == 80);

    unsafe extern "C" {
        fn bootstrap_look_up(
            bp: MachPort,
            service_name: *const c_char,
            sp: *mut MachPort,
        ) -> KernReturn;
    }

    #[link(name = "IOSurface", kind = "framework")]
    unsafe extern "C" {
        fn IOSurfaceCreateMachPort(buffer: IOSurfaceRef) -> MachPort;
    }

    #[link(name = "CoreVideo", kind = "framework")]
    unsafe extern "C" {
        static kCVPixelBufferIOSurfacePropertiesKey: core_foundation::string::CFStringRef;
        fn CVPixelBufferCreate(
            allocator: CFAllocatorRef,
            width: usize,
            height: usize,
            pixel_format_type: u32,
            pixel_buffer_attributes: CFDictionaryRef,
            pixel_buffer_out: *mut CVPixelBufferRef,
        ) -> CVReturn;
        fn CVPixelBufferGetIOSurface(pixel_buffer: CVPixelBufferRef) -> IOSurfaceRef;
    }

    #[test]
    fn mach_receiver_allocates_and_registers_cleanly() {
        let rx = MachPortReceiver::new().expect("MachPortReceiver::new failed");
        assert!(rx.service_name().starts_with("com.mercury.editor.ipc."));
        assert!(rx.is_bootstrap_registered());
        // Should cleanly time out with TimedOut when no messages are queued.
        let err = rx
            .recv_surface_ring(Duration::from_millis(10))
            .err()
            .expect("expected timeout");
        assert_eq!(err.kind(), io::ErrorKind::TimedOut);
    }

    #[test]
    fn iosurface_nv12_mach_port_handoff_and_checksum_roundtrip() {
        let rx = MachPortReceiver::new().expect("MachPortReceiver::new failed");
        let task = unsafe { mach_task_self() };

        // Look up the registered service via bootstrap_look_up, matching child behavior.
        let mut bp: MachPort = MACH_PORT_NULL;
        assert_eq!(
            unsafe { task_get_special_port(task, TASK_BOOTSTRAP_PORT, &mut bp) },
            KERN_SUCCESS
        );
        let c_name = CString::new(rx.service_name()).unwrap();
        let mut remote_port: MachPort = MACH_PORT_NULL;
        assert_eq!(
            unsafe { bootstrap_look_up(bp, c_name.as_ptr(), &mut remote_port) },
            KERN_SUCCESS
        );
        assert_ne!(remote_port, MACH_PORT_NULL);

        let width = 32usize;
        let height = 16usize;
        let empty_dict = CFDictionary::<CFString, CFString>::from_CFType_pairs(&[]);
        let key = unsafe { CFString::wrap_under_get_rule(kCVPixelBufferIOSurfacePropertiesKey) };
        let attrs = CFDictionary::from_CFType_pairs(&[(key.as_CFType(), empty_dict.as_CFType())]);

        let mut pbs = Vec::with_capacity(SURFACE_SLOTS);
        let mut exported_ports = [MACH_PORT_NULL; SURFACE_SLOTS];
        let mut expected_checksums = [0u64; SURFACE_SLOTS];

        for slot in 0..SURFACE_SLOTS {
            let mut pb_raw: CVPixelBufferRef = ptr::null_mut();
            let rc = unsafe {
                CVPixelBufferCreate(
                    kCFAllocatorDefault,
                    width,
                    height,
                    K_CV_PIXEL_FORMAT_420F,
                    attrs.as_concrete_TypeRef(),
                    &mut pb_raw,
                )
            };
            assert_eq!(rc, K_CV_RETURN_SUCCESS);
            assert!(!pb_raw.is_null());
            let pb = unsafe { CVPixelBuffer::wrap_under_create_rule(pb_raw) };

            let surf = unsafe { CVPixelBufferGetIOSurface(pb.as_concrete_TypeRef()) };
            assert!(!surf.is_null());
            assert_eq!(unsafe { IOSurfaceLock(surf, 0, ptr::null_mut()) }, KERN_SUCCESS);

            // Fill Plane 0 (Y) and Plane 1 (CbCr) with deterministic non-zero bytes.
            let mut h = fnv1a64_init();
            for plane in 0..2usize {
                let pw = unsafe { IOSurfaceGetWidthOfPlane(surf, plane) };
                let ph = unsafe { IOSurfaceGetHeightOfPlane(surf, plane) };
                let bpe = unsafe { IOSurfaceGetBytesPerElementOfPlane(surf, plane) }.max(1);
                let bpr = unsafe { IOSurfaceGetBytesPerRowOfPlane(surf, plane) };
                let base = unsafe { IOSurfaceGetBaseAddressOfPlane(surf, plane) } as *mut u8;
                let active_row = pw * bpe;
                let slice = unsafe { std::slice::from_raw_parts_mut(base, bpr * ph) };
                for y in 0..ph {
                    let row_start = y * bpr;
                    for x in 0..active_row {
                        slice[row_start + x] =
                            ((x.wrapping_mul(7) ^ y.wrapping_mul(13) ^ (slot * 53 + plane * 19))
                                & 0xff) as u8;
                    }
                    h = fnv1a64_update(h, &slice[row_start..row_start + active_row]);
                }
            }
            expected_checksums[slot] = h;
            assert_eq!(unsafe { IOSurfaceUnlock(surf, 0, ptr::null_mut()) }, KERN_SUCCESS);

            let port = unsafe { IOSurfaceCreateMachPort(surf) };
            assert_ne!(port, MACH_PORT_NULL);
            exported_ports[slot] = port;
            pbs.push(pb);
        }

        let mut msg = MachSurfacePortsSendMsg {
            header: MachMsgHeader {
                msgh_bits: MACH_MSGH_BITS_COMPLEX | u32::from(MACH_MSG_TYPE_COPY_SEND),
                msgh_size: size_of::<MachSurfacePortsSendMsg>() as MachMsgSize,
                msgh_remote_port: remote_port,
                msgh_local_port: MACH_PORT_NULL,
                msgh_voucher_port: MACH_PORT_NULL,
                msgh_id: MACH_MSG_ID_MERC,
            },
            body: MachMsgBody {
                msgh_descriptor_count: SURFACE_SLOTS as u32,
            },
            ports: std::array::from_fn(|i| MachMsgPortDescriptor {
                name: exported_ports[i],
                pad1: 0,
                pad2: 0,
                disposition: MACH_MSG_TYPE_COPY_SEND,
                type_: MACH_MSG_PORT_DESCRIPTOR,
            }),
            generation: 42,
            surface_id: SurfaceKind::MainViewport.to_mach_id(),
            slot_count: SURFACE_SLOTS as u32,
        };

        let send_kr = unsafe {
            mach_msg(
                &mut msg as *mut MachSurfacePortsSendMsg as *mut c_void,
                MACH_SEND_MSG,
                size_of::<MachSurfacePortsSendMsg>() as MachMsgSize,
                0,
                MACH_PORT_NULL,
                0,
                MACH_PORT_NULL,
            )
        };
        assert_eq!(send_kr, KERN_SUCCESS, "mach_msg send failed: {send_kr}");

        for p in exported_ports {
            unsafe {
                let _ = mach_port_deallocate(task, p);
            }
        }
        unsafe {
            let _ = mach_port_deallocate(task, remote_port);
        }

        let ring = rx
            .recv_surface_ring(Duration::from_secs(1))
            .expect("recv_surface_ring failed");
        assert_eq!(ring.surface(), SurfaceKind::MainViewport);
        assert_eq!(ring.generation(), 42);
        assert_eq!(ring.width(), width as u32);
        assert_eq!(ring.height(), height as u32);
        assert_eq!(ring.slot_count(), SURFACE_SLOTS);
        for (slot, &expected) in expected_checksums.iter().enumerate() {
            assert!(ring.pixel_buffer(slot).is_some());
            assert_eq!(ring.slot_checksum(slot), Some(expected));
            assert_ne!(expected, 0);
        }
    }
}
