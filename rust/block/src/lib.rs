// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Bindings for the block layer, as seen from device models.

use std::{
    ffi::c_void,
    marker::PhantomData,
    ptr::{self, NonNull},
};

pub use block_sys as bindings;
use block_sys::BlockBackend;
use common::callbacks::FnCall;
use util::{Error, Result};

/// The block backend of a device, the target of a `drive` property.
/// Without a backend it is empty, as is a `NULL` `BlockBackend *`.
#[repr(transparent)]
#[derive(Debug)]
pub struct BlockBackendRef(Option<NonNull<BlockBackend>>);

// SAFETY: qdev sets the property before realize; the backend is only used
// with the BQL held.
unsafe impl Send for BlockBackendRef {}
unsafe impl Sync for BlockBackendRef {}

impl BlockBackendRef {
    #[inline]
    fn get(&self) -> Option<*mut BlockBackend> {
        self.0.map(NonNull::as_ptr)
    }

    /// The raw `BlockBackend *`, or `NULL` without a backend.
    pub fn as_ptr(&self) -> *mut BlockBackend {
        self.get().unwrap_or(ptr::null_mut())
    }

    pub fn is_attached(&self) -> bool {
        self.0.is_some()
    }

    /// Whether a medium is inserted; false without a backend.
    pub fn is_inserted(&self) -> bool {
        // SAFETY: the backend stays valid while the property is set.
        self.get()
            .is_some_and(|blk| unsafe { bindings::blk_is_inserted(blk) })
    }

    /// Whether the backend can be written; true without a backend.
    pub fn is_writable(&self) -> bool {
        // SAFETY: as above.
        self.get()
            .is_none_or(|blk| unsafe { bindings::blk_is_writable(blk) })
    }

    /// Whether write permission could be taken; true without a backend.
    pub fn supports_write_perm(&self) -> bool {
        // SAFETY: as above.
        self.get()
            .is_none_or(|blk| unsafe { bindings::blk_supports_write_perm(blk) })
    }

    /// The length of the medium in bytes, or `None` on error or without a
    /// backend.
    pub fn length(&self) -> Option<i64> {
        // SAFETY: as above.
        let len = unsafe { bindings::blk_getlength(self.get()?) };
        (len >= 0).then_some(len)
    }

    /// The number of 512-byte sectors; 0 without a backend or medium.
    pub fn sectors(&self) -> u64 {
        let Some(blk) = self.get() else { return 0 };
        let mut sect = 0u64;
        // SAFETY: as above; sect is a valid out pointer.
        unsafe { bindings::blk_get_geometry(blk, &mut sect) };
        sect
    }

    /// Read `buf.len()` bytes at `offset`.
    pub fn pread(&self, offset: u64, buf: &mut [u8]) -> std::result::Result<(), ()> {
        let blk = self.get().ok_or(())?;
        // SAFETY: as above; buf is valid for buf.len() bytes.
        let ret = unsafe {
            bindings::blk_pread(
                blk,
                offset as i64,
                buf.len() as i64,
                buf.as_mut_ptr().cast(),
                0,
            )
        };
        if ret < 0 {
            Err(())
        } else {
            Ok(())
        }
    }

    /// Write `buf` at `offset`.
    pub fn pwrite(&self, offset: u64, buf: &[u8]) -> std::result::Result<(), ()> {
        let blk = self.get().ok_or(())?;
        // SAFETY: as above; buf is valid for buf.len() bytes.
        let ret = unsafe {
            bindings::blk_pwrite(blk, offset as i64, buf.len() as i64, buf.as_ptr().cast(), 0)
        };
        if ret < 0 {
            Err(())
        } else {
            Ok(())
        }
    }

    /// Request the `perm` permissions, sharing `shared_perm` with other
    /// users.  Does nothing without a backend.
    pub fn set_perm(&self, perm: u64, shared_perm: u64) -> Result<()> {
        let Some(blk) = self.get() else { return Ok(()) };
        // SAFETY: as above; blk_set_perm sets errp on failure.
        unsafe {
            Error::with_errp(|errp| bindings::blk_set_perm(blk, perm, shared_perm, errp))?;
        }
        Ok(())
    }

    /// Call `F` with `dev` and whether a medium was loaded whenever the
    /// medium changes.  Does nothing without a backend.
    ///
    /// # Safety
    ///
    /// `dev` must be the device the backend is attached to, so that the
    /// registration is dropped (when qdev releases the `drive` property)
    /// before `dev` goes away.
    pub unsafe fn set_change_media_cb<T: Sync, F: for<'a> FnCall<(&'a T, bool)>>(
        &self,
        dev: &T,
        _f: F,
    ) {
        const { assert!(F::IS_SOME) };
        let Some(blk) = self.get() else { return };

        unsafe extern "C" fn trampoline<T, F: for<'a> FnCall<(&'a T, bool)>>(
            opaque: *mut c_void,
            load: bool,
            _errp: *mut *mut util::bindings::Error,
        ) {
            // SAFETY: the opaque was registered as a reference to `T`.
            F::call((unsafe { &*opaque.cast::<T>() }, load));
        }
        struct Ops<T, F>(PhantomData<(T, F)>);
        impl<T, F: for<'a> FnCall<(&'a T, bool)>> Ops<T, F> {
            const OPS: &'static bindings::BlockDevOps = &bindings::BlockDevOps {
                change_media_cb: Some(trampoline::<T, F>),
                // SAFETY: all-zero is valid for a struct of optional
                // callbacks.
                ..unsafe { std::mem::zeroed() }
            };
        }
        // SAFETY: the backend is valid; the caller guarantees that `dev`
        // outlives the registration.
        unsafe {
            bindings::blk_set_dev_ops(blk, Ops::<T, F>::OPS, ptr::from_ref(dev).cast_mut().cast());
        }
    }
}
