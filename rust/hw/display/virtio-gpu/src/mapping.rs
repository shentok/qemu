// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Mapping of virtio-gpu guest memory entries.
//!
//! The resulting `iovec` and address arrays are allocated with GLib, not
//! with Rust's allocator: virgl takes ownership of the `iovec` array and
//! migration code allocates compatible arrays with `g_try_new()`.

use std::{
    ffi::{c_char, c_int, c_uint},
    mem, ptr,
};

use glib_sys::{g_free, g_try_malloc, g_try_realloc_n};
use libc::iovec;

use crate::sys::{
    address_space_map, address_space_unmap, log_map_failed, log_short_read, log_too_many_entries,
    memtxattrs_unspecified, read_entries, AddressSpace,
};

/// Maximum number of entries in a `RESOURCE_CREATE_BLOB` command.
const MAX_ENTRIES: u32 = 16384;
/// The arrays grow in steps of this many entries.
const GROW: u32 = 16;

#[repr(C)]
#[derive(Clone, Copy)]
struct MemEntry {
    addr: u64,
    length: u32,
    padding: u32,
}

/// Unmap the first `count` entries and free the array.
pub unsafe fn cleanup_iov(dma_as: *mut AddressSpace, iov: *mut iovec, count: u32) {
    if !iov.is_null() {
        for i in 0..count as usize {
            let entry = unsafe { *iov.add(i) };
            unsafe {
                address_space_unmap(
                    dma_as,
                    entry.iov_base,
                    entry.iov_len as u64,
                    false,
                    entry.iov_len as u64,
                );
            }
        }
    }
    unsafe { g_free(iov.cast()) };
}

/// Release a resource's mapping: unmap and free the `iovec` array and free
/// the guest address array.
///
/// Both arrays are GLib-allocated and either may be NULL.
pub unsafe fn cleanup_mapping(
    dma_as: *mut AddressSpace,
    iov: *mut iovec,
    count: u32,
    addrs: *mut u64,
) {
    unsafe { cleanup_iov(dma_as, iov, count) };
    unsafe { g_free(addrs.cast()) };
}

/// Re-map a resource's stored guest addresses after migration.
///
/// `iov[..*count]` already holds the lengths to map; `addrs[..*count]` holds
/// the matching guest addresses.  On success every entry is mapped and the
/// function returns `true`.
///
/// On failure the partially mapped entry is unmapped, `*count` is set to the
/// number of successfully mapped entries (so the caller's cleanup only
/// touches those), and the function returns `false`.
///
/// # Safety
///
/// `dma_as` must be a valid `AddressSpace`; `addrs` and `iov` must point to
/// at least `*count` valid entries; `count` must be a valid pointer.
pub unsafe fn restore_mapping(
    dma_as: *mut AddressSpace,
    addrs: *const u64,
    iov: *mut iovec,
    count: *mut u32,
) -> bool {
    let n = unsafe { *count };
    for i in 0..n as usize {
        let entry = unsafe { &mut *iov.add(i) };
        let mut len = entry.iov_len as u64;
        let map = unsafe {
            address_space_map(
                dma_as,
                *addrs.add(i),
                &mut len,
                false,
                memtxattrs_unspecified(),
            )
        };
        entry.iov_base = map;
        if map.is_null() || len != entry.iov_len as u64 {
            if !map.is_null() {
                unsafe { address_space_unmap(dma_as, map, len, false, 0) };
            }
            unsafe { *count = i as u32 };
            return false;
        }
    }
    true
}

unsafe fn cleanup_partial(
    dma_as: *mut AddressSpace,
    iov: *mut *mut iovec,
    count: u32,
    addr: *mut *mut u64,
    ents: *mut MemEntry,
) {
    unsafe {
        cleanup_iov(dma_as, *iov, count);
        *iov = ptr::null_mut();
    }
    if !addr.is_null() {
        unsafe {
            g_free((*addr).cast());
            *addr = ptr::null_mut();
        }
    }
    unsafe { g_free(ents.cast()) };
}

/// Map the guest memory described by `nr_entries` entries read from the
/// virtqueue at `offset`.
///
/// On success, `*iov` holds `*niov` mapped ranges and, when `addr` is not
/// NULL, `*addr` holds the corresponding guest addresses.  Both arrays are
/// GLib-allocated.  On failure both are set to NULL and everything mapped
/// so far has been unmapped.
///
/// # Safety
///
/// `caller` must be a valid NUL-terminated string; `dma_as` must be a valid
/// `AddressSpace`; `out_sg`/`out_num` must describe the command's
/// virtqueue element; `iov` and `niov` must be valid pointers; `addr` may be
/// NULL or a valid pointer.
pub unsafe fn create_mapping(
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
        if nr_entries > MAX_ENTRIES {
            log_too_many_entries(caller, nr_entries);
            return -1;
        }

        let esize = mem::size_of::<MemEntry>() * nr_entries as usize;
        let ents = g_try_malloc(esize).cast::<MemEntry>();
        if ents.is_null() && esize != 0 {
            return -1;
        }

        let size = read_entries(out_sg, out_num, offset, ents.cast(), esize);
        if size != esize {
            log_short_read(caller, size, esize);
            g_free(ents.cast());
            return -1;
        }

        *iov = ptr::null_mut();
        if !addr.is_null() {
            *addr = ptr::null_mut();
        }

        let mut mapped = 0u32;
        for entry in 0..nr_entries {
            let ent = *ents.add(entry as usize);
            let mut guest_addr = u64::from_le(ent.addr);
            let mut remaining = u32::from_le(ent.length);

            // This is a do-while loop in the original code: a zero length
            // entry still attempts one mapping.
            loop {
                let mut len = u64::from(remaining);
                let map = address_space_map(
                    dma_as,
                    guest_addr,
                    &mut len,
                    false,
                    memtxattrs_unspecified(),
                );
                if map.is_null() {
                    log_map_failed(caller, entry);
                    cleanup_partial(dma_as, iov, mapped, addr, ents);
                    return -1;
                }

                if mapped % GROW == 0 {
                    let new_iov = g_try_realloc_n(
                        (*iov).cast(),
                        (mapped + GROW) as usize,
                        mem::size_of::<iovec>(),
                    )
                    .cast::<iovec>();
                    if new_iov.is_null() {
                        address_space_unmap(dma_as, map, len, false, len);
                        cleanup_partial(dma_as, iov, mapped, addr, ents);
                        return -1;
                    }
                    *iov = new_iov;

                    if !addr.is_null() {
                        let new_addr = g_try_realloc_n(
                            (*addr).cast(),
                            (mapped + GROW) as usize,
                            mem::size_of::<u64>(),
                        )
                        .cast::<u64>();
                        if new_addr.is_null() {
                            address_space_unmap(dma_as, map, len, false, len);
                            cleanup_partial(dma_as, iov, mapped, addr, ents);
                            return -1;
                        }
                        *addr = new_addr;
                    }
                }

                let slot = &mut *(*iov).add(mapped as usize);
                slot.iov_base = map;
                slot.iov_len = len as usize;
                if !addr.is_null() {
                    *(*addr).add(mapped as usize) = guest_addr;
                }

                guest_addr = guest_addr.wrapping_add(len);
                remaining = remaining.wrapping_sub(len as u32);
                mapped += 1;

                if remaining == 0 {
                    break;
                }
            }
        }

        *niov = mapped;
        g_free(ents.cast());
        0
    }
}
