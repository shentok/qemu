// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Properties of classes and objects.
//!
//! Each class and each object owns a [`PropertyTable`].  A property is a C
//! `ObjectProperty`, because C code reads its fields; the table owns it,
//! and frees it with its strings when the property is deleted or the table
//! dropped.
//!
//! Release callbacks may add or delete properties of the object being
//! released.  The table therefore never lends out a reference across a
//! callback, and walks that call back into C code either restart after
//! each callback or work on a copy of the list.

use std::{
    collections::HashSet,
    ffi::{c_char, c_void, CStr},
    ptr,
};

use crate::{
    object::{object_ref, object_unref},
    path::{canonical_path, resolve_and_typecheck},
    sys::{
        self, cstr, error_setg, g_free, g_strdup, g_strdup_ptr, qobject_unref, str_type_info,
        Error, LinkCheckFn, Object, ObjectClass, ObjectProperty, ObjectPropertyAccessor,
        ObjectPropertyLinkFlags, ObjectPropertyRelease, QAPITypeInfo, Visitor, OBJ_PROP_LINK_CLASS,
        OBJ_PROP_LINK_DIRECT, OBJ_PROP_LINK_STRONG,
    },
    types::{class_parent, type_of_object},
};

/// The properties of a class or an object.
///
/// Rust owns the property entries.  A `GHashTable` keyed by name remains
/// as an index: its iteration order is visible to guests through the order
/// in which boards enumerate their children (for example the host bridges
/// in the ACPI CEDT), so preserving it keeps behavior unchanged.  The
/// index does not own the properties; `entries` does.
struct PropertyTableData {
    index: *mut glib_sys::GHashTable,
    entries: Vec<*mut ObjectProperty>,
}

impl Drop for PropertyTableData {
    fn drop(&mut self) {
        // SAFETY: entries owns every property, inserted from Box::into_raw
        for &prop in &self.entries {
            free_property(unsafe { Box::from_raw(prop) });
        }
        // SAFETY: the index does not own its keys or values
        unsafe {
            glib_sys::g_hash_table_unref(self.index);
        }
    }
}

#[derive(Clone, Copy)]
pub struct PropertyTable(*mut PropertyTableData);

impl PropertyTable {
    /// A new table, to store in the `properties` field of a class or
    /// object.
    pub(crate) fn new_raw() -> *mut glib_sys::GHashTable {
        // SAFETY: plain allocation
        let index = unsafe {
            glib_sys::g_hash_table_new(Some(glib_sys::g_str_hash), Some(glib_sys::g_str_equal))
        };
        Box::into_raw(Box::new(PropertyTableData {
            index,
            entries: Vec::new(),
        }))
        .cast()
    }

    /// Free a table created by [`new_raw`](Self::new_raw) and its
    /// properties.
    ///
    /// # Safety
    ///
    /// `table` must come from `new_raw`, and no longer be used.
    pub(crate) unsafe fn free_raw(table: *mut glib_sys::GHashTable) {
        if !table.is_null() {
            // SAFETY: table comes from new_raw
            drop(unsafe { Box::from_raw(table.cast::<PropertyTableData>()) });
        }
    }

    /// The table stored at `p`, or `None` for an object that is being
    /// finalized.
    ///
    /// # Safety
    ///
    /// `p` must be NULL or come from `new_raw`, and stay valid while the
    /// result is used.
    unsafe fn from_raw(p: *mut glib_sys::GHashTable) -> Option<PropertyTable> {
        (!p.is_null()).then_some(PropertyTable(p.cast()))
    }

