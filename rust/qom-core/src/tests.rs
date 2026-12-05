// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Tests of the core, written after tests/unit/check-qom-lifecycle.c.
//! Each test registers types of its own, and logs to a thread-local log,
//! so that tests can run in parallel.

use std::{
    alloc::{alloc, dealloc, Layout},
    cell::RefCell,
    ffi::{c_char, c_void, CStr},
    mem::{align_of, size_of},
    ptr,
    sync::{
        atomic::{AtomicUsize, Ordering},
        Once,
    },
};

use crate::{
    cast::{class_dynamic_cast, object_dynamic_cast},
    object::{object_new, object_ref, object_unref},
    path::{canonical_path, object_get_root, resolve_path_type, TYPE_CONTAINER},
    property::{
        link_set_target, object_class_property_add, object_property_add_link, object_property_del,
        object_property_find, object_property_try_add, object_property_try_add_child,
        object_unparent, PropertyIter,
    },
    sys::{
        cstr, Error, InterfaceClass, InterfaceInfo, Object, ObjectClass, ObjectProperty, TypeInfo,
        OBJ_PROP_LINK_STRONG,
    },
    types::{class_by_name, register, register_with_allocator, type_of},
    Child, IsObject, Ref,
};

thread_local! {
    static LOG: RefCell<Vec<String>> = const { RefCell::new(Vec::new()) };
}

fn log(s: impl Into<String>) {
    LOG.with(|l| l.borrow_mut().push(s.into()));
}

/// The order in which C iterates a property table holding `names`, added
/// in that order: that of a `GHashTable` of strings.
fn hash_order<'a>(names: &[&'a str]) -> Vec<&'a str> {
    let keys: Vec<std::ffi::CString> = names
        .iter()
        .map(|n| std::ffi::CString::new(*n).unwrap())
        .collect();
    let mut order = Vec::new();
    // SAFETY: the keys outlive the table
    unsafe {
        let table =
            glib_sys::g_hash_table_new(Some(glib_sys::g_str_hash), Some(glib_sys::g_str_equal));
        for (i, k) in keys.iter().enumerate() {
            glib_sys::g_hash_table_insert(
                table,
                k.as_ptr().cast_mut().cast(),
                ptr::without_provenance_mut(i + 1),
            );
        }
        let mut iter = std::mem::MaybeUninit::uninit();
        let mut value = ptr::null_mut();
        glib_sys::g_hash_table_iter_init(iter.as_mut_ptr(), table);
        while glib_sys::g_hash_table_iter_next(iter.as_mut_ptr(), ptr::null_mut(), &mut value) != 0
        {
            order.push(names[value.addr() - 1]);
        }
        glib_sys::g_hash_table_unref(table);
    }
    order
}

fn take_log() -> String {
    LOG.with(|l| l.borrow_mut().drain(..).collect::<Vec<_>>().join(" "))
}

fn typename(obj: *const Object) -> String {
    // SAFETY: obj is valid in the callbacks
    unsafe { type_of((*obj).class) }
        .name()
        .to_str()
        .unwrap()
        .to_owned()
}

fn class_name(class: *const ObjectClass) -> String {
    // SAFETY: valid in the callbacks
    unsafe { type_of(class) }
        .name()
        .to_str()
        .unwrap()
        .to_owned()
}

macro_rules! instance_logger {
    ($fname:ident, $label:literal) => {
        unsafe extern "C" fn $fname(obj: *mut Object) {
            log(format!(concat!($label, "({})"), typename(obj)));
        }
    };
}

instance_logger!(log_init_b, "init-b");
instance_logger!(log_init_c, "init-c");
instance_logger!(log_post_a, "post-a");
instance_logger!(log_post_c, "post-c");
instance_logger!(log_fin_a, "fin-a");
instance_logger!(log_fin_b, "fin-b");
instance_logger!(log_fin_c, "fin-c");
instance_logger!(log_unparent, "unparent");

unsafe extern "C" fn log_class_init(class: *mut ObjectClass, _data: *const c_void) {
    log(format!("class({})", class_name(class)));
}

unsafe extern "C" fn log_base_init(class: *mut ObjectClass, _data: *const c_void) {
    log(format!("base({})", class_name(class)));
}

