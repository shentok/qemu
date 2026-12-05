// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The composition tree: the root object, canonical paths and path
//! resolution.

use std::{
    ffi::{c_char, CStr, CString},
    ptr,
    sync::Mutex,
};

use crate::{
    cast::object_dynamic_cast,
    object::{object_new, object_unref},
    property::{
        canonical_path_component, child_properties, object_property_find,
        object_property_try_add_child,
    },
    sys::{error_set_device_not_found, error_setg, Error, Object},
    types::TYPE_OBJECT,
};

pub use crate::types::TYPE_CONTAINER;

/// The containers that exist from the start.  "machine" and its
/// containers are created with the machine.
const ROOT_CONTAINERS: [&CStr; 4] = [c"audiodevs", c"chardevs", c"objects", c"backend"];

/// A root object owned by Rust.  Dropping it drops the last reference.
struct Root(*mut Object);

// SAFETY: QOM objects are protected by the BQL and reference counting, so
// the pointer may be moved between threads.
unsafe impl Send for Root {}

impl Drop for Root {
    fn drop(&mut self) {
        // SAFETY: the root is a valid object owned by this wrapper
        unsafe {
            object_unref(self.0);
        }
    }
}

static ROOT: Mutex<Option<Root>> = Mutex::new(None);
static INTERNAL_ROOT: Mutex<Option<Root>> = Mutex::new(None);

/// Add a new container named `name` to `obj`.
///
/// # Safety
///
/// `obj` must be a valid object.
pub unsafe fn add_new_container(obj: *mut Object, name: &CStr) -> *mut Object {
    let child = object_new(TYPE_CONTAINER);
    unsafe {
        object_property_try_add_child(obj, name, child, &raw mut util_sys::error_abort);
        object_unref(child);
    }
    child
}

/// The root of the composition tree, created on first use.  Like the C
/// version, it must first be used under the BQL.
pub fn object_get_root() -> *mut Object {
    let mut slot = ROOT.lock().unwrap();
    if let Some(root) = slot.as_ref() {
        return root.0;
    }
    let obj = object_new(TYPE_CONTAINER);
    for name in ROOT_CONTAINERS {
        // SAFETY: obj is valid
        unsafe {
            add_new_container(obj, name);
        }
    }
    *slot = Some(Root(obj));
    obj
}

/// The root of objects that are not part of the composition tree.
pub fn object_get_internal_root() -> *mut Object {
    let mut slot = INTERNAL_ROOT.lock().unwrap();
    if let Some(root) = slot.as_ref() {
        return root.0;
    }
    let obj = object_new(TYPE_CONTAINER);
    *slot = Some(Root(obj));
    obj
}

/// Release the root objects, if they were created.
///
/// This is called during shutdown, after the machine has been destroyed.
pub fn destroy_roots() {
    let root = ROOT.lock().unwrap().take();
    let internal_root = INTERNAL_ROOT.lock().unwrap().take();
    // Drop outside the locks: finalizing the root releases its children,
    // whose finalizers could otherwise deadlock on the root lock.
    drop(root);
    drop(internal_root);
}

/// The path of `obj` from the root, or `None` if it is not attached to
/// the root.
///
/// # Safety
///
/// `obj` must be a valid object.
pub unsafe fn canonical_path(mut obj: *const Object) -> Option<CString> {
    let root = object_get_root();
    if obj == root.cast_const() {
        return Some(c"/".to_owned());
    }
    let mut components = Vec::new();
    while obj != root.cast_const() {
        let component = unsafe { canonical_path_component(obj) }?;
        components.push(component.to_bytes().to_vec());
        obj = unsafe { (*obj).parent };
    }
    let mut path = Vec::new();
    for c in components.iter().rev() {
        path.push(b'/');
        path.extend_from_slice(c);
    }
    Some(CString::new(path).unwrap())
}

/// The object that property `part` of `parent` resolves to.
///
/// # Safety
///
/// `parent` must be a valid object.
pub unsafe fn resolve_path_component(parent: *mut Object, part: &CStr) -> *mut Object {
    let prop = unsafe { object_property_find(parent, part) };
    if prop.is_null() {
        return ptr::null_mut();
    }
    match unsafe { (*prop).resolve } {
        Some(resolve) => unsafe { resolve(parent, (*prop).opaque, part.as_ptr()) },
        None => ptr::null_mut(),
    }
}

