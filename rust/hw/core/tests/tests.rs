// Copyright 2024, Linaro Limited
// Author(s): Manos Pitsidianakis <manos.pitsidianakis@linaro.org>
// SPDX-License-Identifier: GPL-2.0-or-later

use std::{
    ffi::{c_ulong, CStr},
    ptr::{self, addr_of},
    sync::Mutex,
};

use bql::prelude::*;
use hwcore::prelude::*;
use migration::prelude::*;
use qom::prelude::*;
use util::bindings::{error_abort, module_call_init, module_init_type};

// Test that macros can compile.
pub const VMSTATE: VMStateDescription<DummyState> = VMStateDescriptionBuilder::<DummyState>::new()
    .name(c"name")
    .unmigratable()
    .build();

#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct DummyState {
    parent: ParentField<DeviceState>,
    #[property(rename = "migrate-clk", default = true)]
    migrate_clock: bool,
}

qom_isa!(DummyState: Object, DeviceState);

pub struct DummyClass {
    parent_class: <DeviceState as ObjectType>::Class,
}

impl DummyClass {
    pub fn class_init<T: DeviceImpl>(self: &mut DummyClass) {
        self.parent_class.class_init::<T>();
    }
}

unsafe impl ObjectType for DummyState {
    type Class = DummyClass;
    const TYPE_NAME: &'static CStr = c"dummy";
}

impl ObjectImpl for DummyState {
    type ParentType = DeviceState;
    const ABSTRACT: bool = false;
    const CLASS_INIT: fn(&mut DummyClass) = DummyClass::class_init::<Self>;
}

impl ResettablePhasesImpl for DummyState {}

impl DeviceImpl for DummyState {
    const VMSTATE: Option<VMStateDescription<Self>> = Some(VMSTATE);
}

#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct DummyChildState {
    parent: ParentField<DummyState>,
}

qom_isa!(DummyChildState: Object, DeviceState, DummyState);

pub struct DummyChildClass {
    parent_class: <DummyState as ObjectType>::Class,
}

unsafe impl ObjectType for DummyChildState {
    type Class = DummyChildClass;
    const TYPE_NAME: &'static CStr = c"dummy_child";
}

impl ObjectImpl for DummyChildState {
    type ParentType = DummyState;
    const ABSTRACT: bool = false;
    const CLASS_INIT: fn(&mut DummyChildClass) = DummyChildClass::class_init::<Self>;
}

impl ResettablePhasesImpl for DummyChildState {}
impl DeviceImpl for DummyChildState {}

impl DummyChildClass {
    pub fn class_init<T: DeviceImpl>(self: &mut DummyChildClass) {
        self.parent_class.class_init::<T>();
    }
}

static LOG: Mutex<Vec<&'static str>> = Mutex::new(Vec::new());

/// A device that sets every class constant of `DeviceImpl`.
#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct MetaState {
    parent: ParentField<DeviceState>,
}

qom_isa!(MetaState: Object, DeviceState);

pub struct MetaClass {
    parent_class: <DeviceState as ObjectType>::Class,
}

impl MetaClass {
    pub fn class_init<T: DeviceImpl>(self: &mut MetaClass) {
        self.parent_class.class_init::<T>();
    }
}

unsafe impl ObjectType for MetaState {
    type Class = MetaClass;
    const TYPE_NAME: &'static CStr = c"meta";
}

impl ObjectImpl for MetaState {
    type ParentType = DeviceState;
    const CLASS_INIT: fn(&mut MetaClass) = MetaClass::class_init::<Self>;
}

impl ResettablePhasesImpl for MetaState {}

impl DeviceImpl for MetaState {
    const REALIZE: Option<fn(&Self) -> util::Result<()>> = Some(|_| {
        LOG.lock().unwrap().push("realize");
        Ok(())
    });
    const UNREALIZE: Option<fn(&Self)> = Some(|_| LOG.lock().unwrap().push("unrealize"));
    const DESC: Option<&'static CStr> = Some(c"a device with metadata");
    const CATEGORIES: &'static [DeviceCategory] = &[
        DeviceCategory::DEVICE_CATEGORY_MISC,
        DeviceCategory::DEVICE_CATEGORY_STORAGE,
    ];
    const USER_CREATABLE: Option<bool> = Some(false);
    const HOTPLUGGABLE: Option<bool> = Some(false);
}

/// Inherits the class constants of `MetaState`, and adds to them.
#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct MetaChildState {
    parent: ParentField<MetaState>,
}

qom_isa!(MetaChildState: Object, DeviceState, MetaState);

pub struct MetaChildClass {
    parent_class: <MetaState as ObjectType>::Class,
}

impl MetaChildClass {
    pub fn class_init<T: DeviceImpl>(self: &mut MetaChildClass) {
        self.parent_class.class_init::<T>();
    }
}

unsafe impl ObjectType for MetaChildState {
    type Class = MetaChildClass;
    const TYPE_NAME: &'static CStr = c"meta-child";
}

impl ObjectImpl for MetaChildState {
    type ParentType = MetaState;
    const CLASS_INIT: fn(&mut MetaChildClass) = MetaChildClass::class_init::<Self>;
}

impl ResettablePhasesImpl for MetaChildState {}

impl DeviceImpl for MetaChildState {
    const BUS_TYPE: Option<&'static CStr> = Some(c"meta-bus");
    const CATEGORIES: &'static [DeviceCategory] = &[DeviceCategory::DEVICE_CATEGORY_NETWORK];
    const HOTPLUGGABLE: Option<bool> = Some(true);
}