unsafe extern "C" fn class_init_unparent(class: *mut ObjectClass, _data: *const c_void) {
    unsafe {
        (*class).unparent = Some(log_unparent);
    }
}

#[repr(C)]
struct TestObj {
    parent_obj: Object,
    val: u32,
    val_at_init: u32,
    strong: *mut Object,
    weak: *mut Object,
}

// SAFETY: repr(C) with Object first
unsafe impl IsObject for TestObj {}

#[repr(C)]
struct Embedding {
    parent_obj: Object,
    child: Child<Object>,
}

// SAFETY: repr(C) with Object first
unsafe impl IsObject for Embedding {}

/// Register `info`, with `name` and `parent` filled in.
fn reg(name: &'static CStr, parent: &'static CStr, info: TypeInfo) {
    let info = TypeInfo {
        name: name.as_ptr(),
        parent: parent.as_ptr(),
        ..info
    };
    // SAFETY: the strings are static
    unsafe { register(&info) }.unwrap();
}

/// A plain object type named `name`, logging finalization.
fn reg_leaf(name: &'static CStr) {
    reg(
        name,
        c"object",
        TypeInfo {
            instance_size: size_of::<TestObj>(),
            instance_finalize: Some(log_fin_a),
            class_init: Some(class_init_unparent),
            ..Default::default()
        },
    );
}

fn reg_container() {
    static ONCE: Once = Once::new();
    ONCE.call_once(|| {
        reg(
            TYPE_CONTAINER,
            c"object",
            TypeInfo {
                instance_size: size_of::<Object>(),
                ..Default::default()
            },
        )
    });
}

unsafe fn get(obj: *mut Object) -> &'static mut TestObj {
    unsafe { &mut *obj.cast::<TestObj>() }
}

unsafe extern "C" fn record_val_at_init(obj: *mut Object) {
    log(format!("init-a({})", typename(obj)));
    unsafe {
        get(obj).val_at_init = get(obj).val;
    }
}

unsafe extern "C" fn default_val_42(obj: *mut Object, _prop: *mut ObjectProperty) {
    unsafe {
        get(obj).val = 42;
    }
}

thread_local! {
    static RELEASES: RefCell<Vec<String>> = const { RefCell::new(Vec::new()) };
}

unsafe extern "C" fn record_release(_obj: *mut Object, name: *const c_char, _opaque: *mut c_void) {
    let name = unsafe { cstr(name) }.to_str().unwrap().to_owned();
    RELEASES.with(|r| r.borrow_mut().push(name));
}

fn take_releases() -> Vec<String> {
    RELEASES.with(|r| r.borrow_mut().drain(..).collect())
}

unsafe extern "C" fn class_init_c(class: *mut ObjectClass, data: *const c_void) {
    unsafe {
        log_class_init(class, data);
        let op = object_class_property_add(
            class,
            c"val",
            c"uint32".as_ptr(),
            ptr::null(),
            None,
            None,
            None,
            ptr::null_mut(),
        );
        (*op).init = Some(default_val_42);
        object_class_property_add(
            class,
            c"counted",
            c"int".as_ptr(),
            ptr::null(),
            None,
            None,
            Some(record_release),
            ptr::null_mut(),
        );
    }
}

/// a <- b <- c, as in check-qom-lifecycle, under a prefix.
fn reg_abc(a: &'static CStr, b: &'static CStr, c: &'static CStr) {
    reg(
        a,
        c"object",
        TypeInfo {
            instance_size: size_of::<TestObj>(),
            instance_init: Some(record_val_at_init),
            instance_post_init: Some(log_post_a),
            instance_finalize: Some(log_fin_a),
            class_init: Some(log_class_init),
            class_base_init: Some(log_base_init),
            ..Default::default()
        },
    );
    reg(
        b,
        a,
        TypeInfo {
            instance_init: Some(log_init_b),
            instance_finalize: Some(log_fin_b),
            class_init: Some(log_class_init),
            ..Default::default()
        },
    );
    reg(
        c,
        b,
        TypeInfo {
            instance_init: Some(log_init_c),
            instance_post_init: Some(log_post_c),
            instance_finalize: Some(log_fin_c),
            class_init: Some(class_init_c),
            ..Default::default()
        },
    );
}