    pub fn len(&self) -> usize {
        // SAFETY: the table is valid
        unsafe { (*self.0).entries.len() }
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    fn find(&self, name: &CStr) -> Option<*mut ObjectProperty> {
        // SAFETY: the table is valid
        let p = unsafe { glib_sys::g_hash_table_lookup((*self.0).index, name.as_ptr().cast()) };
        (!p.is_null()).then_some(p.cast())
    }

    fn insert(&self, prop: Box<ObjectProperty>) -> *mut ObjectProperty {
        let prop = Box::into_raw(prop);
        // SAFETY: the name lives as long as the property, and the table
        // does not own it
        unsafe {
            let data = &mut *self.0;
            let old = glib_sys::g_hash_table_lookup(data.index, (*prop).name.cast());
            assert!(old.is_null(), "duplicate property {:?}", cstr((*prop).name));
            data.entries.push(prop);
            let added = glib_sys::g_hash_table_insert(data.index, (*prop).name.cast(), prop.cast());
            assert!(added != 0);
        }
        prop
    }

    /// Take `prop` out of the table; the caller frees it.
    fn remove(&self, prop: *mut ObjectProperty) -> Box<ObjectProperty> {
        // SAFETY: prop is in the table
        unsafe {
            let data = &mut *self.0;
            let index = data
                .entries
                .iter()
                .position(|&p| p == prop)
                .expect("property not in table");
            data.entries.swap_remove(index);
            let stolen = glib_sys::g_hash_table_steal(data.index, (*prop).name.cast());
            assert!(stolen != 0);
            // SAFETY: from Box::into_raw in insert
            Box::from_raw(prop)
        }
    }

    /// The properties, in the order of the index.
    fn to_vec(self) -> Vec<*mut ObjectProperty> {
        let mut v = Vec::with_capacity(self.len());
        let mut iter = std::mem::MaybeUninit::<glib_sys::GHashTableIter>::uninit();
        let mut value = ptr::null_mut();
        // SAFETY: the table is valid and not changed while iterating
        unsafe {
            glib_sys::g_hash_table_iter_init(iter.as_mut_ptr(), (*self.0).index);
            while glib_sys::g_hash_table_iter_next(iter.as_mut_ptr(), ptr::null_mut(), &mut value)
                != 0
            {
                v.push(value.cast());
            }
        }
        v
    }
}

#[allow(clippy::boxed_local)]
fn free_property(prop: Box<ObjectProperty>) {
    // SAFETY: the strings come from g_strdup, defval holds a reference
    unsafe {
        qobject_unref(prop.defval);
        g_free(prop.name.cast());
        g_free(prop.type_.cast());
        g_free(prop.description.cast());
    }
}

fn new_property(
    name: &CStr,
    type_: *const c_char,
    qapi_type: *const QAPITypeInfo,
    get: ObjectPropertyAccessor,
    set: ObjectPropertyAccessor,
    release: ObjectPropertyRelease,
    opaque: *mut c_void,
) -> Box<ObjectProperty> {
    Box::new(ObjectProperty {
        name: g_strdup(name),
        // SAFETY: type_ is NULL or a valid C string
        type_: unsafe { g_strdup_ptr(type_) },
        description: ptr::null_mut(),
        qapi_type,
        get,
        set,
        resolve: None,
        release,
        init: None,
        opaque,
        defval: ptr::null_mut(),
    })
}

/// # Safety
///
/// `obj` must be a valid object.
unsafe fn instance_table(obj: *mut Object) -> Option<PropertyTable> {
    unsafe { PropertyTable::from_raw((*obj).properties) }
}

/// # Safety
///
/// `class` must be a class created by this crate.
unsafe fn class_table(class: *mut ObjectClass) -> PropertyTable {
    unsafe { PropertyTable::from_raw((*class).properties) }.unwrap()
}

fn typename_of(obj: *mut Object) -> String {
    // SAFETY: obj is valid
    unsafe { type_of_object(obj) }
        .name()
        .to_string_lossy()
        .into_owned()
}

/// Add a property to `obj`.  A name ending in `[*]` gets the first free
/// index instead.  Fails if a property of that name exists already.
///
/// # Safety
///
/// `obj` must be a valid object, the strings valid; the callbacks must
/// accept `opaque`.
#[allow(clippy::too_many_arguments)]
pub unsafe fn object_property_try_add(
    obj: *mut Object,
    name: &CStr,
    type_: *const c_char,
    qapi_type: *const QAPITypeInfo,
    get: ObjectPropertyAccessor,
    set: ObjectPropertyAccessor,
    release: ObjectPropertyRelease,
    opaque: *mut c_void,
    errp: *mut *mut Error,
) -> *mut ObjectProperty {
    if let Some(base) = name.to_bytes().strip_suffix(b"[*]") {
        for i in 0..i16::MAX {
            let mut full = base.to_vec();
            full.extend_from_slice(format!("[{i}]").as_bytes());
            let full = std::ffi::CString::new(full).unwrap();
            // SAFETY: as per the contract
            let ret = unsafe {
                object_property_try_add(
                    obj,
                    &full,
                    type_,
                    qapi_type,
                    get,
                    set,
                    release,
                    opaque,
                    ptr::null_mut(),
                )
            };
            if !ret.is_null() {
                return ret;
            }
        }
        panic!("no free index for property {name:?}");
    }

    // SAFETY: obj is valid
    if !unsafe { object_property_find(obj, name) }.is_null() {
        // SAFETY: errp is valid
        unsafe {
            error_setg(
                errp,
                &format!(
                    "attempt to add duplicate property '{}' to object (type '{}')",
                    name.to_string_lossy(),
                    typename_of(obj)
                ),
            );
        }
        return ptr::null_mut();
    }
    let prop = new_property(name, type_, qapi_type, get, set, release, opaque);
    // SAFETY: obj is valid and not finalized, since it gets properties
    unsafe { instance_table(obj) }
        .expect("property added to an object being finalized")
        .insert(prop)
}

/// Add a property to a class.  Aborts if a property of that name exists
/// in the class or an ancestor.
///
/// # Safety
///
/// `class` must be a class created by this crate; the other arguments as
/// for [`object_property_try_add`].
#[allow(clippy::too_many_arguments)]
pub unsafe fn object_class_property_add(
    class: *mut ObjectClass,
    name: &CStr,
    type_: *const c_char,
    qapi_type: *const QAPITypeInfo,
    get: ObjectPropertyAccessor,
    set: ObjectPropertyAccessor,
    release: ObjectPropertyRelease,
    opaque: *mut c_void,
) -> *mut ObjectProperty {
    // SAFETY: as per the contract
    assert!(unsafe { object_class_property_find(class, name) }.is_null());
    let prop = new_property(name, type_, qapi_type, get, set, release, opaque);
    unsafe { class_table(class) }.insert(prop)
}

/// The property `name` of `class` or its ancestors, the oldest ancestor
/// first.
///
/// # Safety
///
/// `class` must be a class created by this crate.
pub unsafe fn object_class_property_find(
    class: *mut ObjectClass,
    name: &CStr,
) -> *mut ObjectProperty {
    let parent = unsafe { class_parent(class) };
    if !parent.is_null() {
        let prop = unsafe { object_class_property_find(parent, name) };
        if !prop.is_null() {
            return prop;
        }
    }
    unsafe { class_table(class) }
        .find(name)
        .unwrap_or(ptr::null_mut())
}

/// The property `name` of `obj`: class properties first, then those of the
/// object.
///
/// # Safety
///
/// `obj` must be a valid object.
pub unsafe fn object_property_find(obj: *mut Object, name: &CStr) -> *mut ObjectProperty {
    let prop = unsafe { object_class_property_find((*obj).class, name) };
    if !prop.is_null() {
        return prop;
    }
    unsafe { instance_table(obj) }
        .and_then(|t| t.find(name))
        .unwrap_or(ptr::null_mut())
}

/// Like [`object_property_find`], with an error if there is none.
///
/// # Safety
///
/// `obj` must be a valid object, `errp` valid for `error_setg`.
pub unsafe fn object_property_find_err(
    obj: *mut Object,
    name: &CStr,
    errp: *mut *mut Error,
) -> *mut ObjectProperty {
    let prop = unsafe { object_property_find(obj, name) };
    if prop.is_null() {
        unsafe {
            error_setg(
                errp,
                &format!(
                    "Property '{}.{}' not found",
                    typename_of(obj),
                    name.to_string_lossy()
                ),
            );
        }
    }
    prop
}

/// Like [`object_class_property_find`], with an error if there is none.
///
/// # Safety
///
/// As for [`object_property_find_err`].
pub unsafe fn object_class_property_find_err(
    class: *mut ObjectClass,
    name: &CStr,
    errp: *mut *mut Error,
) -> *mut ObjectProperty {
    let prop = unsafe { object_class_property_find(class, name) };
    if prop.is_null() {
        unsafe {
            error_setg(
                errp,
                &format!("Property '.{}' not found", name.to_string_lossy()),
            );
        }
    }
    prop
}

/// Delete the instance property `name` of `obj`, calling its release.
///
/// # Safety
///
/// `obj` must be a valid object that has an instance property `name`.
pub unsafe fn object_property_del(obj: *mut Object, name: &CStr) {
    let prop = unsafe { instance_table(obj) }
        .unwrap()
        .find(name)
        .unwrap_or_else(|| panic!("{}: no property {name:?} to delete", typename_of(obj)));
    // SAFETY: prop is valid until removed below
    if let Some(release) = unsafe { (*prop).release } {
        unsafe {
            release(obj, (*prop).name, (*prop).opaque);
        }
    }
    // The release callback may have changed the table, but not deleted
    // the property being released.
    let table = unsafe { instance_table(obj) }.unwrap();
    free_property(table.remove(prop));
}

/// Iterates the properties of an object, then those of its class and its
/// ancestors, nearest first; or only those of a class and its ancestors.
/// Like a `GHashTableIter`, it must not outlive changes to the table it is
/// iterating.
#[repr(C)]
pub struct PropertyIter {
    next_class: *mut ObjectClass,
    iter: glib_sys::GHashTableIter,
}

impl PropertyIter {
    fn start(table: *mut PropertyTableData, next_class: *mut ObjectClass) -> Self {
        let mut iter = std::mem::MaybeUninit::<glib_sys::GHashTableIter>::uninit();
        // SAFETY: table is a valid table
        unsafe {
            glib_sys::g_hash_table_iter_init(iter.as_mut_ptr(), (*table).index);
            PropertyIter {
                next_class,
                iter: iter.assume_init(),
            }
        }
    }

