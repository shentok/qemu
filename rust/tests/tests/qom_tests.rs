// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Tests of the ownership types of the qom crate, `Ref<T>` and `Child<T>`.

use std::{
    ffi::{CStr, CString},
    sync::{Mutex, Once},
};

use common::uninit_field_mut;
use qom::{bindings, prelude::*, ObjectClass};

static LOG: Mutex<Vec<&'static str>> = Mutex::new(Vec::new());

fn log(s: &'static str) {
    LOG.lock().unwrap().push(s);
}

fn take_log() -> Vec<&'static str> {
    std::mem::take(&mut *LOG.lock().unwrap())
}

#[repr(C)]
struct Leaf {
    parent: ParentField<Object>,
    enabled: bool,
}

qom_isa!(Leaf: Object);

// SAFETY: Leaf is repr(C) and starts with its parent
unsafe impl ObjectType for Leaf {
    type Class = ObjectClass;
    const TYPE_NAME: &'static CStr = c"rust-qom-test-leaf";
}

unsafe extern "C" fn get_enabled(
    obj: *mut bindings::Object,
    _errp: *mut *mut util::bindings::Error,
) -> bool {
    // SAFETY: the property is only installed on Leaf
    unsafe { (*(obj as *mut Leaf)).enabled }
}

unsafe extern "C" fn set_enabled(
    obj: *mut bindings::Object,
    value: bool,
    _errp: *mut *mut util::bindings::Error,
) {
    // SAFETY: the property is only installed on Leaf
    unsafe {
        (*(obj as *mut Leaf)).enabled = value;
    }
}

impl ObjectImpl for Leaf {
    type ParentType = Object;
    const CLASS_INIT: fn(&mut ObjectClass) = |klass| {
        // SAFETY: klass is the class being initialized
        unsafe {
            bindings::object_class_property_add_bool(
                klass,
                c"enabled".as_ptr(),
                Some(get_enabled),
                Some(set_enabled),
            );
        }
    };
}

impl Drop for Leaf {
    fn drop(&mut self) {
        log("drop(leaf)");
    }
}

#[repr(C)]
struct Holder {
    parent: ParentField<Object>,
    leaf: Child<Leaf>,
}

qom_isa!(Holder: Object);

// SAFETY: Holder is repr(C) and starts with its parent
unsafe impl ObjectType for Holder {
    type Class = ObjectClass;
    const TYPE_NAME: &'static CStr = c"rust-qom-test-holder";
}

impl ObjectImpl for Holder {
    type ParentType = Object;
    const INSTANCE_INIT: Option<unsafe fn(ParentInit<Self>)> = Some(Self::init);
    const CLASS_INIT: fn(&mut ObjectClass) = |_| {};
}

impl Holder {
    unsafe fn init(mut this: ParentInit<Self>) {
        // SAFETY: called from instance_init
        unsafe {
            Child::init_with_props(
                &mut uninit_field_mut!(*this, leaf),
                "leaf",
                &[(c"enabled", c"on")],
            );
        }
    }
}

impl Drop for Holder {
    fn drop(&mut self) {
        log("drop(holder)");
    }
}

fn setup() {
    static INIT: Once = Once::new();
    bql::start_test();
    INIT.call_once(|| {
        // SAFETY: the type infos are static
        unsafe {
            bindings::type_register_static(&<Leaf as ObjectImpl>::TYPE_INFO);
            bindings::type_register_static(&<Holder as ObjectImpl>::TYPE_INFO);
        }
    });
    take_log();
}

fn refcount<T: ObjectType>(obj: &T) -> u32 {
    // SAFETY: the object is valid
    unsafe { (*obj.as_object_ptr()).ref_ }
}

fn object_ptr<T: ObjectType>(obj: &T) -> *mut bindings::Object {
    obj.as_object_ptr().cast_mut()
}

/// The embedded child is a child property of its parent, which holds the
/// only reference.
#[test]
fn child_is_a_property() {
    setup();
    let holder = Holder::new();
    let leaf: &Leaf = &holder.leaf;
    assert!(leaf.enabled);
    assert_eq!(refcount(leaf), 1);
    // SAFETY: both objects are valid
    unsafe {
        assert_eq!((*leaf.as_object_ptr()).parent, object_ptr(&*holder));
        let name = CStr::from_ptr(bindings::object_get_canonical_path_component(
            leaf.as_object_ptr(),
        ));
        assert_eq!(name, c"leaf");
        let found = bindings::object_resolve_path_component(
            object_ptr(&*holder),
            CString::new("leaf").unwrap().as_ptr(),
        );
        assert_eq!(found, object_ptr(leaf));
    }
    assert_eq!(leaf.typename(), "rust-qom-test-leaf");
    drop(holder);
}

/// A dynamically created child is owned by its parent and can be
/// referenced independently.
#[test]
fn new_child_with_props_is_attached() {
    setup();
    let holder = Holder::new();
    let leaf = Leaf::new_child_with_props(&*holder, "dynamic", &[(c"enabled", c"on")]);
    assert!(leaf.enabled);
    assert_eq!(refcount(&*leaf), 2);
    // SAFETY: both objects are valid
    unsafe {
        assert_eq!((*leaf.as_object_ptr()).parent, object_ptr(&*holder));
        assert_eq!(
            bindings::object_resolve_path_component(object_ptr(&*holder), c"dynamic".as_ptr(),),
            object_ptr(&*leaf),
        );
    }
    drop(leaf);
    assert_eq!(refcount(&*holder.leaf), 1);
    drop(holder);
}

/// A failed property parse releases the partially created object.
#[test]
fn try_new_with_props_rejects_bad_property() {
    setup();
    let err = match Leaf::try_new_with_props(&[(c"missing", c"1")]) {
        Ok(_) => panic!("created an object with an unknown property"),
        Err(err) => err,
    };
    assert!(!err.to_string().is_empty());
}

/// The child is finalized with the parent's properties, before the parent
/// struct is dropped.
#[test]
fn child_finalized_before_parent() {
    setup();
    let holder = Holder::new();
    assert_eq!(refcount(&*holder), 1);
    drop(holder);
    assert_eq!(take_log(), ["drop(leaf)", "drop(holder)"]);
}

/// A `Ref` to the parent keeps the child alive as well.
#[test]
fn ref_keeps_parent_alive() {
    setup();
    let holder = Holder::new();
    let other = holder.clone();
    assert_eq!(refcount(&*holder), 2);
    drop(holder);
    assert!(take_log().is_empty());
    assert_eq!(refcount(&*other.leaf), 1);
    drop(other);
    assert_eq!(take_log(), ["drop(leaf)", "drop(holder)"]);
}

/// A reference to the child that outlives the parent is caught when the
/// parent is dropped.  The process aborts, so the check runs in a child
/// process.
#[test]
fn leaked_child_aborts() {
    if std::env::var_os("RUST_QOM_TEST_LEAK").is_some() {
        setup();
        let holder = Holder::new();
        // SAFETY: deliberately leaks a reference past the parent's lifetime
        let leaked = unsafe { Ref::from(&*holder.leaf) };
        std::mem::forget(leaked);
        drop(holder);
        unreachable!("the leaked child was not detected");
    }
    let out = std::process::Command::new(std::env::current_exe().unwrap())
        .args(["--test", "--exact", "leaked_child_aborts", "--nocapture"])
        .env("RUST_QOM_TEST_LEAK", "1")
        .output()
        .unwrap();
    let stderr = String::from_utf8_lossy(&out.stderr);
    assert!(!out.status.success());
    assert!(
        stderr.contains("outlives its parent: 1 references left"),
        "{stderr}"
    );
}
