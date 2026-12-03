// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Bindings for the string helpers of `qemu/cutils.h`.

use std::ffi::CStr;

use crate::bindings;

/// A size in human-readable form, such as "4 KiB", as `size_to_str()`.
pub fn size_to_str(size: u64) -> String {
    // SAFETY: size_to_str() returns a newly allocated C string.
    unsafe {
        let s = bindings::size_to_str(size);
        let ret = CStr::from_ptr(s).to_string_lossy().into_owned();
        glib_sys::g_free(s.cast());
        ret
    }
}

#[cfg(test)]
mod tests {
    use super::size_to_str;

    #[test]
    fn test_size_to_str() {
        assert_eq!(size_to_str(512), "512 B");
        assert_eq!(size_to_str(4 << 20), "4 MiB");
    }
}