#[test]
fn class_init_order() {
    reg_abc(c"ci-a", c"ci-b", c"ci-c");
    take_log();
    class_by_name(c"ci-c");
    assert_eq!(
        take_log(),
        "class(ci-a) base(ci-b) class(ci-b) base(ci-c) class(ci-c)"
    );
    class_by_name(c"ci-c");
    assert_eq!(take_log(), "");
}

#[test]
fn instance_init_and_finalize_order() {
    reg_abc(c"ii-a", c"ii-b", c"ii-c");
    class_by_name(c"ii-c");
    take_log();
    let obj = Ref::new(c"ii-c");
    assert_eq!(
        take_log(),
        "init-a(ii-c) init-b(ii-c) init-c(ii-c) post-a(ii-c) post-c(ii-c)"
    );
    // SAFETY: an ii-c is a TestObj
    let o = unsafe { get(Ref::as_ptr(&obj)) };
    assert_eq!(o.val_at_init, 42, "class defaults precede instance_init");
    assert_eq!(Ref::refcount(&obj), 1);
    assert!(o.parent_obj.parent.is_null());

    drop(obj);
    assert_eq!(take_log(), "fin-c(ii-c) fin-b(ii-c) fin-a(ii-c)");
}

static ALLOCATED: AtomicUsize = AtomicUsize::new(0);
static FREED: AtomicUsize = AtomicUsize::new(0);

unsafe extern "C" fn alloc_test_obj() -> *mut c_void {
    let layout = Layout::from_size_align(size_of::<TestObj>(), align_of::<TestObj>()).unwrap();
    let p = unsafe { alloc(layout) };
    assert!(!p.is_null(), "out of memory");
    ALLOCATED.fetch_add(1, Ordering::SeqCst);
    p.cast()
}

unsafe extern "C" fn free_test_obj(p: *mut c_void) {
    let layout = Layout::from_size_align(size_of::<TestObj>(), align_of::<TestObj>()).unwrap();
    unsafe { dealloc(p.cast(), layout) };
    FREED.fetch_add(1, Ordering::SeqCst);
}

#[test]
fn rust_allocator_for_instances() {
    let info = TypeInfo {
        name: c"ra-object".as_ptr(),
        parent: c"object".as_ptr(),
        instance_size: size_of::<TestObj>(),
        instance_align: align_of::<TestObj>(),
        instance_finalize: Some(log_fin_a),
        ..Default::default()
    };
    // SAFETY: the type info and allocator outlive the object
    unsafe {
        register_with_allocator(&info, Some(alloc_test_obj), Some(free_test_obj)).unwrap();
        let obj = object_new(c"ra-object");
        assert_eq!(ALLOCATED.load(Ordering::SeqCst), 1);
        object_unref(obj);
    }
    assert_eq!(FREED.load(Ordering::SeqCst), 1);
    take_log();
}

#[test]
fn class_property_release_once_per_instance() {
    reg_abc(c"cr-a", c"cr-b", c"cr-c");
    let a = Ref::new(c"cr-c");
    let b = Ref::new(c"cr-c");
    take_releases();
    drop(a);
    assert_eq!(take_releases(), ["counted"]);
    drop(b);
    assert_eq!(take_releases(), ["counted"]);
    take_log();
}

#[test]
fn instance_property_release() {
    reg_leaf(c"ir-leaf");
    let obj = Ref::new(c"ir-leaf");
    let o = Ref::as_ptr(&obj);
    unsafe {
        for name in [c"p1", c"p2"] {
            object_property_try_add(
                o,
                name,
                c"int".as_ptr(),
                ptr::null(),
                None,
                None,
                Some(record_release),
                ptr::null_mut(),
                ptr::null_mut(),
            );
        }
        object_property_del(o, c"p1");
        assert_eq!(take_releases(), ["p1"]);
        assert!(object_property_find(o, c"p1").is_null());
    }
    drop(obj);
    assert_eq!(take_releases(), ["p2"]);
    take_log();
}

unsafe extern "C" fn release_deletes_p2(
    obj: *mut Object,
    _name: *const c_char,
    _opaque: *mut c_void,
) {
    RELEASES.with(|r| r.borrow_mut().push("p1".into()));
    unsafe {
        object_property_del(obj, c"p2");
    }
}