    /// # Safety
    ///
    /// `obj` must be a valid object that outlives the iterator.
    pub unsafe fn new(obj: *mut Object) -> Self {
        unsafe { Self::start((*obj).properties.cast::<PropertyTableData>(), (*obj).class) }
    }

    /// # Safety
    ///
    /// `class` must be a class created by this crate.
    pub unsafe fn new_class(class: *mut ObjectClass) -> Self {
        unsafe {
            Self::start(
                (*class).properties.cast::<PropertyTableData>(),
                class_parent(class),
            )
        }
    }
}

impl Iterator for PropertyIter {
    type Item = *mut ObjectProperty;

    fn next(&mut self) -> Option<*mut ObjectProperty> {
        let mut value = ptr::null_mut();
        // SAFETY: the iterator was initialized on a valid table, and the
        // classes were created by this crate
        unsafe {
            while glib_sys::g_hash_table_iter_next(&mut self.iter, ptr::null_mut(), &mut value) == 0
            {
                if self.next_class.is_null() {
                    return None;
                }
                let table = (*self.next_class).properties.cast::<PropertyTableData>();
                glib_sys::g_hash_table_iter_init(&mut self.iter, (*table).index);
                self.next_class = class_parent(self.next_class);
            }
        }
        Some(value.cast())
    }
}

/// Run the init callbacks of the class properties of `obj`, which set
/// their default values.
///
/// # Safety
///
/// `obj` must be an object being initialized.
pub(crate) unsafe fn class_property_init_all(obj: *mut Object) {
    for prop in unsafe { PropertyIter::new_class((*obj).class) } {
        if let Some(init) = unsafe { (*prop).init } {
            unsafe {
                init(obj, prop);
            }
        }
    }
}

/// Release every property of `obj`, class properties included, then free
/// its table.  Each release may change the table, so iteration restarts
/// after each.
///
/// # Safety
///
/// `obj` must be an object being finalized.
pub(crate) unsafe fn del_all(obj: *mut Object) {
    let mut done = HashSet::new();
    'restart: loop {
        for prop in unsafe { PropertyIter::new(obj) } {
            if !done.insert(prop) {
                continue;
            }
            if let Some(release) = unsafe { (*prop).release } {
                unsafe {
                    release(obj, (*prop).name, (*prop).opaque);
                }
                continue 'restart;
            }
        }
        break;
    }
    let table = std::mem::replace(unsafe { &mut (*obj).properties }, ptr::null_mut());
    unsafe {
        PropertyTable::free_raw(table);
    }
}

