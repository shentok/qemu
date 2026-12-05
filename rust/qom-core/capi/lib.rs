// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The C API of the QOM core, as declared in include/qom/object.h.
//!
//! These replace the functions of qom/object.c; the helpers built on them
//! stay in qom/object-helpers.c.  Each function converts its arguments and
//! calls the Rust implementation in `qom_core`.
//!
//! The crate is built as a static library and linked into each binary as
//! one object whose only global symbols are these functions, so that it
//! can coexist with other Rust code in the same binary.

#![allow(clippy::missing_safety_doc, clippy::not_unsafe_ptr_arg_deref)]

use std::{
    ffi::{c_char, c_int, c_void, CStr},
    mem::{align_of, size_of},
    ptr,
};

use qom_core::{
    cast, object,
    path::{self, opt_cstr},
    property::{self, PropertyIter},
    sys::{
        self, cstr, g_strdup,
        glib_sys::{self, GSList},
        qom_sys::{ObjectPropertyIterator, ObjectPropertyLinkFlags, Type},
        util_sys, Error, LinkCheckFn, Object, ObjectClass, ObjectProperty, ObjectPropertyAccessor,
        ObjectPropertyRelease, QAPITypeInfo, QDict, TypeInfo, Visitor,
    },
    types::{self, type_of, TypeDesc},
};

unsafe extern "C" {
    fn id_wellformed(id: *const c_char) -> bool;
    fn user_creatable_complete(uc: *mut c_void, errp: *mut *mut Error) -> bool;
    fn error_append_hint(errp: *mut *mut Error, fmt: *const c_char, ...);
    fn object_set_props_from_qdict(
        obj: *mut Object,
        qdict: *const QDict,
        v: *mut Visitor,
        errp: *mut *mut Error,
    ) -> bool;
}

/// # Safety
///
/// `p` must be a valid C string that outlives `'a`.
unsafe fn s<'a>(p: *const c_char) -> &'a CStr {
    assert!(!p.is_null());
    unsafe { cstr(p) }
}

// Types and classes

#[no_mangle]
pub unsafe extern "C" fn type_register_static(info: *const TypeInfo) -> Type {
    unsafe { types::register(&*info) }.map_or(ptr::null_mut(), TypeDesc::as_type_impl)
}

/// Register a type whose instances are allocated and freed by Rust.
#[no_mangle]
pub unsafe extern "C" fn type_register_static_rust(
    info: *const TypeInfo,
    alloc: Option<unsafe extern "C" fn() -> *mut c_void>,
    free: Option<unsafe extern "C" fn(*mut c_void)>,
) -> Type {
    unsafe { types::register_with_allocator(&*info, alloc, free) }
        .map_or(ptr::null_mut(), TypeDesc::as_type_impl)
}