/// A release may delete other properties.  Release does not remove a
/// property from the table, so one that was released already is released
/// again when deleted, as in C.
#[test]
fn release_changes_table() {
    reg_leaf(c"rc-leaf");
    let obj = Ref::new(c"rc-leaf");
    let o = Ref::as_ptr(&obj);
    unsafe {
        object_property_try_add(
            o,
            c"p1",
            c"int".as_ptr(),
            ptr::null(),
            None,
            None,
            Some(release_deletes_p2),
            ptr::null_mut(),
            ptr::null_mut(),
        );
        object_property_try_add(
            o,
            c"p2",
            c"int".as_ptr(),
            ptr::null(),
            None,
            None,
            Some(record_release),
            ptr::null_mut(),
            ptr::null_mut(),
        );
    }
    take_releases();
    drop(obj);
    let expected: &[&str] = if hash_order(&["p1", "p2"])[0] == "p1" {
        &["p1", "p2"]
    } else {
        &["p2", "p1", "p2"]
    };
    assert_eq!(take_releases(), expected);
    take_log();
}

#[test]
fn property_shadowing() {
    reg_abc(c"ps-a", c"ps-b", c"ps-c");
    let obj = Ref::new(c"ps-c");
    let mut err: *mut Error = ptr::null_mut();
    let op = unsafe {
        object_property_try_add(
            Ref::as_ptr(&obj),
            c"val",
            c"int".as_ptr(),
            ptr::null(),
            None,
            None,
            None,
            ptr::null_mut(),
            &mut err,
        )
    };
    assert!(op.is_null());
    assert!(!err.is_null());
    unsafe {
        util_sys::error_free(err);
    }
    drop(obj);
    take_log();
}

#[test]
fn property_auto_index() {
    reg_leaf(c"ai-leaf");
    let obj = Ref::new(c"ai-leaf");
    let o = Ref::as_ptr(&obj);
    let add = || unsafe {
        let op = object_property_try_add(
            o,
            c"p[*]",
            c"int".as_ptr(),
            ptr::null(),
            None,
            None,
            None,
            ptr::null_mut(),
            ptr::null_mut(),
        );
        cstr((*op).name).to_str().unwrap().to_owned()
    };
    assert_eq!([add(), add(), add()], ["p[0]", "p[1]", "p[2]"]);
    unsafe {
        object_property_del(o, c"p[1]");
    }
    assert_eq!(add(), "p[1]");
    drop(obj);
    take_log();
}

/// Children are unparented and finalized before the parent's
/// `instance_finalize`; an embedded child holds no reference of its own.
#[test]
fn children_finalized_first() {
    reg_leaf(c"cf-leaf");
    reg(
        c"cf-parent",
        c"object",
        TypeInfo {
            instance_size: size_of::<Embedding>(),
            instance_finalize: Some(log_fin_b),
            ..Default::default()
        },
    );
    reg(
        c"cf-embedded",
        c"object",
        TypeInfo {
            instance_size: size_of::<Object>(),
            instance_finalize: Some(log_fin_c),
            class_init: Some(class_init_unparent),
            ..Default::default()
        },
    );

    let parent = Ref::new(c"cf-parent");
    let p = Ref::as_ptr(&parent);
    let heap = Ref::new(c"cf-leaf");
    unsafe {
        object_property_try_add_child(p, c"heap", Ref::as_ptr(&heap), ptr::null_mut());
        assert_eq!(Ref::refcount(&heap), 2);
        assert_eq!((*Ref::as_ptr(&heap)).parent, p);
    }
    let heap_ptr = Ref::into_raw(heap);
    unsafe {
        object_unref(heap_ptr);
    }

    let embedding = unsafe { &mut *p.cast::<Embedding>() };
    unsafe {
        Child::init(&raw mut embedding.child, p, c"embedded", c"cf-embedded");
    }
    assert_eq!(embedding.child.ref_, 1);
    assert_eq!(embedding.child.parent, p);

    take_log();
    drop(parent);
    // The children go in the order of the table.
    let mut expected: Vec<&str> = hash_order(&["heap", "embedded"])
        .into_iter()
        .map(|c| match c {
            "heap" => "unparent(cf-leaf) fin-a(cf-leaf)",
            _ => "unparent(cf-embedded) fin-c(cf-embedded)",
        })
        .collect();
    expected.push("fin-b(cf-parent)");
    assert_eq!(take_log(), expected.join(" "));
}

