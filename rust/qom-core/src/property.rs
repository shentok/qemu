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
//! callback, and iterators work by position.

use std::{
    collections::{HashMap, HashSet},
    ffi::{c_char, c_void, CStr},
    hash::{Hash, Hasher},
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

/// The name of a property, compared by contents.  Points into the
/// property it belongs to.
#[derive(Clone, Copy)]
struct Key(*const c_char);

impl Key {
    fn as_cstr(&self) -> &CStr {
        // SAFETY: keys point to the name of a live property
        unsafe { cstr(self.0) }
    }
}

impl PartialEq for Key {
    fn eq(&self, other: &Key) -> bool {
        self.as_cstr() == other.as_cstr()
    }
}

impl Eq for Key {}

impl Hash for Key {
    fn hash<H: Hasher>(&self, state: &mut H) {
        self.as_cstr().hash(state);
    }
}

/// The properties of a class or an object, in the order they were added.
#[derive(Default)]
pub struct PropertyTable {
    order: Vec<*mut ObjectProperty>,
    index: HashMap<Key, *mut ObjectProperty>,
}

impl PropertyTable {
    /// A new table, as a pointer to store in the `properties` field of a
    /// class or object.
    pub(crate) fn new_raw() -> *mut glib_sys::GHashTable {
        Box::into_raw(Box::<PropertyTable>::default()).cast()
    }

    /// Free a table created by [`new_raw`](Self::new_raw) and its
    /// properties.
    ///
    /// # Safety
    ///
    /// `table` must come from `new_raw`, and no longer be used.
    pub(crate) unsafe fn free_raw(table: *mut glib_sys::GHashTable) {
        drop(unsafe { Box::from_raw(table.cast::<PropertyTable>()) });
    }

    /// The table stored at `p`, or `None` for an object that is being
    /// finalized.
    ///
    /// # Safety
    ///
    /// `p` must be NULL or come from `new_raw`.  The result must not be
    /// kept across callbacks that may change the table.
    unsafe fn from_raw<'a>(p: *mut glib_sys::GHashTable) -> Option<&'a mut PropertyTable> {
        unsafe { p.cast::<PropertyTable>().as_mut() }
    }

    pub fn len(&self) -> usize {
        self.order.len()
    }

    pub fn is_empty(&self) -> bool {
        self.order.is_empty()
    }

    fn get(&self, pos: usize) -> Option<*mut ObjectProperty> {
        self.order.get(pos).copied()
    }

    fn find(&self, name: &CStr) -> Option<*mut ObjectProperty> {
        self.index.get(&Key(name.as_ptr())).copied()
    }

    fn insert(&mut self, prop: Box<ObjectProperty>) -> *mut ObjectProperty {
        let prop = Box::into_raw(prop);
        // SAFETY: the name lives as long as the property
        let old = self.index.insert(Key(unsafe { (*prop).name }), prop);
        assert!(old.is_none());
        self.order.push(prop);
        prop
    }

    /// Take `prop` out of the table; the caller frees it.
    fn remove(&mut self, prop: *mut ObjectProperty) -> Box<ObjectProperty> {
        // SAFETY: prop is in the table
        self.index.remove(&Key(unsafe { (*prop).name }));
        let pos = self.order.iter().position(|&p| p == prop).unwrap();
        self.order.remove(pos);
        // SAFETY: from Box::into_raw in insert
        unsafe { Box::from_raw(prop) }
    }
}

impl Drop for PropertyTable {
    fn drop(&mut self) {
        self.index.clear();
        for prop in self.order.drain(..) {
            // SAFETY: from Box::into_raw in insert
            free_property(unsafe { Box::from_raw(prop) });
        }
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
unsafe fn instance_table<'a>(obj: *mut Object) -> Option<&'a mut PropertyTable> {
    unsafe { PropertyTable::from_raw((*obj).properties) }
}

/// # Safety
///
/// `class` must be a class created by this crate.
unsafe fn class_table<'a>(class: *mut ObjectClass) -> &'a mut PropertyTable {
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
pub struct PropertyIter {
    table: *mut glib_sys::GHashTable,
    pos: usize,
    next_class: *mut ObjectClass,
}

impl PropertyIter {
    /// # Safety
    ///
    /// `obj` must be a valid object that outlives the iterator.
    pub unsafe fn new(obj: *mut Object) -> Self {
        PropertyIter {
            table: unsafe { (*obj).properties },
            pos: 0,
            next_class: unsafe { (*obj).class },
        }
    }

    /// # Safety
    ///
    /// `class` must be a class created by this crate.
    pub unsafe fn new_class(class: *mut ObjectClass) -> Self {
        PropertyIter {
            table: unsafe { (*class).properties },
            pos: 0,
            next_class: unsafe { class_parent(class) },
        }
    }
}

impl Iterator for PropertyIter {
    type Item = *mut ObjectProperty;

    fn next(&mut self) -> Option<*mut ObjectProperty> {
        loop {
            // SAFETY: the table belongs to the object or a class
            let table = unsafe { PropertyTable::from_raw(self.table) };
            if let Some(prop) = table.and_then(|t| t.get(self.pos)) {
                self.pos += 1;
                return Some(prop);
            }
            if self.next_class.is_null() {
                return None;
            }
            // SAFETY: classes created by this crate
            unsafe {
                self.table = (*self.next_class).properties;
                self.next_class = class_parent(self.next_class);
            }
            self.pos = 0;
        }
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
            t.order
                .iter()
                .copied()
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