#[no_mangle]
pub unsafe extern "C" fn type_register_static_array(infos: *const TypeInfo, nr_infos: c_int) {
    for i in 0..usize::try_from(nr_infos).unwrap() {
        unsafe {
            type_register_static(infos.add(i));
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_dynamic_cast(
    klass: *mut ObjectClass,
    typename: *const c_char,
) -> *mut ObjectClass {
    unsafe { cast::class_dynamic_cast(klass, typename) }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_dynamic_cast_assert(
    klass: *mut ObjectClass,
    typename: *const c_char,
    file: *const c_char,
    line: c_int,
    func: *const c_char,
) -> *mut ObjectClass {
    unsafe { cast::class_dynamic_cast_assert(klass, typename, file, line, func) }
}

#[no_mangle]
pub unsafe extern "C" fn object_dynamic_cast(
    obj: *mut Object,
    typename: *const c_char,
) -> *mut Object {
    unsafe { cast::object_dynamic_cast(obj, typename) }
}

#[no_mangle]
pub unsafe extern "C" fn object_dynamic_cast_assert(
    obj: *mut Object,
    typename: *const c_char,
    file: *const c_char,
    line: c_int,
    func: *const c_char,
) -> *mut Object {
    unsafe { cast::object_dynamic_cast_assert(obj, typename, file, line, func) }
}

#[no_mangle]
pub unsafe extern "C" fn object_get_typename(obj: *const Object) -> *const c_char {
    unsafe { types::class_name((*obj).class) }
}

#[no_mangle]
pub unsafe extern "C" fn object_get_class(obj: *mut Object) -> *mut ObjectClass {
    unsafe { (*obj).class }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_is_abstract(klass: *mut ObjectClass) -> bool {
    unsafe { type_of(klass) }.is_abstract()
}

#[no_mangle]
pub unsafe extern "C" fn object_class_is_secure(klass: *mut ObjectClass) -> bool {
    unsafe { type_of(klass) }.is_secure()
}

#[no_mangle]
pub unsafe extern "C" fn object_class_get_name(klass: *mut ObjectClass) -> *const c_char {
    unsafe { types::class_name(klass) }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_by_name(typename: *const c_char) -> *mut ObjectClass {
    match unsafe { opt_cstr(typename) } {
        Some(name) => types::class_by_name(name),
        None => ptr::null_mut(),
    }
}

#[no_mangle]
pub unsafe extern "C" fn module_object_class_by_name(typename: *const c_char) -> *mut ObjectClass {
    let Some(name) = (unsafe { opt_cstr(typename) }) else {
        return ptr::null_mut();
    };
    unsafe { types::lookup_or_load(name, ptr::null_mut()) }.map_or(ptr::null_mut(), TypeDesc::class)
}

#[no_mangle]
pub unsafe extern "C" fn object_class_get_parent(klass: *mut ObjectClass) -> *mut ObjectClass {
    unsafe { types::class_parent(klass) }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_foreach(
    func: Option<unsafe extern "C" fn(klass: *mut ObjectClass, opaque: *mut c_void)>,
    implements_type: *const c_char,
    include_abstract: bool,
    opaque: *mut c_void,
) {
    let func = func.unwrap();
    let implements = unsafe { opt_cstr(implements_type) };
    types::foreach_class(implements, include_abstract, |k| unsafe { func(k, opaque) });
}

#[no_mangle]
pub unsafe extern "C" fn object_class_get_list(
    implements_type: *const c_char,
    include_abstract: bool,
) -> *mut GSList {
    let mut list = ptr::null_mut();
    let implements = unsafe { opt_cstr(implements_type) };
    types::foreach_class(implements, include_abstract, |k| {
        list = unsafe { glib_sys::g_slist_prepend(list, k.cast()) };
    });
    list
}

unsafe extern "C" fn class_cmp(a: *const c_void, b: *const c_void, _data: *mut c_void) -> c_int {
    unsafe {
        glib_sys::g_ascii_strcasecmp(types::class_name(a.cast()), types::class_name(b.cast()))
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_get_list_sorted(
    implements_type: *const c_char,
    include_abstract: bool,
) -> *mut GSList {
    unsafe {
        glib_sys::g_slist_sort_with_data(
            object_class_get_list(implements_type, include_abstract),
            Some(class_cmp),
            ptr::null_mut(),
        )
    }
}

// Objects

#[no_mangle]
pub unsafe extern "C" fn object_initialize(
    data: *mut c_void,
    size: usize,
    typename: *const c_char,
) {
    unsafe {
        object::object_initialize(data, size, s(typename));
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_new_with_class(klass: *mut ObjectClass) -> *mut Object {
    object::object_new_with_type(unsafe { type_of(klass) })
}

#[no_mangle]
pub unsafe extern "C" fn object_new(typename: *const c_char) -> *mut Object {
    object::object_new(unsafe { s(typename) })
}

type SetPropsFn = Option<unsafe extern "C" fn(*mut Object, *mut c_void, *mut *mut Error) -> bool>;

#[no_mangle]
pub unsafe extern "C" fn object_new_with_props_helper(
    typename: *const c_char,
    parent: *mut Object,
    id: *const c_char,
    props: *mut c_void,
    set_props: SetPropsFn,
    errp: *mut *mut Error,
) -> *mut Object {
    let mut local_err: *mut Error = ptr::null_mut();
    let errp = if errp.is_null() {
        ptr::addr_of_mut!(local_err)
    } else {
        errp
    };
    let typename = unsafe { s(typename) };

    assert!((!id.is_null() && !parent.is_null()) || (id.is_null() && parent.is_null()));

    if !id.is_null() && !unsafe { id_wellformed(id) } {
        unsafe {
            sys::error_setg(errp, "Parameter 'id' expects an identifier");
            error_append_hint(
                errp,
                c"Identifiers consist of letters, digits, '-', '.', '_', starting with a letter.\n"
                    .as_ptr(),
            );
        }
        return ptr::null_mut();
    }

    let klass = unsafe { module_object_class_by_name(typename.as_ptr()) };
    if klass.is_null() {
        unsafe {
            sys::error_setg(
                errp,
                &format!("invalid object type: {}", typename.to_string_lossy()),
            );
        }
        return ptr::null_mut();
    }

    if unsafe { object_class_is_abstract(klass) } {
        unsafe {
            sys::error_setg(
                errp,
                &format!("object type '{}' is abstract", typename.to_string_lossy()),
            );
        }
        return ptr::null_mut();
    }

    let obj = unsafe { object_new_with_class(klass) };
    let set_props = set_props.unwrap();
    if !unsafe { set_props(obj, props, errp) } {
        unsafe { object_unref(obj.cast()) };
        return ptr::null_mut();
    }

    if !id.is_null() {
        unsafe { object_property_try_add_child(parent, id, obj, errp) };
        if !unsafe { *errp }.is_null() {
            unsafe { object_unref(obj.cast()) };
            return ptr::null_mut();
        }
    }

    let uc = unsafe { object_dynamic_cast(obj, c"user-creatable".as_ptr()) };
    if !uc.is_null() && !unsafe { user_creatable_complete(uc.cast(), errp) } {
        if !id.is_null() {
            unsafe { object_unparent(obj) };
        }
        unsafe { object_unref(obj.cast()) };
        return ptr::null_mut();
    }

    obj
}

struct QDictProps {
    props: *const QDict,
    v: *mut Visitor,
}

unsafe extern "C" fn set_qdict_props(
    obj: *mut Object,
    props: *mut c_void,
    errp: *mut *mut Error,
) -> bool {
    let data = unsafe { &*(props as *const QDictProps) };
    unsafe { object_set_props_from_qdict(obj, data.props, data.v, errp) }
}

#[no_mangle]
pub unsafe extern "C" fn object_new_with_props_from_qdict(
    typename: *const c_char,
    parent: *mut Object,
    id: *const c_char,
    props: *const QDict,
    v: *mut Visitor,
    errp: *mut *mut Error,
) -> *mut Object {
    assert!(!parent.is_null());
    assert!(!id.is_null());
    let mut data = QDictProps { props, v };
    let obj = unsafe {
        object_new_with_props_helper(
            typename,
            parent,
            id,
            (&raw mut data).cast(),
            Some(set_qdict_props),
            errp,
        )
    };
    if !obj.is_null() {
        unsafe { object_unref(obj.cast()) };
    }
    obj
}

#[no_mangle]
pub unsafe extern "C" fn object_new_with_props_from_qdict_parentless(
    typename: *const c_char,
    props: *const QDict,
    v: *mut Visitor,
    errp: *mut *mut Error,
) -> *mut Object {
    let mut data = QDictProps { props, v };
    unsafe {
        object_new_with_props_helper(
            typename,
            ptr::null_mut(),
            ptr::null(),
            (&raw mut data).cast(),
            Some(set_qdict_props),
            errp,
        )
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_initialize_child_with_props_helper(
    parentobj: *mut Object,
    propname: *const c_char,
    childobj: *mut c_void,
    size: usize,
    type_: *const c_char,
    props: *mut c_void,
    set_props: SetPropsFn,
    errp: *mut *mut Error,
) -> bool {
    let mut local_err: *mut Error = ptr::null_mut();
    let errp = if errp.is_null() {
        ptr::addr_of_mut!(local_err)
    } else {
        errp
    };
    let set_props = set_props.unwrap();

    unsafe { object_initialize(childobj, size, type_) };
    let obj = childobj.cast::<Object>();
    let mut ok = false;

    if unsafe { set_props(obj, props, errp) } {
        unsafe {
            object_property_try_add_child(
                parentobj,
                s(propname).as_ptr(),
                obj,
                &raw mut util_sys::error_abort,
            );
        }

        let uc = unsafe { object_dynamic_cast(obj, c"user-creatable".as_ptr()) };
        if uc.is_null() || unsafe { user_creatable_complete(uc.cast(), errp) } {
            ok = true;
        } else {
            unsafe { object_unparent(obj) };
        }
    }

    unsafe { object_unref(obj.cast()) };
    ok
}

unsafe extern "C" fn no_props(
    _obj: *mut Object,
    _props: *mut c_void,
    _errp: *mut *mut Error,
) -> bool {
    true
}

#[no_mangle]
pub unsafe extern "C" fn object_initialize_child_internal(
    parent: *mut Object,
    propname: *const c_char,
    child: *mut c_void,
    size: usize,
    type_: *const c_char,
) {
    unsafe {
        object_initialize_child_with_props_helper(
            parent,
            propname,
            child,
            size,
            type_,
            ptr::null_mut(),
            Some(no_props),
            &raw mut util_sys::error_abort,
        );
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_ref(obj: *mut c_void) -> *mut Object {
    unsafe { object::object_ref(obj.cast()) }
}

#[no_mangle]
pub unsafe extern "C" fn object_unref(obj: *mut c_void) {
    unsafe {
        object::object_unref(obj.cast());
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_unparent(obj: *mut Object) {
    unsafe {
        property::object_unparent(obj);
    }
}

type ChildFn = Option<unsafe extern "C" fn(child: *mut Object, opaque: *mut c_void) -> c_int>;

#[no_mangle]
pub unsafe extern "C" fn object_child_foreach(
    obj: *mut Object,
    func: ChildFn,
    opaque: *mut c_void,
) -> c_int {
    let func = func.unwrap();
    unsafe { object::child_foreach(obj, false, &mut |c| func(c, opaque)) }
}

#[no_mangle]
pub unsafe extern "C" fn object_child_foreach_recursive(
    obj: *mut Object,
    func: ChildFn,
    opaque: *mut c_void,
) -> c_int {
    let func = func.unwrap();
    unsafe { object::child_foreach(obj, true, &mut |c| func(c, opaque)) }
}

// Properties

#[no_mangle]
pub unsafe extern "C" fn object_property_try_add(
    obj: *mut Object,
    name: *const c_char,
    type_: *const c_char,
    qapi_type: *const QAPITypeInfo,
    get: ObjectPropertyAccessor,
    set: ObjectPropertyAccessor,
    release: ObjectPropertyRelease,
    opaque: *mut c_void,
    errp: *mut *mut Error,
) -> *mut ObjectProperty {
    unsafe {
        property::object_property_try_add(
            obj,
            s(name),
            type_,
            qapi_type,
            get,
            set,
            release,
            opaque,
            errp,
        )
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_add(
    obj: *mut Object,
    name: *const c_char,
    type_: *const c_char,
    qapi_type: *const QAPITypeInfo,
    get: ObjectPropertyAccessor,
    set: ObjectPropertyAccessor,
    release: ObjectPropertyRelease,
    opaque: *mut c_void,
) -> *mut ObjectProperty {
    unsafe {
        property::object_property_try_add(
            obj,
            s(name),
            type_,
            qapi_type,
            get,
            set,
            release,
            opaque,
            &raw mut util_sys::error_abort,
        )
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_property_add(
    klass: *mut ObjectClass,
    name: *const c_char,
    type_: *const c_char,
    qapi_type: *const QAPITypeInfo,
    get: ObjectPropertyAccessor,
    set: ObjectPropertyAccessor,
    release: ObjectPropertyRelease,
    opaque: *mut c_void,
) -> *mut ObjectProperty {
    unsafe {
        property::object_class_property_add(
            klass,
            s(name),
            type_,
            qapi_type,
            get,
            set,
            release,
            opaque,
        )
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_find(
    obj: *mut Object,
    name: *const c_char,
) -> *mut ObjectProperty {
    unsafe { property::object_property_find(obj, s(name)) }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_find_err(
    obj: *mut Object,
    name: *const c_char,
    errp: *mut *mut Error,
) -> *mut ObjectProperty {
    unsafe { property::object_property_find_err(obj, s(name), errp) }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_property_find(
    klass: *mut ObjectClass,
    name: *const c_char,
) -> *mut ObjectProperty {
    unsafe { property::object_class_property_find(klass, s(name)) }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_property_find_err(
    klass: *mut ObjectClass,
    name: *const c_char,
    errp: *mut *mut Error,
) -> *mut ObjectProperty {
    unsafe { property::object_class_property_find_err(klass, s(name), errp) }
}

// The iterator state lives in the caller's ObjectPropertyIterator.
const _: () = assert!(size_of::<PropertyIter>() <= size_of::<ObjectPropertyIterator>());
const _: () = assert!(align_of::<PropertyIter>() <= align_of::<ObjectPropertyIterator>());

#[no_mangle]
pub unsafe extern "C" fn object_property_iter_init(
    iter: *mut ObjectPropertyIterator,
    obj: *mut Object,
) {
    unsafe {
        iter.cast::<PropertyIter>().write(PropertyIter::new(obj));
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_property_iter_init(
    iter: *mut ObjectPropertyIterator,
    klass: *mut ObjectClass,
) {
    unsafe {
        iter.cast::<PropertyIter>()
            .write(PropertyIter::new_class(klass));
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_iter_next(
    iter: *mut ObjectPropertyIterator,
) -> *mut ObjectProperty {
    unsafe { &mut *iter.cast::<PropertyIter>() }
        .next()
        .unwrap_or(ptr::null_mut())
}

#[no_mangle]
pub unsafe extern "C" fn object_property_del(obj: *mut Object, name: *const c_char) {
    unsafe {
        property::object_property_del(obj, s(name));
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_get(
    obj: *mut Object,
    name: *const c_char,
    v: *mut Visitor,
    errp: *mut *mut Error,
) -> bool {
    unsafe { property::object_property_get(obj, s(name), v, errp) }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_set(
    obj: *mut Object,
    name: *const c_char,
    v: *mut Visitor,
    errp: *mut *mut Error,
) -> bool {
    unsafe { property::object_property_set(obj, s(name), v, errp) }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_get_type(
    obj: *mut Object,
    name: *const c_char,
    errp: *mut *mut Error,
) -> *const c_char {
    let prop = unsafe { property::object_property_find_err(obj, s(name), errp) };
    if prop.is_null() {
        ptr::null()
    } else {
        unsafe { (*prop).type_ }
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_set_description(
    obj: *mut Object,
    name: *const c_char,
    description: *const c_char,
) {
    unsafe {
        property::object_property_set_description(obj, s(name), description);
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_property_set_description(
    klass: *mut ObjectClass,
    name: *const c_char,
    description: *const c_char,
) {
    unsafe {
        property::object_class_property_set_description(klass, s(name), description);
    }
}

// Children and links

#[no_mangle]
pub unsafe extern "C" fn object_property_try_add_child(
    obj: *mut Object,
    name: *const c_char,
    child: *mut Object,
    errp: *mut *mut Error,
) -> *mut ObjectProperty {
    unsafe { property::object_property_try_add_child(obj, s(name), child, errp) }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_add_child(
    obj: *mut Object,
    name: *const c_char,
    child: *mut Object,
) -> *mut ObjectProperty {
    unsafe {
        property::object_property_try_add_child(obj, s(name), child, &raw mut util_sys::error_abort)
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_add_new_container(
    obj: *mut Object,
    name: *const c_char,
) -> *mut Object {
    unsafe { path::add_new_container(obj, s(name)) }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_allow_set_link(
    obj: *const Object,
    name: *const c_char,
    val: *mut Object,
    errp: *mut *mut Error,
) {
    unsafe {
        property::object_property_allow_set_link(obj, name, val, errp);
    }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_add_link(
    obj: *mut Object,
    name: *const c_char,
    type_: *const c_char,
    targetp: *mut *mut Object,
    check: Option<LinkCheckFn>,
    flags: ObjectPropertyLinkFlags,
) -> *mut ObjectProperty {
    unsafe { property::object_property_add_link(obj, s(name), s(type_), targetp, check, flags) }
}

#[no_mangle]
pub unsafe extern "C" fn object_class_property_add_link(
    oc: *mut ObjectClass,
    name: *const c_char,
    type_: *const c_char,
    offset: isize,
    check: Option<LinkCheckFn>,
    flags: ObjectPropertyLinkFlags,
) -> *mut ObjectProperty {
    unsafe { property::object_class_property_add_link(oc, s(name), s(type_), offset, check, flags) }
}

#[no_mangle]
pub unsafe extern "C" fn object_property_add_const_link(
    obj: *mut Object,
    name: *const c_char,
    target: *mut Object,
) -> *mut ObjectProperty {
    unsafe { property::object_property_add_const_link(obj, s(name), target) }
}

// The composition tree

#[no_mangle]
pub extern "C" fn object_get_root() -> *mut Object {
    path::object_get_root()
}

#[no_mangle]
pub extern "C" fn object_get_internal_root() -> *mut Object {
    path::object_get_internal_root()
}

#[no_mangle]
pub extern "C" fn qom_root_destroy() {
    path::destroy_roots();
}

#[no_mangle]
pub unsafe extern "C" fn object_get_canonical_path_component(obj: *const Object) -> *const c_char {
    unsafe { property::canonical_path_component(obj) }.map_or(ptr::null(), CStr::as_ptr)
}

#[no_mangle]
pub unsafe extern "C" fn object_get_canonical_path(obj: *const Object) -> *mut c_char {
    unsafe { path::canonical_path(obj) }.map_or(ptr::null_mut(), |p| g_strdup(&p))
}

#[no_mangle]
pub unsafe extern "C" fn object_resolve_path_component(
    parent: *mut Object,
    part: *const c_char,
) -> *mut Object {
    unsafe { path::resolve_path_component(parent, s(part)) }
}

#[no_mangle]
pub unsafe extern "C" fn object_resolve_path_type(
    path: *const c_char,
    typename: *const c_char,
    ambiguous: *mut bool,
) -> *mut Object {
    unsafe { path::resolve_path_type(s(path), s(typename), ambiguous.as_mut()) }
}

#[no_mangle]
pub unsafe extern "C" fn object_resolve_path(
    path: *const c_char,
    ambiguous: *mut bool,
) -> *mut Object {
    unsafe { path::resolve_path_type(s(path), types::TYPE_OBJECT, ambiguous.as_mut()) }
}

#[no_mangle]
pub unsafe extern "C" fn object_resolve_path_at(
    parent: *mut Object,
    path: *const c_char,
) -> *mut Object {
    unsafe { path::resolve_path_at(parent, s(path)) }
}

#[no_mangle]
pub unsafe extern "C" fn object_resolve_and_typecheck(
    path: *const c_char,
    name: *const c_char,
    target_type: *const c_char,
    errp: *mut *mut Error,
) -> *mut Object {
    unsafe { path::resolve_and_typecheck(s(path), s(name), s(target_type), errp) }
}