/// A Child that is dropped while still alive aborts; a finalized one is
/// fine to drop.
#[test]
fn child_drop_after_finalize() {
    reg(
        c"cd-parent",
        c"object",
        TypeInfo {
            instance_size: size_of::<Embedding>(),
            ..Default::default()
        },
    );
    reg(
        c"cd-child",
        c"object",
        TypeInfo {
            instance_size: size_of::<Object>(),
            ..Default::default()
        },
    );
    // Owned by Rust, as a Rust device struct would own it
    let mut storage = Box::new(std::mem::MaybeUninit::<Embedding>::zeroed());
    let p = storage.as_mut_ptr();
    unsafe {
        crate::object::object_initialize(p.cast(), size_of::<Embedding>(), c"cd-parent");
        Child::init(&raw mut (*p).child, p.cast(), c"c", c"cd-child");
        object_unref(p.cast());
        // The parent is finalized; dropping its fields checks the child.
        ptr::drop_in_place(&raw mut (*p).child);
    }
}

#[test]
fn unparent() {
    reg_leaf(c"up-leaf");
    let parent = Ref::new(c"up-leaf");
    let child = Ref::new(c"up-leaf");
    unsafe {
        object_property_try_add_child(
            Ref::as_ptr(&parent),
            c"child",
            Ref::as_ptr(&child),
            ptr::null_mut(),
        );
        take_log();
        object_unparent(Ref::as_ptr(&child));
        assert!(child.parent.is_null());
        assert_eq!(Ref::refcount(&child), 1);
        assert!(object_property_find(Ref::as_ptr(&parent), c"child").is_null());
    }
    assert_eq!(take_log(), "unparent(up-leaf)");
    drop(child);
    drop(parent);
    take_log();
}

#[test]
fn link_refcount() {
    reg_leaf(c"lr-leaf");
    let obj = Ref::new(c"lr-leaf");
    let target = Ref::new(c"lr-leaf");
    let o = Ref::as_ptr(&obj);
    let t = Ref::as_ptr(&target);
    unsafe {
        let lo = get(o);
        let strong = object_property_add_link(
            o,
            c"strong",
            c"lr-leaf",
            &mut lo.strong,
            Some(crate::property::object_property_allow_set_link),
            OBJ_PROP_LINK_STRONG,
        );
        let weak = object_property_add_link(
            o,
            c"weak",
            c"lr-leaf",
            &mut lo.weak,
            Some(crate::property::object_property_allow_set_link),
            0,
        );
        assert_eq!(cstr((*strong).type_), c"link<lr-leaf>");

        assert!(link_set_target(o, weak, t, ptr::null_mut()));
        assert_eq!(lo.weak, t);
        assert_eq!(Ref::refcount(&target), 1);

        assert!(link_set_target(o, strong, t, ptr::null_mut()));
        assert_eq!(Ref::refcount(&target), 2);
        assert!(link_set_target(o, strong, ptr::null_mut(), ptr::null_mut()));
        assert_eq!(Ref::refcount(&target), 1);

        assert!(link_set_target(o, strong, t, ptr::null_mut()));
    }
    drop(obj);
    assert_eq!(
        Ref::refcount(&target),
        1,
        "finalizing the holder drops the link"
    );
    drop(target);
    take_log();
}

