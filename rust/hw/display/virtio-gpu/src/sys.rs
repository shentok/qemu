// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The C API used by the mapping helpers.
//!
//! Everything here is a thin, unsafe binding; the mapping logic lives in
//! [`crate::mapping`].

use std::{
    ffi::{c_char, c_int, c_uint, c_void},
    mem::size_of,
};

pub use libc::iovec;

/// `hwaddr` from `include/exec/hwaddr.h`.
#[allow(non_camel_case_types)]
pub type hwaddr = u64;

/// Opaque `AddressSpace`; the mapping helpers only pass it back to C.
#[repr(C)]
pub struct AddressSpace {
    _private: [u8; 0],
}

/// Copy of `MemTxAttrs` from `include/exec/memattrs.h`.
///
/// The field is a 31-bit bitfield set; only its size and alignment
/// matter here, since the mapping helpers always pass
/// `MEMTXATTRS_UNSPECIFIED`.
#[repr(C)]
pub struct MemTxAttrs {
    _bindgen_align: [u32; 0],
    _bits: [u8; 4],
    pub unspecified: bool,
    _reserved1: u8,
    _reserved2: u16,
}

// The C definition has a compile-time assertion that it fits in 8 bytes.
const _: () = assert!(size_of::<MemTxAttrs>() == 8);

/// `LOG_GUEST_ERROR` from `include/qemu/log.h`.
const LOG_GUEST_ERROR: c_uint = 1u32 << 11;

unsafe extern "C" {
    pub fn address_space_map(
        as_: *mut AddressSpace,
        addr: hwaddr,
        plen: *mut hwaddr,
        is_write: bool,
        attrs: MemTxAttrs,
    ) -> *mut c_void;

    pub fn address_space_unmap(
        as_: *mut AddressSpace,
        buffer: *mut c_void,
        len: hwaddr,
        is_write: bool,
        access_len: hwaddr,
    );

    fn iov_to_buf_full(
        iov: *const iovec,
        iov_cnt: c_uint,
        offset: usize,
        buf: *mut c_void,
        bytes: usize,
    ) -> usize;

    static qemu_loglevel: c_uint;

    fn qemu_log(fmt: *const c_char, ...);
}

/// Read the guest memory entries from the virtqueue buffer.
pub unsafe fn read_entries(
    out_sg: *const iovec,
    out_num: c_uint,
    offset: usize,
    buf: *mut c_void,
    bytes: usize,
) -> usize {
    unsafe { iov_to_buf_full(out_sg, out_num, offset, buf, bytes) }
}

/// Copy of `MEMTXATTRS_UNSPECIFIED`.
pub fn memtxattrs_unspecified() -> MemTxAttrs {
    let mut attrs = unsafe { std::mem::zeroed::<MemTxAttrs>() };
    attrs.unspecified = true;
    attrs
}

pub unsafe fn log_too_many_entries(caller: *const c_char, nr_entries: u32) {
    if unsafe { qemu_loglevel } & LOG_GUEST_ERROR != 0 {
        unsafe {
            qemu_log(
                c"%s: nr_entries is too big (%d > 16384)\n".as_ptr(),
                caller,
                nr_entries as c_int,
            );
        }
    }
}

pub unsafe fn log_short_read(caller: *const c_char, size: usize, expected: usize) {
    if unsafe { qemu_loglevel } & LOG_GUEST_ERROR != 0 {
        unsafe {
            qemu_log(
                c"%s: command data size incorrect %zu vs %zu\n".as_ptr(),
                caller,
                size,
                expected,
            );
        }
    }
}

pub unsafe fn log_map_failed(caller: *const c_char, entry: u32) {
    if unsafe { qemu_loglevel } & LOG_GUEST_ERROR != 0 {
        unsafe {
            qemu_log(
                c"%s: failed to map MMIO memory for element %d\n".as_ptr(),
                caller,
                entry as c_int,
            );
        }
    }
}
