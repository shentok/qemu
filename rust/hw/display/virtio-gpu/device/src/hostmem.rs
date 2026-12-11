// SPDX-License-Identifier: GPL-2.0-or-later
//! Host memory region shared with the guest through a PCI BAR.
//!
//! The PCI wrapper owns the memory region and passes it to the device
//! before realize.  The mapping and subregions live in the C bridge so
//! that the QOM memory API is only used from C.

use std::ffi::c_void;

/// The host memory state owned by the C bridge.
#[repr(C)]
pub struct Hostmem {
    _private: [u8; 0],
}

unsafe extern "C" {
    fn virtio_gpu_rust_hostmem_init(mr: *mut c_void, size: u64) -> *mut c_void;
}

/// Map the BAR memory and add it as the background of `mr`.
pub fn init(mr: u64, size: u64) -> Option<*mut Hostmem> {
    let mr = mr as *mut c_void;
    if mr.is_null() {
        return None;
    }
    let hostmem = unsafe { virtio_gpu_rust_hostmem_init(mr, size) };
    (!hostmem.is_null()).then_some(hostmem.cast())
}