/// Get property `name` through visitor `v`.
///
/// # Safety
///
/// `obj` must be a valid object, `v` a valid visitor, `errp` valid for
/// `error_setg`.
pub unsafe fn object_property_get(
    obj: *mut Object,
    name: &CStr,
    v: *mut Visitor,
    errp: *mut *mut Error,
) -> bool {
    let prop = unsafe { object_property_find_err(obj, name, errp) };
    if prop.is_null() {
        return false;
    }
    let Some(get) = (unsafe { (*prop).get }) else {
        unsafe {
            error_setg(
                errp,
                &format!(
                    "Property '{}.{}' is not readable",
                    typename_of(obj),
                    name.to_string_lossy()
                ),
            );
        }
        return false;
    };
    let mut err = ptr::null_mut();
    unsafe {
        get(obj, v, name.as_ptr(), (*prop).opaque, &mut err);
        let ok = err.is_null();
        util_sys::error_propagate(errp, err);
        ok
    }
}

/// Set property `name` through visitor `v`.
///
/// # Safety
///
/// As for [`object_property_get`].
pub unsafe fn object_property_set(
    obj: *mut Object,
    name: &CStr,
    v: *mut Visitor,
    errp: *mut *mut Error,
) -> bool {
    let prop = unsafe { object_property_find_err(obj, name, errp) };
    if prop.is_null() {
        return false;
    }
    let Some(set) = (unsafe { (*prop).set }) else {
        unsafe {
            error_setg(
                errp,
                &format!(
                    "Property '{}.{}' is not writable",
                    typename_of(obj),
                    name.to_string_lossy()
                ),
            );
        }
        return false;
    };
    let mut err = ptr::null_mut();
    unsafe {
        set(obj, v, name.as_ptr(), (*prop).opaque, &mut err);
        let ok = err.is_null();
        util_sys::error_propagate(errp, err);
        ok
    }
}

