// SPDX-License-Identifier: GPL-2.0-or-later

//! Migration blockers.

use std::ffi::{c_int, CStr};
use std::ptr;

use crate::bindings;
use util::bindings as ubind;

/// A reason for refusing to migrate.
///
/// Migration is blocked until the value is dropped.
pub struct MigrationBlocker {
    err: *mut ubind::Error,
}

// SAFETY: the blocker is only created and dropped while the BQL is held, just
// like the C code that manages the list of blockers.
unsafe impl Send for MigrationBlocker {}

impl MigrationBlocker {
    /// Block migration, reporting `reason` to whoever attempts it.
    ///
    /// Returns `None` if migration is already being set up, in which case
    /// the blocker cannot be registered any more.
    pub fn new(reason: &CStr) -> Option<Self> {
        let mut err = ptr::null_mut();
        unsafe {
            ubind::error_setg_internal(
                &mut err,
                c"rust/migration/src/blocker.rs".as_ptr(),
                0,
                c"MigrationBlocker::new".as_ptr(),
                c"%s".as_ptr(),
                reason.as_ptr(),
            );
        }

        let mut local_err = ptr::null_mut::<ubind::Error>();
        let ret: c_int = unsafe { bindings::migrate_add_blocker(&mut err, &mut local_err) };
        if ret != 0 {
            // migrate_add_blocker() frees the reason and clears it.
            unsafe { ubind::error_free(local_err) };
            return None;
        }

        Some(Self { err })
    }
}

impl Drop for MigrationBlocker {
    fn drop(&mut self) {
        unsafe { bindings::migrate_del_blocker(&mut self.err) };
    }
}
