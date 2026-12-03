// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Smart pointers to objects.
//!
//! [`Ref<T>`] is a strong reference: cloning takes a reference, dropping
//! releases it.  It shares the count with C code, so an object stays
//! alive as long as either side holds a reference.
//!
//! [`Child<T>`] holds an object embedded in its parent.  The parent's
//! `child<>` property owns the child; it is finalized when the parent's
//! properties are released, before the parent's own `instance_finalize`.
//! By the time the parent's memory is dropped, the child must therefore be
//! finalized already, which `Child<T>` checks.

use std::{
    cell::UnsafeCell,
    ffi::CStr,
    fmt,
    marker::PhantomData,
    mem::{size_of, ManuallyDrop},
    ops::Deref,
    ptr::{self, NonNull},
    sync::atomic::Ordering,
};

use crate::{
    object::{object_initialize, object_new, object_ref, object_unref},
    property::object_property_try_add_child,
    sys::{refcount, Object},
    types::type_of_object,
};

/// Types whose instances start with an [`Object`] header.
///
/// # Safety
///
/// The type must be `#[repr(C)]` with an `Object` (directly or through
/// its parent struct) at offset 0.
pub unsafe trait IsObject {}

// SAFETY: trivially
unsafe impl IsObject for Object {}

/// A strong reference to an object.
pub struct Ref<T: IsObject> {
    ptr: NonNull<T>,
    _marker: PhantomData<T>,
}

impl<T: IsObject> Ref<T> {
    /// Take over a reference the caller holds, such as the one returned by
    /// `object_new`.
    ///
    /// # Safety
    ///
    /// `ptr` must point to a valid object of type `T`, and the caller must
    /// own one reference to it, which the result takes over.
    pub unsafe fn from_raw(ptr: *mut T) -> Self {
        Ref {
            ptr: NonNull::new(ptr).expect("null object"),
            _marker: PhantomData,
        }
    }

    /// A new reference to `obj`.
    pub fn new_ref(obj: &T) -> Self {
        let ptr = ptr::from_ref(obj).cast_mut();
        // SAFETY: obj is a valid object of type T
        unsafe {
            object_ref(ptr.cast());
            Self::from_raw(ptr)
        }
    }

    /// Give up the reference without releasing it.
    pub fn into_raw(this: Self) -> *mut T {
        ManuallyDrop::new(this).ptr.as_ptr()
    }

    pub fn as_ptr(this: &Self) -> *mut T {
        this.ptr.as_ptr()
    }

    pub fn as_object(this: &Self) -> &Object {
        // SAFETY: T starts with an Object
        unsafe { &*this.ptr.as_ptr().cast::<Object>() }
    }

    /// The reference as one to a different type.
    ///
    /// # Safety
    ///
    /// The object must be an instance of `U`.
    pub unsafe fn cast<U: IsObject>(this: Self) -> Ref<U> {
        unsafe { Ref::from_raw(Self::into_raw(this).cast()) }
    }

    /// The number of references, for tests and debugging.
    pub fn refcount(this: &Self) -> u32 {
        // SAFETY: the object is valid
        unsafe { refcount(this.ptr.as_ptr().cast()) }.load(Ordering::Relaxed)
    }
}

impl Ref<Object> {
    /// A new object of the type named `typename`.
    pub fn new(typename: &CStr) -> Self {
        // SAFETY: object_new returns an object with one reference
        unsafe { Ref::from_raw(object_new(typename)) }
    }
}

impl<T: IsObject> Clone for Ref<T> {
    fn clone(&self) -> Self {
        Self::new_ref(self)
    }
}

impl<T: IsObject> Drop for Ref<T> {
    fn drop(&mut self) {
        // SAFETY: we own one reference
        unsafe {
            object_unref(self.ptr.as_ptr().cast());
        }
    }
}

impl<T: IsObject> Deref for Ref<T> {
    type Target = T;

    fn deref(&self) -> &T {
        // SAFETY: the object is alive while we hold a reference
        unsafe { self.ptr.as_ref() }
    }
}

impl<T: IsObject> fmt::Debug for Ref<T> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        // SAFETY: the object is valid
        let ty = unsafe { type_of_object(self.ptr.as_ptr().cast()) };
        write!(f, "Ref<{:?}>({:p})", ty.name(), self.ptr)
    }
}

// SAFETY: like Arc<T>, a Ref can move between threads if T can be shared;
// the count is atomic.
unsafe impl<T: IsObject + Sync + Send> Send for Ref<T> {}
unsafe impl<T: IsObject + Sync + Send> Sync for Ref<T> {}

/// An object embedded in its parent, owned by the parent's `child<>`
/// property.
#[repr(transparent)]
pub struct Child<T: IsObject>(UnsafeCell<ManuallyDrop<T>>);

impl<T: IsObject> Child<T> {
    /// Initialize the child at `this` as an object of type `typename`, and
    /// add it to `parent` as property `name`.
    ///
    /// # Safety
    ///
    /// `this` must point into the instance of `parent`, which must be
    /// valid; `typename` must be `T` or a subtype that fits in `T`.
    pub unsafe fn init(this: *mut Self, parent: *mut Object, name: &CStr, typename: &CStr) {
        let obj = this.cast::<Object>();
        unsafe {
            object_initialize(obj.cast(), size_of::<T>(), typename);
            let op =
                object_property_try_add_child(parent, name, obj, &raw mut util_sys::error_abort);
            assert!(!op.is_null());
            // The child property now holds the only reference.
            object_unref(obj);
        }
    }

    pub fn as_ptr(&self) -> *mut T {
        self.0.get().cast()
    }
}

impl<T: IsObject> Deref for Child<T> {
    type Target = T;

    fn deref(&self) -> &T {
        // SAFETY: the parent keeps the child alive while it is alive
        unsafe { &*self.as_ptr() }
    }
}

impl<T: IsObject> Drop for Child<T> {
    fn drop(&mut self) {
        let obj = self.as_ptr().cast::<Object>();
        // SAFETY: the memory is that of an object, finalized or zeroed
        let (count, parent) = unsafe { (refcount(obj).load(Ordering::Relaxed), (*obj).parent) };
        if count != 0 || !parent.is_null() {
            crate::sys::fatal(&format!(
                "embedded child {obj:p} outlives its parent: {count} references left"
            ));
        }
    }
}