/// Replace the description of property `name` of `obj`.
///
/// # Safety
///
/// `obj` must be a valid object with a property `name`; `description`
/// NULL or a valid C string.
pub unsafe fn object_property_set_description(
    obj: *mut Object,
    name: &CStr,
    description: *const c_char,
) {
    let op = unsafe { object_property_find(obj, name) };
    assert!(!op.is_null(), "no property {name:?}");
    unsafe {
        g_free((*op).description.cast());
        (*op).description = g_strdup_ptr(description);
    }
}

/// Replace the description of property `name` of `class` itself.
///
/// # Safety
///
/// `class` must be a class created by this crate, with a property `name`.
pub unsafe fn object_class_property_set_description(
    class: *mut ObjectClass,
    name: &CStr,
    description: *const c_char,
) {
    let op = unsafe { class_table(class) }.find(name).unwrap();
    unsafe {
        g_free((*op).description.cast());
        (*op).description = g_strdup_ptr(description);
    }
}

// Child properties

/// Whether `prop` is a `child<>` property.
///
/// # Safety
///
/// `prop` must be a valid property.
pub unsafe fn is_child(prop: *const ObjectProperty) -> bool {
    let ty = unsafe { (*prop).type_ };
    !ty.is_null() && unsafe { cstr(ty) }.to_bytes().starts_with(b"child<")
}

