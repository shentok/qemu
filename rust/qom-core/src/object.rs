// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Objects: creation, reference counting and finalization.
//!
//! Every object carries its reference count in its header, where C code
//! updates it with `object_ref()` and `object_unref()`.  An object is
//! finalized when the count drops to zero: its properties are released
//! first, which unparents and drops its children, then the
//! `instance_finalize` callbacks run from the type of the object up to
//! the root, and finally the `free` callback releases the memory if the
//! object was allocated by [`object_new`].

use std::{
    alloc::Layout,
    ffi::{c_char, c_void, CStr},
    mem::{align_of, size_of},
    ptr,
    sync::atomic::Ordering,
};

use crate::{
    property::{class_property_init_all, del_all, object_class_property_add, PropertyTable},
    sys::{self, fatal, refcount, str_type_info, Error, Object, ObjectClass, Visitor},
    types::{lookup_or_load, type_of_object, TypeDesc},
};

unsafe extern "C" fn get_type_property(
    obj: *mut Object,
    v: *mut Visitor,
    name: *const c_char,
    _opaque: *mut c_void,
    errp: *mut *mut Error,
) {
    let ty = unsafe { type_of_object(obj) }.name();
    unsafe {
        sys::visit_out_str(v, name, ty, errp);
    }
}

/// The `class_init` of `TYPE_OBJECT`.
pub(crate) unsafe extern "C" fn object_class_init(class: *mut ObjectClass, _data: *const c_void) {
    unsafe {
        object_class_property_add(
            class,
            c"type",
            c"string".as_ptr(),
            &str_type_info,
            Some(get_type_property),
            None,
            None,
            ptr::null_mut(),
        );
    }
}

fn init_chain(obj: *mut Object, ty: &'static TypeDesc) {
    if let Some(parent) = ty.parent() {
        init_chain(obj, parent);
    }
    if let Some(init) = ty.instance_init {
        // SAFETY: C callback on the object being initialized
        unsafe {
            init(obj);
        }
    }
}

fn post_init_chain(obj: *mut Object, ty: &'static TypeDesc) {
    if let Some(parent) = ty.parent() {
        post_init_chain(obj, parent);
    }
    if let Some(post_init) = ty.instance_post_init {
        // SAFETY: as above
        unsafe {
            post_init(obj);
        }
    }
}

/// Initialize the object of type `ty` at `obj`, which holds `size` bytes,
/// with one reference.
///
/// # Safety
///
/// `obj` must be valid for writes of `size` bytes and suitably aligned.
pub unsafe fn object_initialize_with_type(obj: *mut Object, size: usize, ty: &'static TypeDesc) {
    let class = ty.class();
    let instance_size = ty.instance_size();
    assert!(instance_size >= size_of::<Object>());
    assert!(!ty.is_abstract(), "{:?} is abstract", ty.name());
    assert!(size >= instance_size);

    unsafe {
        ptr::write_bytes(obj.cast::<u8>(), 0, instance_size);
        (*obj).class = class;
        refcount(obj).store(1, Ordering::Relaxed);
        class_property_init_all(obj);
        (*obj).properties = PropertyTable::new_raw();
    }
    init_chain(obj, ty);
    post_init_chain(obj, ty);
}

/// Initialize the object named `typename` at `data`, which holds `size`
/// bytes, with one reference and no `free` callback.
///
/// # Safety
///
/// As for [`object_initialize_with_type`].
pub unsafe fn object_initialize(data: *mut c_void, size: usize, typename: &CStr) {
    let ty = unsafe { lookup_or_load(typename, &raw mut util_sys::error_fatal) }.unwrap();
    unsafe {
        object_initialize_with_type(data.cast(), size, ty);
    }
}

/// Bookkeeping placed before a C-layout object allocated by Rust.
#[repr(C)]
struct AllocHeader {
    base: *mut u8,
    total: usize,
    align: usize,
}

/// Round `value` up to a multiple of `align`, aborting on overflow.
fn align_up(value: usize, align: usize) -> usize {
    value
        .checked_add(align - 1)
        .map(|v| v & !(align - 1))
        .unwrap_or_else(|| fatal("object size overflow"))
}

/// Allocate a C-layout object of `size` bytes with `align` alignment.
unsafe fn alloc_c_object(size: usize, align: usize) -> *mut Object {
    let obj_align = align.max(align_of::<usize>());
    let alloc_align = obj_align.max(align_of::<AllocHeader>());
    let header_end = size_of::<AllocHeader>()
        .checked_add(size_of::<usize>())
        .unwrap_or_else(|| fatal("object size overflow"));
    let offset = align_up(header_end, obj_align);
    let total = offset
        .checked_add(size)
        .unwrap_or_else(|| fatal("object size overflow"));
    let layout = Layout::from_size_align(total, alloc_align)
        .unwrap_or_else(|_| fatal("invalid object layout"));
    // SAFETY: layout has non-zero size
    let base = unsafe { std::alloc::alloc(layout) };
    if base.is_null() {
        fatal("out of memory");
    }
    let header = base.cast::<AllocHeader>();
    // SAFETY: base is aligned for AllocHeader and holds `total` bytes
    unsafe {
        ptr::write(
            header,
            AllocHeader {
                base,
                total,
                align: alloc_align,
            },
        );
    }
    let obj = unsafe { base.add(offset) };
    // SAFETY: the slot lies between the header and the object
    unsafe {
        ptr::write(
            obj.sub(size_of::<usize>()).cast::<*mut AllocHeader>(),
            header,
        );
    }
    obj.cast()
}

