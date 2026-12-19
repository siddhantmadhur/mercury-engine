// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Cross-platform 3-slot shared-memory BGRA8 pixel ring reader.
//!
//! Layout agreed with `mercury_runtime_host`:
//! - Single contiguous shared-memory region containing `slot_count` (3) slots.
//! - Each slot is `stride * height` bytes (`stride >= width * 4`).
//! - Slot `s` begins at byte offset `s * stride * height`.
//! - Pixel checksum is 64-bit FNV-1a hashed row-by-row over the active
//!   `width * 4` bytes of each row (`y in 0..height`), skipping row padding.

use crate::protocol::{fnv1a64_init, fnv1a64_update};
use std::io;

#[cfg(unix)]
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

/// Read-only 3-slot shared-memory pixel ring mapped from `mercury_runtime_host`.
pub struct ShmSurfaceRing {
    #[cfg(unix)]
    ptr: *const u8,
    #[cfg(unix)]
    map_len: usize,
    #[cfg(not(unix))]
    data: Vec<u8>,
    generation: u64,
    width: u32,
    height: u32,
    stride: u32,
    slot_count: usize,
}

#[cfg(unix)]
unsafe impl Send for ShmSurfaceRing {}
#[cfg(unix)]
unsafe impl Sync for ShmSurfaceRing {}

impl ShmSurfaceRing {
    /// Map a 3-slot BGRA8 SHM ring from a received POSIX file descriptor.
    #[cfg(unix)]
    pub fn from_fd(
        fd: OwnedFd,
        generation: u64,
        width: u32,
        height: u32,
        stride: u32,
        slot_count: usize,
    ) -> io::Result<Self> {
        let total_size = validate_layout(width, height, stride, slot_count)?;

        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        let rc = unsafe { libc::fstat(fd.as_raw_fd(), &mut st) };
        if rc != 0 {
            return Err(io::Error::last_os_error());
        }
        let actual_size = usize::try_from(st.st_size).unwrap_or(0);
        if actual_size < total_size {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("SHM backing size {actual_size} is smaller than expected {total_size}"),
            ));
        }

        let mapped = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                total_size,
                libc::PROT_READ,
                libc::MAP_SHARED,
                fd.as_raw_fd(),
                0,
            )
        };
        if mapped == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }

        // POSIX mmap retains the backing object after closing the FD.
        drop(fd);

        Ok(Self {
            ptr: mapped as *const u8,
            map_len: total_size,
            generation,
            width,
            height,
            stride,
            slot_count,
        })
    }

    /// Open and map a POSIX shared memory object by `shm_open` name.
    #[cfg(unix)]
    pub fn from_shm_name(
        name: &str,
        generation: u64,
        width: u32,
        height: u32,
        stride: u32,
        slot_count: usize,
    ) -> io::Result<Self> {
        let c_name = std::ffi::CString::new(name)
            .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "invalid shm name"))?;
        let raw_fd = unsafe { libc::shm_open(c_name.as_ptr(), libc::O_RDONLY, 0) };
        if raw_fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let fd = unsafe { OwnedFd::from_raw_fd(raw_fd) };
        Self::from_fd(fd, generation, width, height, stride, slot_count)
    }

    /// Windows mapping stub for Phase 0.
    #[cfg(windows)]
    pub fn from_shm_name(
        _name: &str,
        _generation: u64,
        _width: u32,
        _height: u32,
        _stride: u32,
        _slot_count: usize,
    ) -> io::Result<Self> {
        Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Windows OpenFileMappingW SHM reader is not yet implemented in Phase 0",
        ))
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

    pub const fn stride(&self) -> u32 {
        self.stride
    }

    pub const fn slot_count(&self) -> usize {
        self.slot_count
    }

    pub const fn slot_byte_len(&self) -> usize {
        (self.stride as usize) * (self.height as usize)
    }

    /// Borrow the raw pixel slice for `slot` (`0..slot_count`).
    pub fn slot_bytes(&self, slot: usize) -> Option<&[u8]> {
        if slot >= self.slot_count {
            return None;
        }
        let slot_len = self.slot_byte_len();
        let offset = slot.checked_mul(slot_len)?;
        let end = offset.checked_add(slot_len)?;

        #[cfg(unix)]
        {
            if end > self.map_len {
                return None;
            }
            // SAFETY: mmap succeeded for `self.map_len` bytes and remains valid until Drop.
            let all = unsafe { std::slice::from_raw_parts(self.ptr, self.map_len) };
            Some(&all[offset..end])
        }
        #[cfg(not(unix))]
        {
            self.data.get(offset..end)
        }
    }

    /// Compute the 64-bit FNV-1a checksum over active BGRA8 bytes (`width * 4`
    /// per row, skipping any stride padding) for `slot`.
    pub fn slot_checksum(&self, slot: usize) -> Option<u64> {
        let bytes = self.slot_bytes(slot)?;
        Some(bgra_checksum(
            bytes,
            self.width as usize,
            self.height as usize,
            self.stride as usize,
        ))
    }
}

