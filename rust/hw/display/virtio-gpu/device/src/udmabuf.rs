// SPDX-License-Identifier: GPL-2.0-or-later

//! udmabuf handling for guest-backed blobs.
//!
//! Turning guest memory into a single host mapping needs QEMU's RAM block
//! bookkeeping, so it stays in C.  This module wraps the C helpers in a type
//! that releases the mapping on drop.

use std::ffi::c_void;
use std::ptr::NonNull;

use virtio_gpu::sys::iovec;

/// Opaque `struct virtio_gpu_rust_udmabuf`.
#[repr(C)]
struct Udmabuf {
    _private: [u8; 0],
}

unsafe extern "C" {
    fn virtio_gpu_rust_have_udmabuf() -> bool;
    fn virtio_gpu_rust_udmabuf_map(iov: *mut iovec, iov_cnt: u32, blob_size: u64) -> *mut Udmabuf;
    fn virtio_gpu_rust_udmabuf_ptr(udmabuf: *mut Udmabuf) -> *mut c_void;
    fn virtio_gpu_rust_udmabuf_unmap(udmabuf: *mut Udmabuf);
}

/// Whether the host can expose guest memory as a udmabuf.
pub fn available() -> bool {
    unsafe { virtio_gpu_rust_have_udmabuf() }
}

/// A host-side view of a blob's guest memory.
pub struct Mapping {
    udmabuf: NonNull<Udmabuf>,
}

impl Mapping {
    /// Map `blob_size` bytes of the guest mapping described by `iov`.
    pub fn new(iov: *mut iovec, iov_cnt: u32, blob_size: u64) -> Option<Self> {
        let udmabuf =
            NonNull::new(unsafe { virtio_gpu_rust_udmabuf_map(iov, iov_cnt, blob_size) })?;
        Some(Self { udmabuf })
    }

    /// The host address of the mapped blob.
    ///
    /// This is null for a zero-sized blob, which the C helper leaves unmapped.
    pub fn as_ptr(&self) -> *mut u8 {
        unsafe { virtio_gpu_rust_udmabuf_ptr(self.udmabuf.as_ptr()) }.cast()
    }
}

impl Drop for Mapping {
    fn drop(&mut self) {
        unsafe { virtio_gpu_rust_udmabuf_unmap(self.udmabuf.as_ptr()) };
    }
}
