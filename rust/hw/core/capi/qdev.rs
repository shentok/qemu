// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Devices: the C API of hw/core/qdev.c.

use std::{
    ffi::{c_char, c_int, c_void, CStr, CString},
    mem::{offset_of, size_of},
    ptr,
    sync::{
        atomic::{fence, AtomicBool, AtomicI32, AtomicPtr, AtomicU32, Ordering},
        Mutex,
    },
};

use hwcore_sys::{
    clock_setup_canonical_path, hotplug_handler_plug, hotplug_handler_pre_plug, qbus_walkerfn,
    qdev_finalize_clocklist, qdev_get_hotplug_handler, qdev_prop_set_globals, qdev_walkerfn,
    qemu_free_irqs, rcu_head, resettable_assert_reset, resettable_change_parent,
    resettable_is_in_reset, resettable_release_reset, resettable_reset, sysbus_get_default,
    BusChild, BusClass, BusState, DeviceClass, DeviceListener, DeviceRealize, DeviceReset,
    DeviceState, DeviceUnrealize, HotplugHandler, HotplugHandlerClass, MachineInitPhase, ResetType,
    ResettableChildCallback, ResettableClass, ResettableState, VMStateIfClass, TYPE_BUS,
    TYPE_DEVICE, TYPE_HOTPLUG_HANDLER, TYPE_RESETTABLE_INTERFACE, TYPE_VMSTATE_IF,
};
use migration_sys::{
    vmstate_check_only_migratable, vmstate_register_with_alias_id, vmstate_unregister,
    VMStateDescription, VMStateIf,
};
use qom_sys::{
    module_object_class_by_name, object_child_foreach_recursive, object_class_dynamic_cast_assert,
    object_class_property_add_bool, object_class_property_add_link, object_dynamic_cast,
    object_dynamic_cast_assert, object_get_canonical_path, object_get_class, object_get_root,
    object_get_typename, object_new, object_new_with_class, object_property_add_child,
    object_property_add_link, object_property_del, object_property_set_bool, object_ref,
    object_resolve_path_component, object_unparent, object_unref, type_register_static,
    InterfaceInfo, Object, ObjectClass, TypeInfo, TYPE_OBJECT,
};
use util_sys::{error_abort, error_copy, error_fatal, error_propagate, Error, QDict};

use crate::{
    bus::{qbus_realize, qbus_unrealize, qbus_walk_children},
    error_setg, g_strdup, rcu_read, rcu_set, RcuReadGuard,
};

extern "C" {
    fn call_rcu1(head: *mut rcu_head, func: unsafe extern "C" fn(*mut rcu_head));
    fn object_apply_compat_props(obj: *mut Object);
    fn qapi_event_send_device_deleted(device: *const c_char, path: *const c_char);
}

const TYPE_CONTAINER: &CStr = c"container";