/// Interface casts return the class of the interface for the type, and
/// fail when ambiguous.
#[test]
fn interface_cast() {
    for (name, parent) in [
        (c"ic-if", c"interface"),
        (c"ic-j1", c"ic-if"),
        (c"ic-j2", c"ic-if"),
    ] {
        reg(
            name,
            parent,
            TypeInfo {
                class_size: size_of::<InterfaceClass>(),
                ..Default::default()
            },
        );
    }
    let one: [InterfaceInfo; 2] = [
        InterfaceInfo {
            type_: c"ic-if".as_ptr(),
        },
        InterfaceInfo { type_: ptr::null() },
    ];
    let both: [InterfaceInfo; 3] = [
        InterfaceInfo {
            type_: c"ic-j1".as_ptr(),
        },
        InterfaceInfo {
            type_: c"ic-j2".as_ptr(),
        },
        InterfaceInfo { type_: ptr::null() },
    ];
    reg_leaf(c"ic-a");
    reg(
        c"ic-b",
        c"ic-a",
        TypeInfo {
            interfaces: one.as_ptr(),
            ..Default::default()
        },
    );
    reg(c"ic-c", c"ic-b", TypeInfo::default());
    reg(
        c"ic-d",
        c"ic-a",
        TypeInfo {
            interfaces: both.as_ptr(),
            ..Default::default()
        },
    );

    let a = class_by_name(c"ic-a");
    let b = class_by_name(c"ic-b");
    let c = class_by_name(c"ic-c");
    let d = class_by_name(c"ic-d");
    unsafe {
        let bi = class_dynamic_cast(b, c"ic-if".as_ptr());
        let ci = class_dynamic_cast(c, c"ic-if".as_ptr());
        assert!(!bi.is_null() && !ci.is_null());
        assert!(bi != b && ci != c && bi != ci);
        assert_eq!(type_of(ci).name(), c"ic-c::ic-if");
        let iface = (*ci.cast::<InterfaceClass>()).interface_type;
        assert_eq!((*iface.cast::<crate::TypeDesc>()).name(), c"ic-if");
        assert!(class_dynamic_cast(a, c"ic-if".as_ptr()).is_null());
        assert_eq!(class_dynamic_cast(c, c"ic-a".as_ptr()), c);
        assert!(class_dynamic_cast(a, c"ic-c".as_ptr()).is_null());
        assert!(class_dynamic_cast(a, c"no-such-type".as_ptr()).is_null());

        // ic-d implements ic-if twice, through ic-j1 and ic-j2
        assert!(!class_dynamic_cast(d, c"ic-j1".as_ptr()).is_null());
        assert!(class_dynamic_cast(d, c"ic-if".as_ptr()).is_null());

        let obj = object_new(c"ic-c");
        assert_eq!(object_dynamic_cast(obj, c"ic-if".as_ptr()), obj);
        object_unref(obj);
    }
    take_log();
}

/// Instance properties come first, then class properties from the type up
/// to the root; each table in the order of a `GHashTable`.
#[test]
fn property_iteration_order() {
    reg_abc(c"io-a", c"io-b", c"io-c");
    let obj = Ref::new(c"io-c");
    let o = Ref::as_ptr(&obj);
    unsafe {
        object_property_try_add(
            o,
            c"inst",
            c"int".as_ptr(),
            ptr::null(),
            None,
            None,
            None,
            ptr::null_mut(),
            ptr::null_mut(),
        );
        let names: Vec<String> = PropertyIter::new(o)
            .map(|p| cstr((*p).name).to_str().unwrap().to_owned())
            .collect();
        let mut expected = vec!["inst"];
        expected.extend(hash_order(&["val", "counted"]));
        expected.push("type");
        assert_eq!(names, expected);
    }
    drop(obj);
    take_releases();
    take_log();
}

unsafe extern "C" fn class_init_reentrant(class: *mut ObjectClass, _data: *const c_void) {
    // The class being initialized is returned as is.
    assert_eq!(class_by_name(c"re-self"), class);
    // Other classes get initialized.
    assert!(!class_by_name(c"re-other").is_null());
    log("class(re-self)");
}

#[test]
fn reentrant_class_init() {
    reg_leaf(c"re-other");
    reg(
        c"re-self",
        c"object",
        TypeInfo {
            instance_size: size_of::<Object>(),
            class_init: Some(class_init_reentrant),
            ..Default::default()
        },
    );
    take_log();
    class_by_name(c"re-self");
    assert_eq!(take_log(), "class(re-self)");
}

#[test]
fn ref_counting() {
    reg_leaf(c"rf-leaf");
    let a = Ref::new(c"rf-leaf");
    let b = a.clone();
    assert_eq!(Ref::refcount(&a), 2);
    // C references count too
    unsafe {
        object_ref(Ref::as_ptr(&a));
    }
    assert_eq!(Ref::refcount(&b), 3);
    unsafe {
        object_unref(Ref::as_ptr(&a));
    }
    drop(a);
    take_log();
    drop(b);
    assert_eq!(take_log(), "fin-a(rf-leaf)");
}

