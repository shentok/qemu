// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Buses: the C API of hw/core/bus.c.

use std::{
    ffi::{c_char, c_int, c_void, CStr, CString},
    mem::size_of,
    ptr,
};

use hwcore_sys::{
    qbus_walkerfn, qdev_unrealize, qdev_walk_children, qdev_walkerfn, resettable_is_in_reset,
    resettable_reset, sysbus_get_default, BusClass, BusState, DeviceState, ResetType,
    ResettableChildCallback, ResettableClass, ResettableState, QDEV_HOTPLUG_HANDLER_PROPERTY,
    TYPE_BUS, TYPE_HOTPLUG_HANDLER, TYPE_RESETTABLE_INTERFACE,
};
use qom_sys::{
    object_class_dynamic_cast_assert, object_get_class, object_get_typename, object_initialize,
    object_new, object_property_add_bool, object_property_add_child, object_property_add_link,
    object_property_allow_set_link, object_property_set_bool, object_property_set_link,
    object_unparent, object_unref, type_register_static, InterfaceInfo, Object, ObjectClass,
    TypeInfo, TYPE_OBJECT,
};
use util_sys::{error_abort, Error};

use crate::{g_strdup, rcu_read, RcuReadGuard};

fn cstr(bytes: &'static [u8]) -> &'static CStr {
    CStr::from_bytes_with_nul(bytes).unwrap()
}

/// # Safety
///
/// `bus` must be a valid bus.
unsafe fn bus_get_class(bus: *mut BusState) -> *mut BusClass {
    unsafe { object_get_class(bus.cast()) }.cast()
}

#[no_mangle]
pub unsafe extern "C" fn qbus_set_hotplug_handler(bus: *mut BusState, handler: *mut Object) {
    unsafe {
        object_property_set_link(
            bus.cast(),
            cstr(QDEV_HOTPLUG_HANDLER_PROPERTY).as_ptr(),
            handler,
            &raw mut error_abort,
        );
    }
}

#[no_mangle]
pub unsafe extern "C" fn qbus_set_bus_hotplug_handler(bus: *mut BusState) {
    unsafe {
        qbus_set_hotplug_handler(bus, bus.cast());
    }
}

/// The children of `bus`, newest first, read under RCU.
///
/// # Safety
///
/// `bus` must be a valid bus, and the caller in an RCU critical section.
unsafe fn for_each_child_rcu(bus: *mut BusState, mut f: impl FnMut(*mut DeviceState) -> bool) {
    unsafe {
        let mut kid = rcu_read(&raw mut (*bus).children.tqh_first);
        while !kid.is_null() {
            if !f((*kid).child) {
                return;
            }
            kid = rcu_read(&raw mut (*kid).sibling.tqe_next);
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn qbus_walk_children(
    bus: *mut BusState,
    pre_devfn: qdev_walkerfn,
    pre_busfn: qbus_walkerfn,
    post_devfn: qdev_walkerfn,
    post_busfn: qbus_walkerfn,
    opaque: *mut c_void,
) -> c_int {
    if let Some(f) = pre_busfn {
        let err = unsafe { f(bus, opaque) };
        if err != 0 {
            return err;
        }
    }

    {
        let _guard = RcuReadGuard::new();
        let mut ret = 0;
        unsafe {
            for_each_child_rcu(bus, |child| {
                let err =
                    qdev_walk_children(child, pre_devfn, pre_busfn, post_devfn, post_busfn, opaque);
                if err < 0 {
                    ret = err;
                    return false;
                }
                true
            });
        }
        if ret < 0 {
            return ret;
        }
    }

    if let Some(f) = post_busfn {
        let err = unsafe { f(bus, opaque) };
        if err != 0 {
            return err;
        }
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn bus_cold_reset(bus: *mut BusState) {
    unsafe {
        resettable_reset(bus.cast(), ResetType::RESET_TYPE_COLD);
    }
}

#[no_mangle]
pub unsafe extern "C" fn bus_is_in_reset(bus: *mut BusState) -> bool {
    unsafe { resettable_is_in_reset(bus.cast()) }
}

unsafe extern "C" fn bus_get_reset_state(obj: *mut Object) -> *mut ResettableState {
    let bus = obj.cast::<BusState>();
    unsafe { &raw mut (*bus).reset }
}

unsafe extern "C" fn bus_reset_child_foreach(
    obj: *mut Object,
    cb: ResettableChildCallback,
    opaque: *mut c_void,
    type_: ResetType,
) {
    let cb = cb.unwrap();
    let _guard = RcuReadGuard::new();
    unsafe {
        for_each_child_rcu(obj.cast(), |child| {
            cb(child.cast(), opaque, type_);
            true
        });
    }
}

/// # Safety
///
/// `bus` must be a bus being created; `name` NULL or a valid C string.
unsafe fn qbus_init_internal(bus: *mut BusState, parent: *mut DeviceState, name: *const c_char) {
    unsafe {
        (*bus).parent = parent;

        if !name.is_null() {
            (*bus).name = glib_sys::g_strdup(name);
        } else if !parent.is_null() && !(*parent).id.is_null() {
            // The parent device has an id: use it and the number of its
            // buses.
            let id = CStr::from_ptr((*parent).id).to_string_lossy();
            let bus_id = (*parent).num_child_bus;
            (*bus).name = g_strdup(&CString::new(format!("{id}.{bus_id}")).unwrap());
        } else {
            // No id: use the lowercase bus type and a counter of the class.
            let bc = bus_get_class(bus);
            let bus_id = (*bc).automatic_ids;
            (*bc).automatic_ids += 1;
            let typename = CStr::from_ptr(object_get_typename(bus.cast()));
            let mut s = format!("{}.{bus_id}", typename.to_string_lossy()).into_bytes();
            s.make_ascii_lowercase();
            (*bus).name = g_strdup(&CString::new(s).unwrap());
        }

        if !parent.is_null() {
            // QLIST_INSERT_HEAD(&parent->child_bus, bus, sibling)
            let head = &raw mut (*parent).child_bus.lh_first;
            (*bus).sibling.le_next = *head;
            if !(*head).is_null() {
                (**head).sibling.le_prev = &raw mut (*bus).sibling.le_next;
            }
            *head = bus;
            (*bus).sibling.le_prev = head;

            (*parent).num_child_bus += 1;
            object_property_add_child(parent.cast(), (*bus).name, bus.cast());
            object_unref(bus.cast());
        } else {
            // The only bus without a parent is the main system bus
            assert!(bus == sysbus_get_default());
        }
    }
}

unsafe extern "C" fn bus_unparent(obj: *mut Object) {
    let bus = obj.cast::<BusState>();
    unsafe {
        // Only the main system bus has no parent.  It is attached to the
        // machine's unattached container so that it is visible in the QOM
        // tree, but it is not owned by that container and must not be
        // destroyed with it.
        if (*bus).parent.is_null() {
            return;
        }

        loop {
            let kid = (*bus).children.tqh_first;
            if kid.is_null() {
                break;
            }
            object_unparent((*kid).child.cast());
        }

        // QLIST_REMOVE(bus, sibling)
        let next = (*bus).sibling.le_next;
        if !next.is_null() {
            (*next).sibling.le_prev = (*bus).sibling.le_prev;
        }
        *(*bus).sibling.le_prev = next;
        (*bus).sibling.le_next = ptr::null_mut();
        (*bus).sibling.le_prev = ptr::null_mut();

        (*(*bus).parent).num_child_bus -= 1;
        (*bus).parent = ptr::null_mut();
    }
}

#[no_mangle]
pub unsafe extern "C" fn qbus_init(
    bus: *mut c_void,
    size: usize,
    typename: *const c_char,
    parent: *mut DeviceState,
    name: *const c_char,
) {
    unsafe {
        object_initialize(bus, size, typename);
        qbus_init_internal(bus.cast(), parent, name);
    }
}

#[no_mangle]
pub unsafe extern "C" fn qbus_new(
    typename: *const c_char,
    parent: *mut DeviceState,
    name: *const c_char,
) -> *mut BusState {
    unsafe {
        let bus = object_dynamic_cast_bus(object_new(typename));
        qbus_init_internal(bus, parent, name);
        bus
    }
}

/// `BUS(obj)`
///
/// # Safety
///
/// `obj` must be a valid object.
unsafe fn object_dynamic_cast_bus(obj: *mut Object) -> *mut BusState {
    unsafe {
        qom_sys::object_dynamic_cast_assert(
            obj,
            cstr(TYPE_BUS).as_ptr(),
            c"hw/core/capi/bus.rs".as_ptr(),
            line!() as c_int,
            c"qbus_new".as_ptr(),
        )
    }
    .cast()
}

#[no_mangle]
pub unsafe extern "C" fn qbus_realize(bus: *mut BusState, errp: *mut *mut Error) -> bool {
    unsafe { object_property_set_bool(bus.cast(), c"realized".as_ptr(), true, errp) }
}

#[no_mangle]
pub unsafe extern "C" fn qbus_unrealize(bus: *mut BusState) {
    unsafe {
        object_property_set_bool(
            bus.cast(),
            c"realized".as_ptr(),
            false,
            &raw mut error_abort,
        );
    }
}

unsafe extern "C" fn bus_get_realized(obj: *mut Object, _errp: *mut *mut Error) -> bool {
    unsafe { (*obj.cast::<BusState>()).realized }
}

unsafe extern "C" fn bus_set_realized(obj: *mut Object, value: bool, errp: *mut *mut Error) {
    let bus = obj.cast::<BusState>();
    unsafe {
        let bc = bus_get_class(bus);

        if value && !(*bus).realized {
            if let Some(realize) = (*bc).realize {
                realize(bus, errp);
            }
            // TODO: recursive realization
        } else if !value && (*bus).realized {
            {
                let _guard = RcuReadGuard::new();
                for_each_child_rcu(bus, |child| {
                    qdev_unrealize(child);
                    true
                });
            }
            if let Some(unrealize) = (*bc).unrealize {
                unrealize(bus);
            }
        }

        (*bus).realized = value;
    }
}

unsafe extern "C" fn qbus_initfn(obj: *mut Object) {
    let bus = obj.cast::<BusState>();
    unsafe {
        // QTAILQ_INIT(&bus->children)
        (*bus).children.tqh_first = ptr::null_mut();
        (*bus).children.tqh_circ.tql_prev = &raw mut (*bus).children.tqh_circ;

        object_property_add_link(
            obj,
            cstr(QDEV_HOTPLUG_HANDLER_PROPERTY).as_ptr(),
            cstr(TYPE_HOTPLUG_HANDLER).as_ptr(),
            (&raw mut (*bus).hotplug_handler).cast(),
            Some(object_property_allow_set_link),
            0,
        );
        object_property_add_bool(
            obj,
            c"realized".as_ptr(),
            Some(bus_get_realized),
            Some(bus_set_realized),
        );
    }
}

unsafe extern "C" fn default_bus_get_fw_dev_path(dev: *mut DeviceState) -> *mut c_char {
    unsafe { glib_sys::g_strdup(object_get_typename(dev.cast())) }
}

unsafe extern "C" fn bus_class_init(class: *mut ObjectClass, _data: *const c_void) {
    unsafe {
        let bc = class.cast::<BusClass>();
        let rc = object_class_dynamic_cast_assert(
            class,
            cstr(TYPE_RESETTABLE_INTERFACE).as_ptr(),
            c"hw/core/capi/bus.rs".as_ptr(),
            line!() as c_int,
            c"bus_class_init".as_ptr(),
        )
        .cast::<ResettableClass>();

        (*class).unparent = Some(bus_unparent);
        (*bc).get_fw_dev_path = Some(default_bus_get_fw_dev_path);

        (*rc).get_state = Some(bus_get_reset_state);
        (*rc).child_foreach = Some(bus_reset_child_foreach);
    }
}

unsafe extern "C" fn qbus_finalize(obj: *mut Object) {
    unsafe {
        glib_sys::g_free((*obj.cast::<BusState>()).name.cast());
    }
}

pub fn register_types() {
    let interfaces = Box::leak(Box::new([
        InterfaceInfo {
            type_: cstr(TYPE_RESETTABLE_INTERFACE).as_ptr(),
        },
        InterfaceInfo::default(),
    ]));
    let info = Box::leak(Box::new(TypeInfo {
        name: cstr(TYPE_BUS).as_ptr(),
        parent: cstr(TYPE_OBJECT).as_ptr(),
        instance_size: size_of::<BusState>(),
        abstract_: true,
        class_size: size_of::<BusClass>(),
        instance_init: Some(qbus_initfn),
        instance_finalize: Some(qbus_finalize),
        class_init: Some(bus_class_init),
        interfaces: interfaces.as_ptr(),
        ..Default::default()
    }));
    // SAFETY: the type info lives forever
    unsafe {
        type_register_static(info);
    }
}
