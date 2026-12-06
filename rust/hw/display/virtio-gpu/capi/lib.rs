// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! C entry points of the virtio-gpu mapping helpers.

use std::ffi::{c_char, c_int, c_uint};

use virtio_gpu::{
    mapping,
    sys::{iovec, AddressSpace},
};

/// Map the guest memory described by a virtqueue command.
///
/// See [`mapping::create_mapping()`] for the contract.
///
/// # Safety
///
/// All pointers must be valid as described for
/// [`mapping::create_mapping()`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn virtio_gpu_mapping_from_virtqueue(
    caller: *const c_char,
    dma_as: *mut AddressSpace,
    out_sg: *const iovec,
    out_num: c_uint,
    offset: usize,
    nr_entries: u32,
    addr: *mut *mut u64,
    iov: *mut *mut iovec,
    niov: *mut u32,
) -> c_int {
    unsafe {
        mapping::create_mapping(
            caller, dma_as, out_sg, out_num, offset, nr_entries, addr, iov, niov,
        )
    }
}

/// Unmap and free a mapping created by
/// [`virtio_gpu_mapping_from_virtqueue()`].
///
/// # Safety
///
/// `dma_as` must be the address space used for the mapping and `iov` must
/// point to an array of `count` mapped entries allocated by the helper.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn virtio_gpu_mapping_iov_cleanup(
    dma_as: *mut AddressSpace,
    iov: *mut iovec,
    count: u32,
) {
    unsafe { mapping::cleanup_iov(dma_as, iov, count) }
}

/// Unmap and free a resource's mapping, including the guest address array.
///
/// See [`mapping::cleanup_mapping()`] for the contract.
///
/// # Safety
///
/// `dma_as` must be the address space used for the mapping, `iov` must point
/// to `count` mapped entries, and `addrs` must be a GLib-allocated array or
/// NULL.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn virtio_gpu_mapping_resource_cleanup(
    dma_as: *mut AddressSpace,
    iov: *mut iovec,
    count: u32,
    addrs: *mut u64,
) {
    unsafe { mapping::cleanup_mapping(dma_as, iov, count, addrs) }
}

/// Re-map a resource's stored guest addresses after migration.
///
/// See [`mapping::restore_mapping()`] for the contract.
///
/// # Safety
///
/// `dma_as` must be a valid address space; `addrs` and `iov` must point to at
/// least `*count` valid entries; `count` must be a valid pointer.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn virtio_gpu_mapping_restore(
    dma_as: *mut AddressSpace,
    addrs: *const u64,
    iov: *mut iovec,
    count: *mut u32,
) -> bool {
    unsafe { mapping::restore_mapping(dma_as, addrs, iov, count) }
}
