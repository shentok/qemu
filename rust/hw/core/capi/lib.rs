// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The C API of hw/core/bus.c and hw/core/qdev.c, implemented in Rust.
//!
//! The functions mirror the C code they replace, on the C structures,
//! whose layout C code relies on.  QOM is used through its C API, which
//! the Rust core in rust/qom-core provides.

#![allow(clippy::missing_safety_doc)]

mod bus;
mod qdev;

use std::{
    ffi::{c_char, CStr},
    sync::atomic::{AtomicPtr, Ordering},
};

extern "C" {
    fn rcu_read_lock_outlined();
    fn rcu_read_unlock_outlined();
}

/// An RCU read-side critical section, like `WITH_RCU_READ_LOCK_GUARD`.
struct RcuReadGuard;

impl RcuReadGuard {
    fn new() -> Self {
        // SAFETY: matched by the unlock in drop
        unsafe {
            rcu_read_lock_outlined();
        }
        RcuReadGuard
    }
}

impl Drop for RcuReadGuard {
    fn drop(&mut self) {
        // SAFETY: matches the lock in new
        unsafe {
            rcu_read_unlock_outlined();
        }
    }
}

/// Read a pointer that RCU writers update, like `qatomic_rcu_read`.
///
/// # Safety
///
/// `p` must be valid for reads and suitably aligned.
unsafe fn rcu_read<T>(p: *mut *mut T) -> *mut T {
    // SAFETY: as per the contract
    unsafe { AtomicPtr::from_ptr(p) }.load(Ordering::Acquire)
}

/// Update a pointer that RCU readers follow, like `qatomic_rcu_set`.
///
/// # Safety
///
/// `p` must be valid for writes and suitably aligned.
unsafe fn rcu_set<T>(p: *mut *mut T, v: *mut T) {
    // SAFETY: as per the contract
    unsafe { AtomicPtr::from_ptr(p) }.store(v, Ordering::Release);
}

/// `error_setg(errp, "%s", msg)`
///
/// # Safety
///
/// `errp` must be valid for `error_setg`.
unsafe fn error_setg(errp: *mut *mut util_sys::Error, msg: &str) {
    let msg = std::ffi::CString::new(msg).unwrap();
    // SAFETY: as per the contract
    unsafe {
        util_sys::error_setg_internal(
            errp,
            c"hw/core/capi".as_ptr(),
            0,
            c"".as_ptr(),
            c"%s".as_ptr(),
            msg.as_ptr(),
        );
    }
}

/// A copy of `s` allocated with `g_malloc`.
fn g_strdup(s: &CStr) -> *mut c_char {
    // SAFETY: s is a valid C string
    unsafe { glib_sys::g_strdup(s.as_ptr()) }
}

/// `module_init` for the types defined here.
unsafe extern "C" fn register_types() {
    bus::register_types();
    qdev::register_types();
}

#[used]
#[link_section = ".init_array"]
static REGISTER_TYPES: unsafe extern "C" fn() = {
    unsafe extern "C" fn ctor() {
        // SAFETY: called once, at startup
        unsafe {
            util_sys::register_module_init(
                Some(register_types),
                util_sys::module_init_type::MODULE_INIT_QOM,
            );
        }
    }
    ctor
};