/// The child properties of `obj`, in order.  Collected up front, since the
/// caller's callbacks may change the table.
///
/// # Safety
///
/// `obj` must be a valid object.
pub(crate) unsafe fn child_properties(obj: *mut Object) -> Vec<*mut ObjectProperty> {
    unsafe { instance_table(obj) }
        .map(|t| {
            t.to_vec()
                .into_iter()
                .filter(|&p| unsafe { is_child(p) })
                .collect()
        })
        .unwrap_or_default()
}

unsafe extern "C" fn get_child_property(
    _obj: *mut Object,
    v: *mut Visitor,
    name: *const c_char,
    opaque: *mut c_void,
    errp: *mut *mut Error,
) {
    let path = unsafe { canonical_path(opaque.cast()) }.unwrap_or_default();
    unsafe {
        sys::visit_out_str(v, name, &path, errp);
    }
}

unsafe extern "C" fn resolve_child_property(
    _parent: *mut Object,
    opaque: *mut c_void,
    _part: *const c_char,
) -> *mut Object {
    opaque.cast()
}

unsafe extern "C" fn release_child_property(
    _obj: *mut Object,
    _name: *const c_char,
    opaque: *mut c_void,
) {
    let child = opaque.cast::<Object>();
    unsafe {
        if let Some(unparent) = (*(*child).class).unparent {
            unparent(child);
        }
        (*child).parent = ptr::null_mut();
        object_unref(child);
    }
}

/// Make `child` a child of `obj` named `name`.  The property holds a
/// reference on the child.
///
/// # Safety
///
/// `obj` and `child` must be valid objects, `child` without a parent;
/// `errp` valid for `error_setg`.
pub unsafe fn object_property_try_add_child(
    obj: *mut Object,
    name: &CStr,
    child: *mut Object,
    errp: *mut *mut Error,
) -> *mut ObjectProperty {
    assert!(unsafe { (*child).parent }.is_null());
    let ty = std::ffi::CString::new(format!("child<{}>", typename_of(child))).unwrap();
    let op = unsafe {
        object_property_try_add(
            obj,
            name,
            ty.as_ptr(),
            &str_type_info,
            Some(get_child_property),
            None,
            Some(release_child_property),
            child.cast(),
            errp,
        )
    };
    if op.is_null() {
        return op;
    }
    unsafe {
        (*op).resolve = Some(resolve_child_property);
        object_ref(child);
        (*child).parent = obj;
    }
    op
}

/// Remove `obj` from its parent, which drops the parent's reference.
///
/// # Safety
///
/// `obj` must be a valid object.
pub unsafe fn object_unparent(obj: *mut Object) {
    let parent = unsafe { (*obj).parent };
    if parent.is_null() {
        return;
    }
    let Some(prop) = (unsafe { child_properties(parent) })
        .into_iter()
        .find(|&p| unsafe { (*p).opaque } == obj.cast())
    else {
        return;
    };
    // SAFETY: prop is valid until removed
    unsafe {
        if let Some(release) = (*prop).release.take() {
            release(parent, (*prop).name, (*prop).opaque);
        }
        let table = instance_table(parent).unwrap();
        free_property(table.remove(prop));
    }
}

/// The child of `obj` that holds `child`, by name.
///
/// # Safety
///
/// `child` must be a valid object.
pub unsafe fn canonical_path_component(child: *const Object) -> Option<&'static CStr> {
    let parent = unsafe { (*child).parent };
    if parent.is_null() {
        return None;
    }
    let prop = unsafe { child_properties(parent) }
        .into_iter()
        .find(|&p| unsafe { (*p).opaque }.cast_const() == child.cast())
        .expect("object has a parent but is not its child");
    // The name lives as long as the property; callers use it right away,
    // as with the C API.
    Some(unsafe { cstr((*prop).name) })
}

// Link properties

/// The target of a link property, which the property's opaque points to.
#[repr(C)]
struct LinkProperty {
    /// Where the target is: `targetp`, the target itself, or the offset
    /// of the target pointer in the object, depending on `flags`.
    target: *mut c_void,
    check: Option<LinkCheckFn>,
    flags: ObjectPropertyLinkFlags,
}

