// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Safe wrappers for the C APIs used by the card models.

use std::ptr::{self, NonNull};

use hwcore::{bindings as hw, prelude::*};
use util::Error;

use crate::bindings;

// --------------------------------------------------------------------------
// HMAC-SHA256
// --------------------------------------------------------------------------

/// Run a C function taking an `Error **`, reporting a failure.
///
/// # Safety
///
/// `f` must leave its argument NULL or set it to a valid error.
unsafe fn report_err<T>(f: impl FnOnce(&mut *mut util::bindings::Error) -> T) -> Option<T> {
    match unsafe { Error::with_errp(f) } {
        Ok(v) => Some(v),
        Err(e) => {
            eprintln!("qemu: {e}");
            None
        }
    }
}

/// An HMAC-SHA256 computation, freed on drop.
pub struct Hmac(NonNull<bindings::QCryptoHmac>);

impl Drop for Hmac {
    fn drop(&mut self) {
        // SAFETY: allocated by qcrypto_hmac_new.
        unsafe { bindings::qcrypto_hmac_free(self.0.as_ptr()) }
    }
}

impl Hmac {
    pub const LEN: usize = 32;

    pub fn sha256_supported() -> bool {
        // SAFETY: plain query of the crypto backend.
        unsafe { bindings::qcrypto_hmac_supports(bindings::QCRYPTO_HASH_ALGO_SHA256) }
    }

    /// Start a computation with `key`; reports and returns `None` on error.
    pub fn sha256(key: &[u8]) -> Option<Self> {
        // SAFETY: key is valid for key.len() bytes.
        let h = unsafe {
            report_err(|errp| {
                bindings::qcrypto_hmac_new(
                    bindings::QCRYPTO_HASH_ALGO_SHA256,
                    key.as_ptr(),
                    key.len(),
                    errp,
                )
            })
        }?;
        NonNull::new(h).map(Self)
    }

    pub fn update(&mut self, data: &[u8]) -> std::result::Result<(), ()> {
        // SAFETY: a NULL result pointer and length only update the state.
        let ret = unsafe {
            report_err(|errp| {
                bindings::qcrypto_hmac_bytes(
                    self.0.as_ptr(),
                    data.as_ptr().cast(),
                    data.len(),
                    ptr::null_mut(),
                    ptr::null_mut(),
                    errp,
                )
            })
        };
        match ret {
            Some(r) if r >= 0 => Ok(()),
            _ => Err(()),
        }
    }

    /// Add `data` and return the MAC.
    pub fn finalize(self, data: &[u8]) -> Option<[u8; Self::LEN]> {
        let mut mac = [0u8; Self::LEN];
        let mut mac_ptr = mac.as_mut_ptr();
        let mut mac_len = mac.len();
        // SAFETY: mac is preallocated with the SHA256 digest size.
        let ret = unsafe {
            report_err(|errp| {
                bindings::qcrypto_hmac_bytes(
                    self.0.as_ptr(),
                    data.as_ptr().cast(),
                    data.len(),
                    &mut mac_ptr,
                    &mut mac_len,
                    errp,
                )
            })
        }?;
        if ret < 0 {
            return None;
        }
        assert_eq!(mac_len, Self::LEN);
        Some(mac)
    }
}

// --------------------------------------------------------------------------
// SD bus
// --------------------------------------------------------------------------

/// The bus a realized card sits on.
pub struct SdBus(NonNull<hw::BusState>);

impl SdBus {
    /// # Panics
    ///
    /// If `dev` is not on a bus.
    pub fn of(dev: &DeviceState) -> Self {
        Self(dev.parent_bus().expect("card without a bus"))
    }

    // The SD bus functions check the bus type of their argument.
    pub fn set_inserted(&self, inserted: bool) {
        // SAFETY: a valid bus.
        unsafe { bindings::sdbus_set_inserted(self.0.as_ptr().cast(), inserted) }
    }

    pub fn set_readonly(&self, readonly: bool) {
        // SAFETY: a valid bus.
        unsafe { bindings::sdbus_set_readonly(self.0.as_ptr().cast(), readonly) }
    }
}