#[cfg(unix)]
impl Drop for ShmSurfaceRing {
    fn drop(&mut self) {
        if !self.ptr.is_null() && self.map_len > 0 {
            unsafe {
                let _ = libc::munmap(self.ptr as *mut libc::c_void, self.map_len);
            }
        }
    }
}

/// Compute the row-by-row 64-bit FNV-1a checksum of a BGRA8 image buffer,
/// hashing `width * 4` active bytes for each of the `height` rows.
pub fn bgra_checksum(slot_bytes: &[u8], width: usize, height: usize, stride: usize) -> u64 {
    let active_row = width * 4;
    let mut hash = fnv1a64_init();
    for y in 0..height {
        let row_start = y * stride;
        let row_end = row_start + active_row;
        if let Some(row) = slot_bytes.get(row_start..row_end) {
            hash = fnv1a64_update(hash, row);
        }
    }
    hash
}

fn validate_layout(width: u32, height: u32, stride: u32, slot_count: usize) -> io::Result<usize> {
    if width == 0 || height == 0 || slot_count == 0 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!(
                "invalid SHM surface dimensions: {width}x{height} slots={slot_count}"
            ),
        ));
    }
    let min_stride = width
        .checked_mul(4)
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "width overflow"))?;
    if stride < min_stride {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("stride {stride} < width*4 ({min_stride})"),
        ));
    }
    let slot_bytes = (stride as usize)
        .checked_mul(height as usize)
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "slot byte size overflow"))?;
    slot_bytes
        .checked_mul(slot_count)
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "total SHM size overflow"))
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use crate::protocol::{Envelope, PixelFormat, SURFACE_SLOTS, SurfaceAllocatedEvent, SurfaceKind, events};
    use crate::transport::IpcStream;
    use std::io::Write;
    use std::os::fd::AsRawFd;

    #[test]
    fn maps_three_slot_shm_ring_over_scm_rights_and_matches_checksum() {
        let width = 16u32;
        let height = 8u32;
        let stride = width * 4 + 16; // Deliberately padded stride to test active-byte hashing.
        let slot_len = (stride * height) as usize;
        let total_len = slot_len * SURFACE_SLOTS;

        let tmp_path = std::env::temp_dir().join(format!(
            "mercury_shm_ring_unit_{}.bin",
            std::process::id()
        ));
        let mut backing = std::fs::OpenOptions::new()
            .create(true)
            .truncate(true)
            .read(true)
            .write(true)
            .open(&tmp_path)
            .unwrap();
        let _ = std::fs::remove_file(&tmp_path);

        let mut buf = vec![0xAAu8; total_len];
        let mut expected_checksums = [0u64; SURFACE_SLOTS];
        for (slot, expected) in expected_checksums.iter_mut().enumerate() {
            let slot_base = slot * slot_len;
            let mut h = fnv1a64_init();
            for y in 0..height as usize {
                let row_start = slot_base + y * stride as usize;
                for x in 0..width as usize {
                    let px = row_start + x * 4;
                    buf[px] = ((x + slot * 17) & 0xff) as u8;
                    buf[px + 1] = ((y + slot * 31) & 0xff) as u8;
                    buf[px + 2] = ((x ^ y ^ slot) & 0xff) as u8;
                    buf[px + 3] = 0xff;
                }
                h = fnv1a64_update(h, &buf[row_start..row_start + (width as usize * 4)]);
            }
            *expected = h;
        }
        backing.write_all(&buf).unwrap();

        let (mut tx, mut rx) = IpcStream::pair().unwrap();
        let ev = Envelope::event(
            events::SURFACE_ALLOCATED,
            &SurfaceAllocatedEvent {
                surface: SurfaceKind::MainViewport,
                generation: 3,
                width,
                height,
                stride,
                slot_count: SURFACE_SLOTS as u32,
                pixel_format: PixelFormat::Bgra8Shm,
                shm_name: None,
                mach_slot_count: None,
            },
        )
        .unwrap();
        tx.send_frame(&ev, Some(backing.as_raw_fd())).unwrap();

        let (_got_ev, maybe_fd) = rx.recv_frame().unwrap();
        let fd = maybe_fd.expect("expected SHM FD");
        let ring = ShmSurfaceRing::from_fd(fd, 3, width, height, stride, SURFACE_SLOTS).unwrap();

        assert_eq!(ring.generation(), 3);
        assert_eq!(ring.slot_count(), SURFACE_SLOTS);
        for (slot, &expected) in expected_checksums.iter().enumerate() {
            assert_eq!(ring.slot_checksum(slot), Some(expected));
            assert_ne!(expected, 0);
        }
        assert!(ring.slot_bytes(SURFACE_SLOTS).is_none());
    }
}
