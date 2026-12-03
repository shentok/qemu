// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Bindings for the guest-visible random number generator.

use crate::bindings;

/// Fill `buf` with random bytes for the guest, as
/// `qemu_guest_getrandom_nofail()`.  Deterministic with `-seed`.
pub fn fill(buf: &mut [u8]) {
    // SAFETY: buf is valid for buf.len() bytes.
    unsafe { bindings::qemu_guest_getrandom_nofail(buf.as_mut_ptr().cast(), buf.len()) }
}
