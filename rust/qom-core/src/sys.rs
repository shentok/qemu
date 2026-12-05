// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The C types the core shares with C code, and the few C services it
//! uses: glib allocation, `Error` and string visitors.

use std::{
    ffi::{c_char, c_void, CStr, CString},
    ptr,
    sync::atomic::AtomicU32,
};

pub use qom_sys::{
    InterfaceClass, InterfaceInfo, Object, ObjectClass, ObjectProperty, ObjectPropertyAccessor,
    ObjectPropertyLinkFlags, ObjectPropertyRelease, QAPITypeInfo, TypeImpl, TypeInfo,
    OBJ_PROP_LINK_CLASS, OBJ_PROP_LINK_DIRECT, OBJ_PROP_LINK_STRONG,
};
pub use util_sys::{Error, QDict, QObject, Visitor};
pub use {glib_sys, qom_sys, util_sys};

extern "C" {
    pub static str_type_info: QAPITypeInfo;
}

pub type InstanceFn = unsafe extern "C" fn(obj: *mut Object);
pub type ClassInitFn = unsafe extern "C" fn(klass: *mut ObjectClass, data: *const c_void);
pub type LinkCheckFn = unsafe extern "C" fn(
    obj: *const Object,
    name: *const c_char,
    val: *mut Object,
    errp: *mut *mut Error,
);

/// The reference count of `obj`, which is shared with C code that uses
/// `object_ref()` and `object_unref()`.
///
/// # Safety
///
/// `obj` must point to an initialized object.
pub unsafe fn refcount<'a>(obj: *const Object) -> &'a AtomicU32 {
    // SAFETY: AtomicU32 has the layout of u32, and every access to the
    // field goes through atomics.
    unsafe { AtomicU32::from_ptr(ptr::addr_of!((*obj).ref_).cast_mut()) }
}

/// A copy of `s` allocated with `g_malloc`, for fields that C code may free.
pub fn g_strdup(s: &CStr) -> *mut c_char {
    // SAFETY: s is a valid C string
    unsafe { glib_sys::g_strdup(s.as_ptr()) }
}

/// Like `g_strdup` for a possibly NULL C string.
///
/// # Safety
///
/// `s` must be NULL or a valid C string.
pub unsafe fn g_strdup_ptr(s: *const c_char) -> *mut c_char {
    unsafe { glib_sys::g_strdup(s) }
}

/// # Safety
///
/// `p` must be NULL or allocated with glib.
pub unsafe fn g_free(p: *mut c_void) {
    unsafe { glib_sys::g_free(p) }
}

/// The C string at `p`.
///
/// # Safety
///
/// `p` must be a valid C string that outlives `'a`.
pub unsafe fn cstr<'a>(p: *const c_char) -> &'a CStr {
    unsafe { CStr::from_ptr(p) }
}

fn to_cstring(msg: &str) -> CString {
    CString::new(msg.replace('\0', "")).unwrap()
}

/// Set `*errp` to an error with message `msg`, as `error_setg` does.
///
/// # Safety
///
/// `errp` must be valid for `error_setg`.
pub unsafe fn error_setg(errp: *mut *mut Error, msg: &str) {
    let msg = to_cstring(msg);
    unsafe {
        util_sys::error_setg_internal(
            errp,
            c"qom-core".as_ptr(),
            0,
            c"qom-core".as_ptr(),
            c"%s".as_ptr(),
            msg.as_ptr(),
        );
    }
}

/// Like [`error_setg`], with class `ERROR_CLASS_DEVICE_NOT_FOUND`.
///
/// # Safety
///
/// `errp` must be valid for `error_set`.
pub unsafe fn error_set_device_not_found(errp: *mut *mut Error, msg: &str) {
    let msg = to_cstring(msg);
    unsafe {
        util_sys::error_set_internal(
            errp,
            c"qom-core".as_ptr(),
            0,
            c"qom-core".as_ptr(),
            util_sys::ERROR_CLASS_DEVICE_NOT_FOUND,
            c"%s".as_ptr(),
            msg.as_ptr(),
        );
    }
}

/// Report `msg` and abort, for broken invariants that C code reports the
/// same way.
pub fn fatal(msg: &str) -> ! {
    eprintln!("{msg}");
    std::process::abort();
}

/// Drop a reference to a `QObject`, as `qobject_unref` does.
///
/// # Safety
///
/// `obj` must be NULL or a valid `QObject` that the caller owns a
/// reference to.
pub unsafe fn qobject_unref(obj: *mut QObject) {
    if obj.is_null() {
        return;
    }
    // SAFETY: refcnt is only accessed atomically
    let refcnt = unsafe {
        &*(ptr::addr_of_mut!((*obj).base.refcnt).cast::<std::sync::atomic::AtomicUsize>())
    };
    let old = refcnt.fetch_sub(1, std::sync::atomic::Ordering::AcqRel);
    assert!(old != 0);
    if old == 1 {
        unsafe {
            util_sys::qobject_destroy(obj);
        }
    }
}

/// Visit `s` as a string, like `visit_type_str` with an output visitor.
///
/// # Safety
///
/// `v`, `name` and `errp` must be valid for `visit_type_str`.
pub unsafe fn visit_out_str(
    v: *mut Visitor,
    name: *const c_char,
    s: &CStr,
    errp: *mut *mut Error,
) -> bool {
    let mut p = g_strdup(s);
    let ok = unsafe { util_sys::visit_type_str(v, name, &mut p, errp) };
    unsafe {
        g_free(p.cast());
    }
    ok
}

/// Visit a string with an input visitor; the result is owned by Rust.
///
/// # Safety
///
/// `v`, `name` and `errp` must be valid for `visit_type_str`.
pub unsafe fn visit_in_str(
    v: *mut Visitor,
    name: *const c_char,
    errp: *mut *mut Error,
) -> Option<CString> {
    let mut p: *mut c_char = ptr::null_mut();
    if !unsafe { util_sys::visit_type_str(v, name, &mut p, errp) } {
        return None;
    }
    let s = unsafe { cstr(p) }.to_owned();
    unsafe {
        g_free(p.cast());
    }
    Some(s)
}

pub type InstanceAllocFn = unsafe extern "C" fn() -> *mut c_void;
pub type InstanceFreeFn = unsafe extern "C" fn(obj: *mut c_void);