fn cstr(bytes: &'static [u8]) -> &'static CStr {
    CStr::from_bytes_with_nul(bytes).unwrap()
}

static QDEV_HOT_ADDED: AtomicBool = AtomicBool::new(false);

/// Written by qdev-monitor.c when a device is unplugged.
#[no_mangle]
#[allow(non_upper_case_globals)]
pub static mut qdev_hot_removed: bool = false;

/// `DEVICE(obj)`
///
/// # Safety
///
/// `obj` must be a valid object.
unsafe fn device(obj: *mut Object, func: &CStr) -> *mut DeviceState {
    unsafe {
        object_dynamic_cast_assert(
            obj,
            cstr(TYPE_DEVICE).as_ptr(),
            c"hw/core/capi/qdev.rs".as_ptr(),
            0,
            func.as_ptr(),
        )
    }
    .cast()
}

/// `DEVICE_GET_CLASS(dev)`
///
/// # Safety
///
/// `dev` must be a valid device.
unsafe fn device_get_class(dev: *mut DeviceState) -> *mut DeviceClass {
    unsafe { object_get_class(dev.cast()) }.cast()
}

/// `BUS_GET_CLASS(bus)`
///
/// # Safety
///
/// `bus` must be a valid bus.
unsafe fn bus_get_class(bus: *mut BusState) -> *mut BusClass {
    unsafe { object_get_class(bus.cast()) }.cast()
}

/// `OBJECT_CLASS_CHECK(T, class, name)` for an interface of `class`.
///
/// # Safety
///
/// `class` must be a valid class that implements `name`.
unsafe fn interface_class<T>(class: *mut ObjectClass, name: &'static [u8], func: &CStr) -> *mut T {
    unsafe {
        object_class_dynamic_cast_assert(
            class,
            cstr(name).as_ptr(),
            c"hw/core/capi/qdev.rs".as_ptr(),
            0,
            func.as_ptr(),
        )
    }
    .cast()
}

/// The buses of `dev`, newest first, as in `QLIST_FOREACH`.
///
/// # Safety
///
/// `dev` must be a valid device; `f` must not remove the current bus.
unsafe fn for_each_child_bus(dev: *mut DeviceState, mut f: impl FnMut(*mut BusState) -> bool) {
    unsafe {
        let mut bus = (*dev).child_bus.lh_first;
        while !bus.is_null() {
            if !f(bus) {
                return;
            }
            bus = (*bus).sibling.le_next;
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_get_vmsd(dev: *mut DeviceState) -> *const VMStateDescription {
    unsafe { (*device_get_class(dev)).vmsd }
}

unsafe extern "C" fn bus_free_bus_child(head: *mut rcu_head) {
    // The rcu_head is the first field of the BusChild
    let kid = head.cast::<BusChild>();
    unsafe {
        object_unref((*kid).child.cast());
        glib_sys::g_free(kid.cast());
    }
}

fn child_name(index: c_int) -> CString {
    CString::new(format!("child[{index}]")).unwrap()
}

/// # Safety
///
/// `bus` must be a valid bus, `child` a valid device.
unsafe fn bus_remove_child(bus: *mut BusState, child: *mut DeviceState) {
    unsafe {
        let mut kid = (*bus).children.tqh_first;
        while !kid.is_null() {
            if (*kid).child == child {
                let name = child_name((*kid).index);

                // QTAILQ_REMOVE_RCU(&bus->children, kid, sibling)
                let next = (*kid).sibling.tqe_next;
                if !next.is_null() {
                    (*next).sibling.tqe_circ.tql_prev = (*kid).sibling.tqe_circ.tql_prev;
                } else {
                    (*bus).children.tqh_circ.tql_prev = (*kid).sibling.tqe_circ.tql_prev;
                }
                AtomicPtr::from_ptr(&raw mut (*(*kid).sibling.tqe_circ.tql_prev).tql_next)
                    .store(next.cast(), Ordering::Relaxed);
                (*kid).sibling.tqe_circ.tql_prev = ptr::null_mut();

                (*bus).num_children -= 1;

                // This gives back ownership of kid->child back to us.
                object_property_del(bus.cast(), name.as_ptr());

                // free the bus kid, when it is safe to do so
                call_rcu1(&raw mut (*kid).rcu, bus_free_bus_child);
                break;
            }
            kid = (*kid).sibling.tqe_next;
        }
    }
}

/// # Safety
///
/// `bus` must be a valid bus, `child` a valid device.
unsafe fn bus_add_child(bus: *mut BusState, child: *mut DeviceState) {
    unsafe {
        let kid = glib_sys::g_malloc0(size_of::<BusChild>()).cast::<BusChild>();

        (*bus).num_children += 1;
        (*kid).index = (*bus).max_index;
        (*bus).max_index += 1;
        (*kid).child = child;
        object_ref(child.cast());

        // QTAILQ_INSERT_HEAD_RCU(&bus->children, kid, sibling)
        let first = (*bus).children.tqh_first;
        (*kid).sibling.tqe_next = first;
        if !first.is_null() {
            (*first).sibling.tqe_circ.tql_prev = &raw mut (*kid).sibling.tqe_circ;
        } else {
            (*bus).children.tqh_circ.tql_prev = &raw mut (*kid).sibling.tqe_circ;
        }
        rcu_set(&raw mut (*bus).children.tqh_first, kid);
        (*kid).sibling.tqe_circ.tql_prev = &raw mut (*bus).children.tqh_circ;

        // This transfers ownership of kid->child to the property.
        let name = child_name((*kid).index);
        object_property_add_link(
            bus.cast(),
            name.as_ptr(),
            object_get_typename(child.cast()),
            (&raw mut (*kid).child).cast(),
            None, // read-only property
            0,
        );
    }
}

/// # Safety
///
/// `bus` must be a valid bus, `child` a valid device.
unsafe fn bus_check_address(
    bus: *mut BusState,
    child: *mut DeviceState,
    errp: *mut *mut Error,
) -> bool {
    unsafe {
        let bc = bus_get_class(bus);
        match (*bc).check_address {
            None => true,
            Some(check) => check(bus, child, errp),
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_set_parent_bus(
    dev: *mut DeviceState,
    bus: *mut BusState,
    errp: *mut *mut Error,
) -> bool {
    unsafe {
        let old_parent_bus = (*dev).parent_bus;
        let dc = device_get_class(dev);

        assert!(
            !(*dc).bus_type.is_null() && !object_dynamic_cast(bus.cast(), (*dc).bus_type).is_null()
        );

        if !bus_check_address(bus, dev, errp) {
            return false;
        }

        if !old_parent_bus.is_null() {
            // Keep a reference to the device while it's not plugged into
            // any bus, to avoid it potentially evaporating when it is
            // dereffed in bus_remove_child().
            // Also keep the ref of the parent bus until the end, so that
            // we can safely call resettable_change_parent() below.
            object_ref(dev.cast());
            bus_remove_child((*dev).parent_bus, dev);
        }
        (*dev).parent_bus = bus;
        object_ref(bus.cast());
        bus_add_child(bus, dev);
        if (*dev).realized {
            resettable_change_parent(dev.cast(), bus.cast(), old_parent_bus.cast());
        }
        if !old_parent_bus.is_null() {
            object_unref(old_parent_bus.cast());
            object_unref(dev.cast());
        }
        true
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_new(name: *const c_char) -> *mut DeviceState {
    unsafe { device(object_new(name), c"qdev_new") }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_try_new(name: *const c_char) -> *mut DeviceState {
    unsafe {
        let oc = module_object_class_by_name(name);
        if oc.is_null() {
            return ptr::null_mut();
        }
        device(object_new_with_class(oc), c"qdev_try_new")
    }
}

// Device listeners

struct ListenerPtr(*mut DeviceListener);

// SAFETY: listeners are registered and called under the BQL
unsafe impl Send for ListenerPtr {}

static DEVICE_LISTENERS: Mutex<Vec<ListenerPtr>> = Mutex::new(Vec::new());

/// The registered listeners, in order of registration.  Copied, as the
/// callbacks may register or unregister listeners.
fn listeners() -> Vec<*mut DeviceListener> {
    DEVICE_LISTENERS
        .lock()
        .unwrap()
        .iter()
        .map(|l| l.0)
        .collect()
}

/// # Safety
///
/// `dev` must be a valid device.
unsafe fn listeners_realize(dev: *mut DeviceState) {
    for l in listeners() {
        if let Some(realize) = unsafe { (*l).realize } {
            unsafe {
                realize(l, dev);
            }
        }
    }
}

/// # Safety
///
/// `dev` must be a valid device.
unsafe fn listeners_unrealize_reverse(dev: *mut DeviceState) {
    for l in listeners().into_iter().rev() {
        if let Some(unrealize) = unsafe { (*l).unrealize } {
            unsafe {
                unrealize(l, dev);
            }
        }
    }
}

unsafe extern "C" fn device_listener_add(dev: *mut DeviceState, _opaque: *mut c_void) -> c_int {
    unsafe {
        listeners_realize(dev);
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn device_listener_register(listener: *mut DeviceListener) {
    DEVICE_LISTENERS.lock().unwrap().push(ListenerPtr(listener));

    unsafe {
        qbus_walk_children(
            sysbus_get_default(),
            None,
            None,
            Some(device_listener_add),
            None,
            ptr::null_mut(),
        );
    }
}

#[no_mangle]
pub unsafe extern "C" fn device_listener_unregister(listener: *mut DeviceListener) {
    DEVICE_LISTENERS.lock().unwrap().retain(|l| l.0 != listener);
}

/// `ERRP_GUARD()`: an `Error **` that can be dereferenced even if the
/// caller passed NULL or `&error_fatal`.
struct ErrpGuard {
    errp: *mut *mut Error,
    local: *mut Error,
    orig: *mut *mut Error,
}

impl ErrpGuard {
    fn new(errp: *mut *mut Error) -> Box<Self> {
        let mut g = Box::new(ErrpGuard {
            errp,
            local: ptr::null_mut(),
            orig: ptr::null_mut(),
        });
        if errp.is_null() || errp == &raw mut error_fatal {
            g.orig = errp;
            g.errp = &raw mut g.local;
        }
        g
    }
}

impl Drop for ErrpGuard {
    fn drop(&mut self) {
        if self.errp == &raw mut self.local {
            // SAFETY: orig is NULL or error_fatal
            unsafe {
                error_propagate(self.orig, self.local);
            }
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_should_hide_device(
    opts: *const QDict,
    from_json: bool,
    errp: *mut *mut Error,
) -> bool {
    let guard = ErrpGuard::new(errp);
    let guarded = guard.errp;

    for l in listeners() {
        if let Some(hide) = unsafe { (*l).hide_device } {
            if unsafe { hide(l, opts, from_json, guarded) } {
                return true;
            } else if unsafe { !(*guarded).is_null() } {
                return false;
            }
        }
    }
    false
}

#[no_mangle]
pub unsafe extern "C" fn qdev_set_legacy_instance_id(
    dev: *mut DeviceState,
    alias_id: c_int,
    required_for_version: c_int,
) {
    unsafe {
        assert!(!(*dev).realized);
        (*dev).instance_id_alias = alias_id;
        (*dev).alias_required_for_version = required_for_version;
    }
}

#[no_mangle]
pub unsafe extern "C" fn device_cold_reset(dev: *mut DeviceState) {
    unsafe {
        resettable_reset(dev.cast(), ResetType::RESET_TYPE_COLD);
    }
}

#[no_mangle]
pub unsafe extern "C" fn device_is_in_reset(dev: *mut DeviceState) -> bool {
    unsafe { resettable_is_in_reset(dev.cast()) }
}

unsafe extern "C" fn device_get_reset_state(obj: *mut Object) -> *mut ResettableState {
    unsafe { &raw mut (*obj.cast::<DeviceState>()).reset }
}

unsafe extern "C" fn device_reset_child_foreach(
    obj: *mut Object,
    cb: ResettableChildCallback,
    opaque: *mut c_void,
    type_: ResetType,
) {
    let cb = cb.unwrap();
    unsafe {
        for_each_child_bus(obj.cast(), |bus| {
            cb(bus.cast(), opaque, type_);
            true
        });
    }
}

static UNATTACHED_COUNT: AtomicI32 = AtomicI32::new(0);

#[no_mangle]
pub unsafe extern "C" fn qdev_realize(
    dev: *mut DeviceState,
    bus: *mut BusState,
    errp: *mut *mut Error,
) -> bool {
    unsafe {
        let mut unattached_parent = false;

        assert!((*dev).parent_bus.is_null());

        if (*dev.cast::<Object>()).parent.is_null() {
            let n = UNATTACHED_COUNT.fetch_add(1, Ordering::Relaxed);
            let name = CString::new(format!("device[{n}]")).unwrap();

            object_property_add_child(
                machine_get_container(c"unattached".as_ptr()),
                name.as_ptr(),
                dev.cast(),
            );
            unattached_parent = true;
        }

        let ok = if !bus.is_null() {
            qdev_set_parent_bus(dev, bus, errp)
        } else {
            assert!((*device_get_class(dev)).bus_type.is_null());
            true
        };
        if ok && object_property_set_bool(dev.cast(), c"realized".as_ptr(), true, errp) {
            return true;
        }

        if unattached_parent {
            // Beware, this doesn't just revert object_property_add_child(),
            // it also runs bus_remove()!
            object_unparent(dev.cast());
            UNATTACHED_COUNT.fetch_sub(1, Ordering::Relaxed);
        }
        false
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_realize_and_unref(
    dev: *mut DeviceState,
    bus: *mut BusState,
    errp: *mut *mut Error,
) -> bool {
    unsafe {
        let ret = qdev_realize(dev, bus, errp);
        object_unref(dev.cast());
        ret
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_unrealize(dev: *mut DeviceState) {
    unsafe {
        object_property_set_bool(
            dev.cast(),
            c"realized".as_ptr(),
            false,
            &raw mut error_abort,
        );
    }
}

unsafe extern "C" fn qdev_assert_realized_properly_cb(
    obj: *mut Object,
    _opaque: *mut c_void,
) -> c_int {
    unsafe {
        let dev = object_dynamic_cast(obj, cstr(TYPE_DEVICE).as_ptr()).cast::<DeviceState>();
        if !dev.is_null() {
            let dc = device_get_class(dev);
            assert!((*dev).realized);
            assert!(!(*dev).parent_bus.is_null() || (*dc).bus_type.is_null());
        }
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn qdev_assert_realized_properly() {
    unsafe {
        object_child_foreach_recursive(
            object_get_root(),
            Some(qdev_assert_realized_properly_cb),
            ptr::null_mut(),
        );
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_machine_modified() -> bool {
    QDEV_HOT_ADDED.load(Ordering::Relaxed) || unsafe { ptr::read(&raw const qdev_hot_removed) }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_get_parent_bus(dev: *const DeviceState) -> *mut BusState {
    unsafe { (*dev).parent_bus }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_get_child_bus(
    dev: *mut DeviceState,
    name: *const c_char,
) -> *mut BusState {
    unsafe {
        let child = object_resolve_path_component(dev.cast(), name);
        let as_bus = object_dynamic_cast(child, cstr(TYPE_BUS).as_ptr()).cast::<BusState>();
        if !as_bus.is_null() {
            return as_bus;
        }

        let name = CStr::from_ptr(name);
        let mut found = ptr::null_mut();
        for_each_child_bus(dev, |bus| {
            if CStr::from_ptr((*bus).name) == name {
                found = bus;
                return false;
            }
            true
        });
        found
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_walk_children(
    dev: *mut DeviceState,
    pre_devfn: qdev_walkerfn,
    pre_busfn: qbus_walkerfn,
    post_devfn: qdev_walkerfn,
    post_busfn: qbus_walkerfn,
    opaque: *mut c_void,
) -> c_int {
    unsafe {
        if let Some(f) = pre_devfn {
            let err = f(dev, opaque);
            if err != 0 {
                return err;
            }
        }

        let mut ret = 0;
        for_each_child_bus(dev, |bus| {
            let err = qbus_walk_children(bus, pre_devfn, pre_busfn, post_devfn, post_busfn, opaque);
            if err < 0 {
                ret = err;
                return false;
            }
            true
        });
        if ret < 0 {
            return ret;
        }

        if let Some(f) = post_devfn {
            let err = f(dev, opaque);
            if err != 0 {
                return err;
            }
        }
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn qdev_find_recursive(
    bus: *mut BusState,
    id: *const c_char,
) -> *mut DeviceState {
    let _guard = RcuReadGuard::new();
    unsafe {
        let mut kid = rcu_read(&raw mut (*bus).children.tqh_first);
        while !kid.is_null() {
            let dev = (*kid).child;

            // Like strcmp(), only look at id when there is one to compare
            if !(*dev).id.is_null() && CStr::from_ptr((*dev).id) == CStr::from_ptr(id) {
                return dev;
            }

            let mut ret = ptr::null_mut();
            for_each_child_bus(dev, |child| {
                ret = qdev_find_recursive(child, id);
                ret.is_null()
            });
            if !ret.is_null() {
                return ret;
            }
            kid = rcu_read(&raw mut (*kid).sibling.tqe_next);
        }
    }
    ptr::null_mut()
}

#[no_mangle]
pub unsafe extern "C" fn qdev_get_dev_path(dev: *mut DeviceState) -> *mut c_char {
    unsafe {
        if dev.is_null() || (*dev).parent_bus.is_null() {
            return ptr::null_mut();
        }

        let bc = bus_get_class((*dev).parent_bus);
        match (*bc).get_dev_path {
            Some(get_dev_path) => get_dev_path(dev),
            None => ptr::null_mut(),
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_get_human_name(dev: *mut DeviceState) -> *mut c_char {
    unsafe {
        if !(*dev).id.is_null() {
            return glib_sys::g_strdup((*dev).id);
        }
        // Fall back to a bus-specific device path, if the bus provides one
        // (e.g. "PCI device 0000:00:04.0").
        let path = qdev_get_dev_path(dev);
        if !path.is_null() {
            let bus_type = CStr::from_ptr(object_get_typename((*dev).parent_bus.cast()));
            let name = format!(
                "{} device {}",
                bus_type.to_string_lossy(),
                CStr::from_ptr(path).to_string_lossy()
            );
            glib_sys::g_free(path.cast());
            return g_strdup(&CString::new(name).unwrap());
        }

        object_get_canonical_path(dev.cast())
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_add_unplug_blocker(dev: *mut DeviceState, reason: *mut Error) {
    unsafe {
        (*dev).unplug_blockers = glib_sys::g_slist_prepend((*dev).unplug_blockers, reason.cast());
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_del_unplug_blocker(dev: *mut DeviceState, reason: *mut Error) {
    unsafe {
        (*dev).unplug_blockers = glib_sys::g_slist_remove((*dev).unplug_blockers, reason.cast());
    }
}

#[no_mangle]
pub unsafe extern "C" fn qdev_unplug_blocked(dev: *mut DeviceState, errp: *mut *mut Error) -> bool {
    unsafe {
        let blockers = (*dev).unplug_blockers;
        if !blockers.is_null() {
            error_propagate(errp, error_copy((*blockers).data.cast()));
            return true;
        }
    }
    false
}

unsafe extern "C" fn device_get_realized(obj: *mut Object, _errp: *mut *mut Error) -> bool {
    unsafe { (*obj.cast::<DeviceState>()).realized }
}

/// # Safety
///
/// `obj` must be a valid device, `errp` valid for `error_setg`.
unsafe fn check_only_migratable(obj: *mut Object, errp: *mut *mut Error) -> bool {
    unsafe {
        let dc = device_get_class(obj.cast());

        if !vmstate_check_only_migratable((*dc).vmsd) {
            error_setg(
                errp,
                &format!(
                    "Device {} is not migratable, but --only-migratable was specified",
                    CStr::from_ptr(object_get_typename(obj)).to_string_lossy()
                ),
            );
            return false;
        }
    }
    true
}

/// `VMSTATE_IF(dev)`
///
/// # Safety
///
/// `dev` must be a valid device.
unsafe fn vmstate_if(dev: *mut DeviceState) -> *mut VMStateIf {
    unsafe {
        object_dynamic_cast_assert(
            dev.cast(),
            cstr(TYPE_VMSTATE_IF).as_ptr(),
            c"hw/core/capi/qdev.rs".as_ptr(),
            0,
            c"device_set_realized".as_ptr(),
        )
    }
    .cast()
}

/// `VMSTATE_INSTANCE_ID_ANY`
const VMSTATE_INSTANCE_ID_ANY: u32 = u32::MAX;

/// How far realize got before it failed.
enum RealizeFail {
    /// Before the device was realized.
    Fail,
    /// After the device was realized, before the child buses.
    PostRealize,
    /// While realizing the child buses, or plugging the device.
    ChildRealize,
}

/// # Safety
///
/// `dev` must be a device being realized, `local_err` NULL.
unsafe fn device_realize(
    dev: *mut DeviceState,
    dc: *mut DeviceClass,
    local_err: &mut *mut Error,
    errp: *mut *mut Error,
) -> Result<(), RealizeFail> {
    unsafe {
        let obj = dev.cast::<Object>();
        if !check_only_migratable(obj, errp) {
            return Err(RealizeFail::Fail);
        }

        let hotplug_ctrl = qdev_get_hotplug_handler(dev);
        if !hotplug_ctrl.is_null() {
            hotplug_handler_pre_plug(hotplug_ctrl, dev, local_err);
            if !local_err.is_null() {
                return Err(RealizeFail::Fail);
            }
        }

        if let Some(realize) = (*dc).realize {
            realize(dev, local_err);
            if !local_err.is_null() {
                return Err(RealizeFail::Fail);
            }
        }

        listeners_realize(dev);

        // always free/re-initialize here since the value cannot be cleaned
        // up in device_unrealize due to its usage later on in the unplug
        // path
        glib_sys::g_free((*dev).canonical_path.cast());
        (*dev).canonical_path = object_get_canonical_path(obj);
        let mut ncl = (*dev).clocks.lh_first;
        while !ncl.is_null() {
            if !(*ncl).alias {
                clock_setup_canonical_path((*ncl).clock);
            }
            ncl = (*ncl).node.le_next;
        }

        let vmsd = qdev_get_vmsd(dev);
        if !vmsd.is_null()
            && vmstate_register_with_alias_id(
                vmstate_if(dev),
                VMSTATE_INSTANCE_ID_ANY,
                vmsd,
                dev.cast(),
                (*dev).instance_id_alias,
                (*dev).alias_required_for_version,
                local_err,
            ) < 0
        {
            return Err(RealizeFail::PostRealize);
        }

        // Clear the reset state, in case the object was previously
        // unrealized with a dirty state.
        ptr::write_bytes(&raw mut (*dev).reset, 0, 1);

        let mut ok = true;
        for_each_child_bus(dev, |bus| {
            ok = qbus_realize(bus, errp);
            ok
        });
        if !ok {
            return Err(RealizeFail::ChildRealize);
        }
        if (*dev).hotplugged != 0 {
            // Reset the device, as well as its subtree which, at this
            // point, should be realized too.
            resettable_assert_reset(obj, ResetType::RESET_TYPE_COLD);
            resettable_change_parent(obj, (*dev).parent_bus.cast(), ptr::null_mut());
            resettable_release_reset(obj, ResetType::RESET_TYPE_COLD);
        }
        (*dev).pending_deleted_event = false;

        if !hotplug_ctrl.is_null() {
            hotplug_handler_plug(hotplug_ctrl, dev, local_err);
            if !local_err.is_null() {
                return Err(RealizeFail::ChildRealize);
            }
        }

        AtomicBool::from_ptr(&raw mut (*dev).realized).store(true, Ordering::Release);
    }
    Ok(())
}

unsafe extern "C" fn device_set_realized(obj: *mut Object, value: bool, errp: *mut *mut Error) {
    unsafe {
        let dev = device(obj, c"device_set_realized");
        let dc = device_get_class(dev);
        let mut local_err: *mut Error = ptr::null_mut();

        if (*dev).hotplugged != 0 && !(*dc).hotpluggable {
            error_setg(
                errp,
                &format!(
                    "Device '{}' does not support hotplugging",
                    CStr::from_ptr(object_get_typename(obj)).to_string_lossy()
                ),
            );
            return;
        }

        if value && !(*dev).realized {
            let fail = match device_realize(dev, dc, &mut local_err, errp) {
                Ok(()) => {
                    assert!(local_err.is_null());
                    return;
                }
                Err(fail) => fail,
            };

            if let RealizeFail::ChildRealize = fail {
                for_each_child_bus(dev, |bus| {
                    qbus_unrealize(bus);
                    true
                });

                let vmsd = qdev_get_vmsd(dev);
                if !vmsd.is_null() {
                    vmstate_unregister(vmstate_if(dev), vmsd, dev.cast());
                }
            }
            if let RealizeFail::ChildRealize | RealizeFail::PostRealize = fail {
                glib_sys::g_free((*dev).canonical_path.cast());
                (*dev).canonical_path = ptr::null_mut();
                if let Some(unrealize) = (*dc).unrealize {
                    unrealize(dev);
                }
            }
            error_propagate(errp, local_err);
        } else if !value && (*dev).realized {
            // Change the value so that any concurrent users are aware that
            // the device is going to be unrealized
            AtomicBool::from_ptr(&raw mut (*dev).realized).store(value, Ordering::Relaxed);
            // Ensure that concurrent users see this update prior to any
            // other changes done by unrealize.
            fence(Ordering::Release);

            for_each_child_bus(dev, |bus| {
                qbus_unrealize(bus);
                true
            });
            let vmsd = qdev_get_vmsd(dev);
            if !vmsd.is_null() {
                vmstate_unregister(vmstate_if(dev), vmsd, dev.cast());
            }
            if let Some(unrealize) = (*dc).unrealize {
                unrealize(dev);
            }
            (*dev).pending_deleted_event = true;
            listeners_unrealize_reverse(dev);
        }
    }
}

/// `qbus_is_hotpluggable`
///
/// # Safety
///
/// `bus` must be a valid bus.
unsafe fn qbus_is_hotpluggable(bus: *mut BusState) -> bool {
    unsafe {
        let plug_handler: *const HotplugHandler = (*bus).hotplug_handler;
        if plug_handler.is_null() {
            return false;
        }
        let hdc = interface_class::<HotplugHandlerClass>(
            object_get_class(plug_handler.cast_mut().cast()),
            TYPE_HOTPLUG_HANDLER,
            c"qbus_is_hotpluggable",
        );
        match (*hdc).is_hotpluggable_bus {
            Some(f) => f(plug_handler.cast_mut(), bus),
            None => true,
        }
    }
}

unsafe extern "C" fn device_get_hotpluggable(obj: *mut Object, _errp: *mut *mut Error) -> bool {
    unsafe {
        let dc = device_get_class(obj.cast());
        let dev = obj.cast::<DeviceState>();

        (*dc).hotpluggable
            && ((*dev).parent_bus.is_null() || qbus_is_hotpluggable((*dev).parent_bus))
    }
}

unsafe extern "C" fn device_get_hotplugged(obj: *mut Object, _errp: *mut *mut Error) -> bool {
    unsafe { (*obj.cast::<DeviceState>()).hotplugged != 0 }
}

unsafe extern "C" fn device_initfn(obj: *mut Object) {
    let dev = obj.cast::<DeviceState>();
    unsafe {
        if phase_check(MachineInitPhase::PHASE_MACHINE_READY) {
            (*dev).hotplugged = 1;
            QDEV_HOT_ADDED.store(true, Ordering::Relaxed);
        }

        (*dev).instance_id_alias = -1;
        (*dev).realized = false;
        (*dev).allow_unplug_during_migration = false;

        (*dev).gpios.lh_first = ptr::null_mut();
        (*dev).clocks.lh_first = ptr::null_mut();
    }
}

unsafe extern "C" fn device_post_init(obj: *mut Object) {
    // Note: ordered so that the user's global properties take precedence.
    unsafe {
        object_apply_compat_props(obj);
        qdev_prop_set_globals(obj.cast());
    }
}

/// Unlink device from bus and free the structure.
unsafe extern "C" fn device_finalize(obj: *mut Object) {
    let dev = obj.cast::<DeviceState>();
    unsafe {
        assert!((*dev).unplug_blockers.is_null());

        let mut ngl = (*dev).gpios.lh_first;
        while !ngl.is_null() {
            let next = (*ngl).node.le_next;
            // QLIST_REMOVE(ngl, node)
            if !next.is_null() {
                (*next).node.le_prev = (*ngl).node.le_prev;
            }
            *(*ngl).node.le_prev = next;
            qemu_free_irqs((*ngl).in_, (*ngl).num_in);
            glib_sys::g_free((*ngl).name.cast());
            glib_sys::g_free(ngl.cast());
            // ngl->out irqs are owned by the other end and should not be
            // freed here
            ngl = next;
        }

        qdev_finalize_clocklist(dev);

        // Only send event if the device had been completely realized
        if (*dev).pending_deleted_event {
            assert!(!(*dev).canonical_path.is_null());

            qapi_event_send_device_deleted((*dev).id, (*dev).canonical_path);
            glib_sys::g_free((*dev).canonical_path.cast());
            (*dev).canonical_path = ptr::null_mut();
        }

        glib_sys::g_free((*dev).id.cast());
    }
}

unsafe extern "C" fn device_class_base_init(class: *mut ObjectClass, _data: *const c_void) {
    let klass = class.cast::<DeviceClass>();
    // We explicitly look up properties in the superclasses, so do not
    // propagate them to the subclasses.
    unsafe {
        (*klass).props_ = ptr::null();
        (*klass).props_count_ = 0;
    }
}

unsafe extern "C" fn device_unparent(obj: *mut Object) {
    let dev = obj.cast::<DeviceState>();
    unsafe {
        if (*dev).realized {
            qdev_unrealize(dev);
        }
        // object_unparent takes the bus off the list
        #[allow(clippy::while_immutable_condition)]
        while (*dev).num_child_bus != 0 {
            let bus = (*dev).child_bus.lh_first;
            object_unparent(bus.cast());
        }
        if !(*dev).parent_bus.is_null() {
            bus_remove_child((*dev).parent_bus, dev);
            object_unref((*dev).parent_bus.cast());
            (*dev).parent_bus = ptr::null_mut();
        }
    }
}

unsafe extern "C" fn device_vmstate_if_get_id(obj: *mut VMStateIf) -> *mut c_char {
    unsafe { qdev_get_dev_path(obj.cast()) }
}

unsafe extern "C" fn device_class_init(class: *mut ObjectClass, _data: *const c_void) {
    unsafe {
        let dc = class.cast::<DeviceClass>();
        let vc = interface_class::<VMStateIfClass>(class, TYPE_VMSTATE_IF, c"device_class_init");
        let rc = interface_class::<ResettableClass>(
            class,
            TYPE_RESETTABLE_INTERFACE,
            c"device_class_init",
        );

        (*class).unparent = Some(device_unparent);

        // by default all devices were considered as hotpluggable, so with
        // intent to check it in generic qdev_unplug() /
        // device_set_realized() functions make every device hotpluggable.
        // Devices that shouldn't be hotpluggable, should override it in
        // their class_init()
        (*dc).hotpluggable = true;
        (*dc).user_creatable = true;
        (*vc).get_id = Some(device_vmstate_if_get_id);
        (*rc).get_state = Some(device_get_reset_state);
        (*rc).child_foreach = Some(device_reset_child_foreach);

        // A NULL legacy_reset implies a three-phase reset device. Devices
        // can only be reset using three-phase aware mechanisms, but we still
        // support for transitional purposes leaf classes which set the old
        // legacy_reset method via device_class_set_legacy_reset().
        (*dc).legacy_reset = None;

        object_class_property_add_bool(
            class,
            c"realized".as_ptr(),
            Some(device_get_realized),
            Some(device_set_realized),
        );
        object_class_property_add_bool(
            class,
            c"hotpluggable".as_ptr(),
            Some(device_get_hotpluggable),
            None,
        );
        object_class_property_add_bool(
            class,
            c"hotplugged".as_ptr(),
            Some(device_get_hotplugged),
            None,
        );
        object_class_property_add_link(
            class,
            c"parent_bus".as_ptr(),
            cstr(TYPE_BUS).as_ptr(),
            offset_of!(DeviceState, parent_bus) as isize,
            None,
            0,
        );
    }
}

unsafe extern "C" fn do_legacy_reset(obj: *mut Object, _type: ResetType) {
    unsafe {
        let dc = device_get_class(obj.cast());
        ((*dc).legacy_reset.unwrap())(obj.cast());
    }
}

#[no_mangle]
pub unsafe extern "C" fn device_class_set_legacy_reset(
    dc: *mut DeviceClass,
    dev_reset: DeviceReset,
) {
    // A legacy DeviceClass::reset has identical semantics to the
    // three-phase "hold" method, with no "enter" or "exit" behaviour.
    // Classes that use this legacy function must be leaf classes that do
    // not chain up to their parent class reset.  There is no mechanism for
    // resetting a device that does not use the three-phase APIs, so the
    // only place which calls the legacy_reset hook is do_legacy_reset().
    unsafe {
        let rc = interface_class::<ResettableClass>(
            dc.cast(),
            TYPE_RESETTABLE_INTERFACE,
            c"device_class_set_legacy_reset",
        );

        (*rc).phases.enter = None;
        (*rc).phases.hold = Some(do_legacy_reset);
        (*rc).phases.exit = None;
        (*dc).legacy_reset = dev_reset;
    }
}

#[no_mangle]
pub unsafe extern "C" fn device_class_set_parent_realize(
    dc: *mut DeviceClass,
    dev_realize: DeviceRealize,
    parent_realize: *mut DeviceRealize,
) {
    unsafe {
        *parent_realize = (*dc).realize;
        (*dc).realize = dev_realize;
    }
}

#[no_mangle]
pub unsafe extern "C" fn device_class_set_parent_unrealize(
    dc: *mut DeviceClass,
    dev_unrealize: DeviceUnrealize,
    parent_unrealize: *mut DeviceUnrealize,
) {
    unsafe {
        *parent_unrealize = (*dc).unrealize;
        (*dc).unrealize = dev_unrealize;
    }
}

static MACHINE: AtomicPtr<Object> = AtomicPtr::new(ptr::null_mut());

#[no_mangle]
pub unsafe extern "C" fn qdev_get_machine() -> *mut Object {
    let mut dev = MACHINE.load(Ordering::Acquire);
    if dev.is_null() {
        dev = unsafe { object_resolve_path_component(object_get_root(), c"machine".as_ptr()) };
        // Any call to this function before machine is created is treated
        // as a programming error as of now.
        assert!(!dev.is_null());
        MACHINE.store(dev, Ordering::Release);
    }
    dev
}

#[no_mangle]
pub unsafe extern "C" fn machine_get_container(name: *const c_char) -> *mut Object {
    unsafe {
        let machine = qdev_get_machine();
        let container = object_resolve_path_component(machine, name);
        assert!(!object_dynamic_cast(container, TYPE_CONTAINER.as_ptr()).is_null());
        container
    }
}

static MACHINE_PHASE: AtomicU32 = AtomicU32::new(MachineInitPhase::PHASE_NO_MACHINE as u32);

#[no_mangle]
pub extern "C" fn phase_check(phase: MachineInitPhase) -> bool {
    MACHINE_PHASE.load(Ordering::Relaxed) >= phase as u32
}

#[no_mangle]
pub extern "C" fn phase_advance(phase: MachineInitPhase) {
    assert!(MACHINE_PHASE.load(Ordering::Relaxed) == (phase as u32).wrapping_sub(1));
    MACHINE_PHASE.store(phase as u32, Ordering::Relaxed);
}

pub fn register_types() {
    let interfaces = Box::leak(Box::new([
        InterfaceInfo {
            type_: cstr(TYPE_VMSTATE_IF).as_ptr(),
        },
        InterfaceInfo {
            type_: cstr(TYPE_RESETTABLE_INTERFACE).as_ptr(),
        },
        InterfaceInfo::default(),
    ]));
    let info = Box::leak(Box::new(TypeInfo {
        name: cstr(TYPE_DEVICE).as_ptr(),
        parent: cstr(TYPE_OBJECT).as_ptr(),
        instance_size: size_of::<DeviceState>(),
        instance_init: Some(device_initfn),
        instance_post_init: Some(device_post_init),
        instance_finalize: Some(device_finalize),
        class_base_init: Some(device_class_base_init),
        class_init: Some(device_class_init),
        abstract_: true,
        class_size: size_of::<DeviceClass>(),
        interfaces: interfaces.as_ptr(),
        ..Default::default()
    }));
    // SAFETY: the type info lives forever
    unsafe {
        type_register_static(info);
    }
}