/// # Safety
///
/// `parent` must be a valid object.
unsafe fn resolve_abs_path(parent: *mut Object, parts: &[CString], typename: &CStr) -> *mut Object {
    match parts.split_first() {
        None => unsafe { object_dynamic_cast(parent, typename.as_ptr()) },
        Some((first, rest)) if first.is_empty() => unsafe {
            resolve_abs_path(parent, rest, typename)
        },
        Some((first, rest)) => {
            let child = unsafe { resolve_path_component(parent, first) };
            if child.is_null() {
                ptr::null_mut()
            } else {
                unsafe { resolve_abs_path(child, rest, typename) }
            }
        }
    }
}

/// # Safety
///
/// `parent` must be a valid object.
unsafe fn resolve_partial_path(
    parent: *mut Object,
    parts: &[CString],
    typename: &CStr,
    ambiguous: &mut bool,
) -> *mut Object {
    let mut obj = unsafe { resolve_abs_path(parent, parts, typename) };
    for prop in unsafe { child_properties(parent) } {
        let found =
            unsafe { resolve_partial_path((*prop).opaque.cast(), parts, typename, ambiguous) };
        if !found.is_null() {
            if !obj.is_null() {
                *ambiguous = true;
                return ptr::null_mut();
            }
            obj = found;
        }
        if *ambiguous {
            return ptr::null_mut();
        }
    }
    obj
}

fn split(path: &CStr) -> Vec<CString> {
    path.to_bytes()
        .split(|&c| c == b'/')
        .map(|s| CString::new(s).unwrap())
        .collect()
}

/// Resolve `path`: absolute if it starts with '/', else a partial path
/// that must match exactly one object of type `typename` in the tree.
pub fn resolve_path_type(
    path: &CStr,
    typename: &CStr,
    ambiguous: Option<&mut bool>,
) -> *mut Object {
    let parts = split(path);
    let root = object_get_root();
    if parts.len() > 1 && parts[0].is_empty() {
        if let Some(a) = ambiguous {
            *a = false;
        }
        // SAFETY: root is valid
        unsafe { resolve_abs_path(root, &parts[1..], typename) }
    } else {
        let mut ambig = false;
        // An empty path matches any object of the type.
        let parts: &[CString] = if path.is_empty() { &[] } else { &parts };
        // SAFETY: root is valid
        let obj = unsafe { resolve_partial_path(root, parts, typename, &mut ambig) };
        if let Some(a) = ambiguous {
            *a = ambig;
        }
        obj
    }
}

/// Resolve `path` relative to `parent`, or to the root if absolute.
///
/// # Safety
///
/// `parent` must be a valid object.
pub unsafe fn resolve_path_at(parent: *mut Object, path: &CStr) -> *mut Object {
    let parts = split(path);
    if path.to_bytes().first() == Some(&b'/') {
        unsafe { resolve_abs_path(object_get_root(), &parts[1..], TYPE_OBJECT) }
    } else {
        unsafe { resolve_abs_path(parent, &parts, TYPE_OBJECT) }
    }
}

/// Resolve `path` to an object of type `target_type`, for link property
/// `name`; the error tells why it failed.
///
/// # Safety
///
/// `errp` must be valid for `error_setg`.
pub unsafe fn resolve_and_typecheck(
    path: &CStr,
    name: &CStr,
    target_type: &CStr,
    errp: *mut *mut Error,
) -> *mut Object {
    let mut ambiguous = false;
    let target = resolve_path_type(path, target_type, Some(&mut ambiguous));
    if ambiguous {
        unsafe {
            error_setg(
                errp,
                &format!(
                    "Path '{}' does not uniquely identify an object",
                    path.to_string_lossy()
                ),
            );
        }
        return ptr::null_mut();
    }
    if target.is_null() {
        let any = resolve_path_type(path, TYPE_OBJECT, Some(&mut ambiguous));
        if !any.is_null() || ambiguous {
            unsafe {
                error_setg(
                    errp,
                    &format!(
                        "Invalid parameter type for '{}', expected: {}",
                        name.to_string_lossy(),
                        target_type.to_string_lossy()
                    ),
                );
            }
        } else {
            unsafe {
                error_set_device_not_found(
                    errp,
                    &format!("Device '{}' not found", path.to_string_lossy()),
                );
            }
        }
        return ptr::null_mut();
    }
    target
}

/// Helper for C strings that may be NULL.
///
/// # Safety
///
/// `p` must be NULL or a valid C string.
pub unsafe fn opt_cstr<'a>(p: *const c_char) -> Option<&'a CStr> {
    (!p.is_null()).then(|| unsafe { CStr::from_ptr(p) })
}