impl LinkProperty {
    /// # Safety
    ///
    /// `obj` must be the object the link belongs to.
    unsafe fn targetp(&mut self, obj: *mut Object) -> *mut *mut Object {
        if self.flags & OBJ_PROP_LINK_DIRECT != 0 {
            ptr::addr_of_mut!(self.target).cast()
        } else if self.flags & OBJ_PROP_LINK_CLASS != 0 {
            unsafe { obj.cast::<u8>().offset(self.target as isize).cast() }
        } else {
            self.target.cast()
        }
    }
}

unsafe extern "C" fn get_link_property(
    obj: *mut Object,
    v: *mut Visitor,
    name: *const c_char,
    opaque: *mut c_void,
    errp: *mut *mut Error,
) {
    let lprop = unsafe { &mut *opaque.cast::<LinkProperty>() };
    let target = unsafe { *lprop.targetp(obj) };
    let path = if target.is_null() {
        Default::default()
    } else {
        unsafe { canonical_path(target) }.unwrap_or_default()
    };
    unsafe {
        sys::visit_out_str(v, name, &path, errp);
    }
}

/// Point the link `name` of `obj` at `new_target`, after the check
/// callback agrees.  A strong link moves its reference.
///
/// # Safety
///
/// `obj` must be a valid object with a link property `name`, `new_target`
/// NULL or a valid object.
pub unsafe fn link_set_target(
    obj: *mut Object,
    prop: *mut ObjectProperty,
    new_target: *mut Object,
    errp: *mut *mut Error,
) -> bool {
    let lprop = unsafe { &mut *(*prop).opaque.cast::<LinkProperty>() };
    let targetp = unsafe { lprop.targetp(obj) };
    let old_target = unsafe { *targetp };
    if let Some(check) = lprop.check {
        let mut err = ptr::null_mut();
        unsafe {
            check(obj, (*prop).name, new_target, &mut err);
        }
        if !err.is_null() {
            unsafe {
                util_sys::error_propagate(errp, err);
            }
            return false;
        }
    }
    unsafe {
        *targetp = new_target;
    }
    if lprop.flags & OBJ_PROP_LINK_STRONG != 0 {
        unsafe {
            object_ref(new_target);
            object_unref(old_target);
        }
    }
    true
}

unsafe extern "C" fn set_link_property(
    obj: *mut Object,
    v: *mut Visitor,
    name: *const c_char,
    opaque: *mut c_void,
    errp: *mut *mut Error,
) {
    let Some(path) = (unsafe { sys::visit_in_str(v, name, errp) }) else {
        return;
    };
    let name = unsafe { cstr(name) };
    let new_target = if path.is_empty() {
        ptr::null_mut()
    } else {
        // Go from link<FOO> to FOO.
        let prop = unsafe { object_property_find(obj, name) };
        let ty = unsafe { cstr((*prop).type_) }.to_bytes();
        let target_type = std::ffi::CString::new(&ty[5..ty.len() - 1]).unwrap();
        let t = unsafe { resolve_and_typecheck(&path, name, &target_type, errp) };
        if t.is_null() {
            return;
        }
        t
    };
    let prop = unsafe { object_property_find(obj, name) };
    debug_assert!(unsafe { (*prop).opaque } == opaque);
    unsafe {
        link_set_target(obj, prop, new_target, errp);
    }
}

unsafe extern "C" fn resolve_link_property(
    parent: *mut Object,
    opaque: *mut c_void,
    _part: *const c_char,
) -> *mut Object {
    let lprop = unsafe { &mut *opaque.cast::<LinkProperty>() };
    unsafe { *lprop.targetp(parent) }
}

unsafe extern "C" fn release_link_property(
    obj: *mut Object,
    _name: *const c_char,
    opaque: *mut c_void,
) {
    let lprop = opaque.cast::<LinkProperty>();
    unsafe {
        let targetp = (*lprop).targetp(obj);
        if (*lprop).flags & OBJ_PROP_LINK_STRONG != 0 && !(*targetp).is_null() {
            object_unref(*targetp);
        }
        if (*lprop).flags & OBJ_PROP_LINK_CLASS == 0 {
            drop(Box::from_raw(lprop));
        }
    }
}