/// The tree under the root, canonical paths and partial path resolution.
#[test]
fn paths() {
    reg_container();
    reg_leaf(c"pa-leaf");
    let root = object_get_root();
    unsafe {
        let objects = object_property_find(root, c"objects");
        assert!(!objects.is_null());
        let objects = (*objects).opaque.cast::<Object>();
        assert_eq!(canonical_path(objects).unwrap().as_c_str(), c"/objects");

        let x = Ref::new(c"pa-leaf");
        object_property_try_add_child(objects, c"pa-x", Ref::as_ptr(&x), ptr::null_mut());
        assert_eq!(
            canonical_path(Ref::as_ptr(&x)).unwrap().as_c_str(),
            c"/objects/pa-x"
        );
        assert_eq!(
            resolve_path_type(c"/objects/pa-x", c"object", None),
            Ref::as_ptr(&x)
        );
        assert_eq!(resolve_path_type(c"pa-x", c"object", None), Ref::as_ptr(&x));
        assert_eq!(resolve_path_type(c"", c"pa-leaf", None), Ref::as_ptr(&x));

        let y = Ref::new(c"pa-leaf");
        object_property_try_add_child(objects, c"pa-y", Ref::as_ptr(&y), ptr::null_mut());
        let mut ambiguous = false;
        assert!(resolve_path_type(c"", c"pa-leaf", Some(&mut ambiguous)).is_null());
        assert!(ambiguous);

        let loose = Ref::new(c"pa-leaf");
        assert!(canonical_path(Ref::as_ptr(&loose)).is_none());

        object_unparent(Ref::as_ptr(&x));
        object_unparent(Ref::as_ptr(&y));
    }
    take_log();
}

/// Children are visited in the order of a `GHashTable`, which boards make
/// guest-visible, such as in ACPI tables.
#[test]
fn child_order() {
    reg_leaf(c"co-leaf");
    let parent = Ref::new(c"co-leaf");
    let p = Ref::as_ptr(&parent);
    let names: Vec<String> = (0..24).map(|i| format!("child{i}")).collect();
    let cnames: Vec<std::ffi::CString> = names
        .iter()
        .map(|n| std::ffi::CString::new(n.as_str()).unwrap())
        .collect();
    unsafe {
        for n in &cnames {
            let child = object_new(c"co-leaf");
            object_property_try_add_child(p, n, child, ptr::null_mut());
            object_unref(child);
        }
        for n in &cnames[3..9] {
            object_property_del(p, n);
        }
    }
    let mut kept: Vec<&str> = names.iter().map(String::as_str).collect();
    let deleted: Vec<&str> = kept.drain(3..9).collect();
    // Replay the same insertions and deletions on a plain table.
    let mut expected = Vec::new();
    unsafe {
        let table =
            glib_sys::g_hash_table_new(Some(glib_sys::g_str_hash), Some(glib_sys::g_str_equal));
        for n in &cnames {
            glib_sys::g_hash_table_insert(
                table,
                n.as_ptr().cast_mut().cast(),
                n.as_ptr().cast_mut().cast(),
            );
        }
        for n in &cnames[3..9] {
            glib_sys::g_hash_table_remove(table, n.as_ptr().cast());
        }
        let mut iter = std::mem::MaybeUninit::uninit();
        let mut value = ptr::null_mut();
        glib_sys::g_hash_table_iter_init(iter.as_mut_ptr(), table);
        while glib_sys::g_hash_table_iter_next(iter.as_mut_ptr(), ptr::null_mut(), &mut value) != 0
        {
            expected.push(cstr(value.cast()).to_str().unwrap().to_owned());
        }
        glib_sys::g_hash_table_unref(table);
    }
    assert_eq!(expected.len(), kept.len());
    assert!(deleted.iter().all(|d| !expected.iter().any(|e| e == d)));

    let mut visited = Vec::new();
    unsafe {
        crate::object::child_foreach(p, false, &mut |child| {
            visited.push(canonical_name(child));
            0
        });
    }
    assert_eq!(visited, expected);
    drop(parent);
    take_log();
}

fn canonical_name(child: *mut Object) -> String {
    // SAFETY: child is a valid child
    unsafe { crate::property::canonical_path_component(child) }
        .unwrap()
        .to_str()
        .unwrap()
        .to_owned()
}