/// Release a C-layout object allocated by [`alloc_c_object`].
unsafe extern "C" fn free_c_object(obj: *mut c_void) {
    let slot = unsafe {
        obj.cast::<u8>()
            .sub(size_of::<usize>())
            .cast::<*mut AllocHeader>()
    };
    // SAFETY: obj was allocated by alloc_c_object and the slot is valid
    let header = unsafe { *slot };
    let (base, total, align) = unsafe { ((*header).base, (*header).total, (*header).align) };
    let layout =
        Layout::from_size_align(total, align).unwrap_or_else(|_| fatal("invalid object layout"));
    // SAFETY: layout is the one used for the allocation
    unsafe {
        std::alloc::dealloc(base, layout);
    }
}

/// A new object of type `ty`, with one reference.
pub fn object_new_with_type(ty: &'static TypeDesc) -> *mut Object {
    ty.class();
    let size = ty.instance_size();
    let align = ty.instance_align();

    let (obj, free): (*mut Object, sys::InstanceFreeFn) =
        match (ty.instance_alloc, ty.instance_free) {
            (Some(alloc), Some(free)) => {
                // SAFETY: the type's allocator returns memory of the
                // required size and alignment
                let obj = unsafe { alloc() };
                assert!(!obj.is_null(), "instance allocator returned NULL");
                (obj.cast(), free)
            }
            (None, None) => {
                // SAFETY: size and align describe the object
                (unsafe { alloc_c_object(size, align) }, free_c_object)
            }
            _ => unreachable!("allocator and free function must be set together"),
        };
    // SAFETY: obj holds size bytes with the type's alignment
    unsafe {
        object_initialize_with_type(obj, size, ty);
        (*obj).free = Some(free);
    }
    obj
}

/// A new object of the type named `typename`; aborts if there is none.
pub fn object_new(typename: &CStr) -> *mut Object {
    // SAFETY: error_fatal is valid for error_setg
    let ty = unsafe { lookup_or_load(typename, &raw mut util_sys::error_fatal) }.unwrap();
    object_new_with_type(ty)
}

/// Take a reference to `obj`.
///
/// # Safety
///
/// `obj` must be NULL or a valid object.
pub unsafe fn object_ref(obj: *mut Object) -> *mut Object {
    if obj.is_null() {
        return obj;
    }
    let old = unsafe { refcount(obj) }.fetch_add(1, Ordering::Relaxed);
    // Assert long before the count overflows.
    assert!(old < i32::MAX as u32);
    obj
}

/// Drop a reference to `obj`, finalizing it when it was the last one.
///
/// # Safety
///
/// `obj` must be NULL or a valid object that the caller holds a reference
/// to.
pub unsafe fn object_unref(obj: *mut Object) {
    if obj.is_null() {
        return;
    }
    let refcount = unsafe { refcount(obj) };
    assert!(refcount.load(Ordering::Relaxed) > 0);
    if refcount.fetch_sub(1, Ordering::AcqRel) == 1 {
        unsafe {
            finalize(obj);
        }
    }
}

/// # Safety
///
/// `obj` must be a valid object without references.
unsafe fn finalize(obj: *mut Object) {
    let ty = unsafe { type_of_object(obj) };
    unsafe {
        del_all(obj);
    }
    for t in ty.ancestors() {
        if let Some(fin) = t.instance_finalize {
            unsafe {
                fin(obj);
            }
        }
    }
    unsafe {
        assert!(refcount(obj).load(Ordering::Relaxed) == 0);
        assert!((*obj).parent.is_null());
        if let Some(free) = (*obj).free {
            free(obj.cast());
        }
    }
}

/// Call `f` for each child of `obj`, and their children if `recurse`,
/// until `f` returns non-zero; returns that value or 0.
///
/// # Safety
///
/// `obj` must be a valid object.
pub unsafe fn child_foreach(
    obj: *mut Object,
    recurse: bool,
    f: &mut dyn FnMut(*mut Object) -> i32,
) -> i32 {
    for prop in unsafe { crate::property::child_properties(obj) } {
        let child = unsafe { (*prop).opaque }.cast::<Object>();
        let ret = f(child);
        if ret != 0 {
            return ret;
        }
        if recurse {
            let sub = unsafe { child_foreach(child, true, f) };
            if sub != 0 {
                return sub;
            }
        }
    }
    0
}
