// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Dynamic casts between types, with the semantics of the C API: a cast
//! of a class to an interface returns the class of the interface for that
//! type, and fails if more than one matches.

use std::{
    ffi::{c_char, CStr},
    ptr,
    sync::atomic::{AtomicPtr, Ordering},
};

use crate::{
    sys::{cstr, fatal, Object, ObjectClass},
    types::{lookup, type_of, TYPE_INTERFACE},
};

/// `class` cast to the type named `typename`, or NULL.
///
/// # Safety
///
/// `class` must be NULL or a class created by this crate; `typename` a
/// valid C string.
pub unsafe fn class_dynamic_cast(
    class: *mut ObjectClass,
    typename: *const c_char,
) -> *mut ObjectClass {
    if class.is_null() {
        return ptr::null_mut();
    }
    // SAFETY: as per the contract
    let ty = unsafe { type_of(class) };
    // The fast path for casts to the type of the object itself.
    if ty.name().as_ptr() == typename {
        return class;
    }
    // SAFETY: as per the contract
    let Some(target) = lookup(unsafe { cstr(typename) }) else {
        return ptr::null_mut();
    };

    let interfaces = ty.interfaces();
    let interface = lookup(TYPE_INTERFACE).unwrap();
    if !interfaces.is_empty() && target.is_a(interface) {
        let mut found = interfaces
            .iter()
            // SAFETY: interface classes are created by this crate
            .filter(|&&c| unsafe { type_of(c) }.is_a(target));
        match (found.next(), found.next()) {
            (Some(&c), None) => c,
            // Ambiguous, or not implemented
            _ => ptr::null_mut(),
        }
    } else if ty.is_a(target) {
        class
    } else {
        ptr::null_mut()
    }
}

/// `obj` if it is an instance of `typename`, else NULL.
///
/// # Safety
///
/// `obj` must be NULL or a valid object; `typename` a valid C string.
pub unsafe fn object_dynamic_cast(obj: *mut Object, typename: *const c_char) -> *mut Object {
    if !obj.is_null() && !unsafe { class_dynamic_cast((*obj).class, typename) }.is_null() {
        obj
    } else {
        ptr::null_mut()
    }
}

/// The cast caches of a class remember the last few type names that
/// casts succeeded for, by address.
///
/// # Safety
///
/// `cache` must be one of the caches of a valid class.
unsafe fn cache_lookup(cache: *mut [*const c_char; 4], typename: *const c_char) -> bool {
    // SAFETY: the caches are only accessed atomically
    let cache = unsafe { &*cache.cast::<[AtomicPtr<c_char>; 4]>() };
    cache
        .iter()
        .any(|e| e.load(Ordering::Relaxed).cast_const() == typename)
}

unsafe fn cache_insert(cache: *mut [*const c_char; 4], typename: *const c_char) {
    // SAFETY: the caches are only accessed atomically
    let cache = unsafe { &*cache.cast::<[AtomicPtr<c_char>; 4]>() };
    for i in 1..cache.len() {
        cache[i - 1].store(cache[i].load(Ordering::Relaxed), Ordering::Relaxed);
    }
    cache[cache.len() - 1].store(typename.cast_mut(), Ordering::Relaxed);
}

fn cast_failed(
    file: *const c_char,
    line: i32,
    func: *const c_char,
    p: *const (),
    typename: *const c_char,
) -> ! {
    let s = |str: *const c_char| {
        if str.is_null() {
            "(null)".into()
        } else {
            // SAFETY: valid C strings from the caller
            unsafe { CStr::from_ptr(str) }.to_string_lossy()
        }
    };
    fatal(&format!(
        "{}:{line}:{}: Object {p:p} is not an instance of type {}",
        s(file),
        s(func),
        s(typename)
    ))
}

/// `obj`, aborting if it is not an instance of `typename`.
///
/// # Safety
///
/// `obj` must be NULL or a valid object; the strings valid or NULL, except
/// `typename`.
pub unsafe fn object_dynamic_cast_assert(
    obj: *mut Object,
    typename: *const c_char,
    file: *const c_char,
    line: i32,
    func: *const c_char,
) -> *mut Object {
    if obj.is_null() {
        return obj;
    }
    // SAFETY: obj is valid
    let cache = unsafe { ptr::addr_of_mut!((*(*obj).class).object_cast_cache) };
    if unsafe { cache_lookup(cache, typename) } {
        return obj;
    }
    if unsafe { object_dynamic_cast(obj, typename) }.is_null() {
        cast_failed(file, line, func, obj.cast(), typename);
    }
    unsafe {
        cache_insert(cache, typename);
    }
    obj
}

/// `class` cast to `typename`, aborting if it is not an instance.
///
/// # Safety
///
/// As for [`object_dynamic_cast_assert`].
pub unsafe fn class_dynamic_cast_assert(
    class: *mut ObjectClass,
    typename: *const c_char,
    file: *const c_char,
    line: i32,
    func: *const c_char,
) -> *mut ObjectClass {
    if class.is_null() {
        return class;
    }
    // SAFETY: class is valid
    let cache = unsafe { ptr::addr_of_mut!((*class).class_cast_cache) };
    if unsafe { cache_lookup(cache, typename) } {
        return class;
    }
    let ret = unsafe { class_dynamic_cast(class, typename) };
    if ret.is_null() {
        cast_failed(file, line, func, class.cast(), typename);
    }
    if ret == class {
        unsafe {
            cache_insert(cache, typename);
        }
    }
    ret
}