fn init_qom() {
    static ONCE: BqlCell<bool> = BqlCell::new(false);

    bql::start_test();
    if !ONCE.get() {
        unsafe {
            module_call_init(module_init_type::MODULE_INIT_QOM);
            // A stand-in for the machine and its "unattached" container
            let machine = qom::bindings::object_property_add_new_container(
                qom::bindings::object_get_root(),
                c"machine".as_ptr(),
            );
            qom::bindings::object_property_add_new_container(machine, c"unattached".as_ptr());
        }
        ONCE.set(true);
    }
}

fn device_class(name: &CStr) -> &'static hwcore::bindings::DeviceClass {
    // SAFETY: the class is a DeviceClass and lives forever
    unsafe {
        let class = qom::bindings::object_class_by_name(name.as_ptr());
        assert!(!class.is_null());
        &*class.cast::<hwcore::bindings::DeviceClass>()
    }
}

fn category_bits(categories: &[DeviceCategory]) -> c_ulong {
    categories.iter().map(|&c| 1 << (c as u32)).sum()
}

#[test]
/// The class constants of `DeviceImpl` end up in the `DeviceClass`.
fn test_class_constants() {
    init_qom();
    let dc = device_class(c"meta");
    // SAFETY: desc points to a C string
    assert_eq!(
        unsafe { CStr::from_ptr(dc.desc) },
        c"a device with metadata"
    );
    assert!(dc.bus_type.is_null());
    assert_eq!(
        dc.categories[0],
        category_bits(&[
            DeviceCategory::DEVICE_CATEGORY_MISC,
            DeviceCategory::DEVICE_CATEGORY_STORAGE
        ])
    );
    assert!(!dc.user_creatable);
    assert!(!dc.hotpluggable);
    assert!(dc.realize.is_some());
    assert!(dc.unrealize.is_some());
}

#[test]
/// A subclass inherits what it does not set, and adds categories.
fn test_class_constants_inherited() {
    init_qom();
    let parent = device_class(c"meta");
    let dc = device_class(c"meta-child");
    assert_eq!(dc.desc, parent.desc);
    // SAFETY: bus_type points to a C string
    assert_eq!(unsafe { CStr::from_ptr(dc.bus_type) }, c"meta-bus");
    assert_eq!(
        dc.categories[0],
        category_bits(&[
            DeviceCategory::DEVICE_CATEGORY_MISC,
            DeviceCategory::DEVICE_CATEGORY_STORAGE,
            DeviceCategory::DEVICE_CATEGORY_NETWORK
        ])
    );
    assert!(!dc.user_creatable);
    assert!(dc.hotpluggable);
    assert!(dc.realize.is_some());
    assert!(dc.unrealize.is_some());
}

#[test]
/// `UNREALIZE` runs when the device is unrealized.
fn test_unrealize() {
    init_qom();
    LOG.lock().unwrap().clear();
    let dev = MetaState::new();
    let ptr = dev.upcast::<DeviceState>().as_mut_ptr();
    // SAFETY: the device is valid and not realized
    unsafe {
        assert!(hwcore::bindings::qdev_realize(
            ptr,
            ptr::null_mut(),
            &raw mut error_abort
        ));
        hwcore::bindings::qdev_unrealize(ptr);
    }
    assert_eq!(*LOG.lock().unwrap(), ["realize", "unrealize"]);
    // SAFETY: realize parented the device to /machine/unattached
    unsafe {
        qom::bindings::object_unparent(ptr.cast());
    }
    drop(dev);
}

#[test]
/// Create and immediately drop an instance.
fn test_object_new() {
    init_qom();
    drop(DummyState::new());
    drop(DummyChildState::new());
}

#[test]
#[allow(clippy::redundant_clone)]
/// Create, clone and then drop an instance.
fn test_clone() {
    init_qom();
    let p = DummyState::new();
    assert_eq!(p.clone().typename(), "dummy");
    drop(p);
}

#[test]
/// Try invoking a method on an object.
fn test_typename() {
    init_qom();
    let p = DummyState::new();
    assert_eq!(p.typename(), "dummy");
}

// a note on all "cast" tests: usually, especially for downcasts the desired
// class would be placed on the right, for example:
//
//    let sbd_ref = p.dynamic_cast::<SysBusDevice>();
//
// Here I am doing the opposite to check that the resulting type is correct.

#[test]
#[allow(clippy::shadow_unrelated)]
/// Test casts on shared references.
fn test_cast() {
    init_qom();
    let p = DummyState::new();
    let p_ptr: *mut DummyState = p.as_mut_ptr();
    let p_ref: &mut DummyState = unsafe { &mut *p_ptr };

    let obj_ref: &Object = p_ref.upcast();
    assert_eq!(addr_of!(*obj_ref), p_ptr.cast());

    let sbd_ref: Option<&DummyChildState> = obj_ref.dynamic_cast();
    assert!(sbd_ref.is_none());

    let dev_ref: Option<&DeviceState> = obj_ref.downcast();
    assert_eq!(addr_of!(*dev_ref.unwrap()), p_ptr.cast());

    // SAFETY: the cast is wrong, but the value is only used for comparison
    unsafe {
        let sbd_ref: &DummyChildState = obj_ref.unsafe_cast();
        assert_eq!(addr_of!(*sbd_ref), p_ptr.cast());
    }
}