fn link_type(type_: &CStr) -> std::ffi::CString {
    let mut s = b"link<".to_vec();
    s.extend_from_slice(type_.to_bytes());
    s.push(b'>');
    std::ffi::CString::new(s).unwrap()
}

/// # Safety
///
/// `obj` must be a valid object; `target` as `flags` require.
unsafe fn add_link_prop(
    obj: *mut Object,
    name: &CStr,
    type_: &CStr,
    target: *mut c_void,
    check: Option<LinkCheckFn>,
    flags: ObjectPropertyLinkFlags,
) -> *mut ObjectProperty {
    let lprop = Box::into_raw(Box::new(LinkProperty {
        target,
        check,
        flags,
    }));
    let full_type = link_type(type_);
    let op = unsafe {
        object_property_try_add(
            obj,
            name,
            full_type.as_ptr(),
            &str_type_info,
            Some(get_link_property),
            check.map(|_| {
                set_link_property
                    as unsafe extern "C" fn(
                        *mut qom_sys::Object,
                        *mut util_sys::Visitor,
                        *const i8,
                        *mut libc::c_void,
                        *mut *mut util_sys::Error,
                    )
            }),
            Some(release_link_property),
            lprop.cast(),
            ptr::null_mut(),
        )
    };
    assert!(!op.is_null(), "duplicate property {name:?}");
    unsafe {
        (*op).resolve = Some(resolve_link_property);
    }
    op
}

/// Add a link property of `obj` whose target is stored at `targetp`.
///
/// # Safety
///
/// `obj` must be a valid object; `targetp` must remain valid for the
/// lifetime of the property.
pub unsafe fn object_property_add_link(
    obj: *mut Object,
    name: &CStr,
    type_: &CStr,
    targetp: *mut *mut Object,
    check: Option<LinkCheckFn>,
    flags: ObjectPropertyLinkFlags,
) -> *mut ObjectProperty {
    unsafe { add_link_prop(obj, name, type_, targetp.cast(), check, flags) }
}

/// Add a read-only link property of `obj` to `target`.
///
/// # Safety
///
/// `obj` and `target` must be valid objects.
pub unsafe fn object_property_add_const_link(
    obj: *mut Object,
    name: &CStr,
    target: *mut Object,
) -> *mut ObjectProperty {
    let ty = unsafe { type_of_object(target) }.name();
    unsafe { add_link_prop(obj, name, ty, target.cast(), None, OBJ_PROP_LINK_DIRECT) }
}

/// Add a link property to `class` whose target is stored at `offset` in
/// each object.
///
/// # Safety
///
/// `class` must be a class created by this crate, `offset` the offset of
/// an `Object *` field in its instances.
pub unsafe fn object_class_property_add_link(
    class: *mut ObjectClass,
    name: &CStr,
    type_: &CStr,
    offset: isize,
    check: Option<LinkCheckFn>,
    flags: ObjectPropertyLinkFlags,
) -> *mut ObjectProperty {
    let lprop = Box::into_raw(Box::new(LinkProperty {
        target: offset as *mut c_void,
        check,
        flags: flags | OBJ_PROP_LINK_CLASS,
    }));
    let full_type = link_type(type_);
    let op = unsafe {
        object_class_property_add(
            class,
            name,
            full_type.as_ptr(),
            &str_type_info,
            Some(get_link_property),
            check.map(|_| {
                set_link_property
                    as unsafe extern "C" fn(
                        *mut qom_sys::Object,
                        *mut util_sys::Visitor,
                        *const i8,
                        *mut libc::c_void,
                        *mut *mut util_sys::Error,
                    )
            }),
            Some(release_link_property),
            lprop.cast(),
        )
    };
    unsafe {
        (*op).resolve = Some(resolve_link_property);
    }
    op
}

/// The check callback of links that accept any target.
pub unsafe extern "C" fn object_property_allow_set_link(
    _obj: *const Object,
    _name: *const c_char,
    _val: *mut Object,
    _errp: *mut *mut Error,
) {
}
