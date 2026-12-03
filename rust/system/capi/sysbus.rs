// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! System bus and sysbus devices: the C API of hw/core/sysbus.c.

use std::{
    ffi::{c_char, c_int, c_void, CStr, CString},
    mem::size_of,
    ptr,
    sync::atomic::{AtomicPtr, Ordering},
};

use hwcore_sys::{
    machine_get_container, qbus_init, qdev_connect_gpio_out_named, qdev_fw_name,
    qdev_get_gpio_out_connector, qdev_init_gpio_out_named, qdev_pass_gpios, qdev_realize,
    qdev_realize_and_unref, qemu_irq, BusClass, BusState, DeviceClass, DeviceState, TYPE_BUS,
    TYPE_DEVICE,
};
use qom_sys::{
    object_child_foreach, object_dynamic_cast, object_dynamic_cast_assert, object_get_class,
    object_property_find, type_register_static, Object, ObjectClass, TypeInfo,
};
use system_sys::{
    get_system_memory, hwaddr, memory_region_add_subregion, memory_region_add_subregion_overlap,
    memory_region_del_subregion, FindSysbusDeviceFunc, MemoryRegion, SysBusDevice,
    SysBusDeviceClass, QDEV_MAX_MMIO, QDEV_MAX_PIO, SYSBUS_DEVICE_GPIO_IRQ,
    TYPE_DYNAMIC_SYS_BUS_DEVICE, TYPE_SYSTEM_BUS, TYPE_SYS_BUS_DEVICE,
};
use util_sys::Error;

fn cstr(bytes: &'static [u8]) -> &'static CStr {
    CStr::from_bytes_with_nul(bytes).unwrap()
}

/// A copy of `s` allocated with `g_malloc`.
fn g_strdup(s: &str) -> *mut c_char {
    let s = CString::new(s).unwrap();
    // SAFETY: s is a valid C string
    unsafe { glib_sys::g_strdup(s.as_ptr()) }
}

/// `OBJECT_CHECK(T, obj, name)`
///
/// # Safety
///
/// `obj` must be a valid object of type `name`.
unsafe fn object_check<T>(obj: *mut Object, name: &'static [u8], func: &CStr) -> *mut T {
    unsafe {
        object_dynamic_cast_assert(
            obj,
            cstr(name).as_ptr(),
            c"rust/system/capi/sysbus.rs".as_ptr(),
            0,
            func.as_ptr(),
        )
    }
    .cast()
}

/// `DEVICE(dev)`
///
/// # Safety
///
/// `dev` must be a valid sysbus device.
unsafe fn device(dev: *const SysBusDevice, func: &CStr) -> *mut DeviceState {
    unsafe { object_check(dev.cast_mut().cast(), TYPE_DEVICE, func) }
}

/// `SYS_BUS_DEVICE(dev)`
///
/// # Safety
///
/// `dev` must be a valid sysbus device.
unsafe fn sys_bus_device(dev: *mut DeviceState, func: &CStr) -> *mut SysBusDevice {
    unsafe { object_check(dev.cast(), TYPE_SYS_BUS_DEVICE, func) }
}

/// The function and its opaque for `find_sysbus_device`.
struct SysBusFind {
    opaque: *mut c_void,
    func: FindSysbusDeviceFunc,
}

/// Run `func()` for every sysbus device, traverse the tree for everything else
unsafe extern "C" fn find_sysbus_device(obj: *mut Object, opaque: *mut c_void) -> c_int {
    unsafe {
        let find = opaque.cast::<SysBusFind>();
        let sbdev: *mut SysBusDevice =
            object_dynamic_cast(obj, cstr(TYPE_SYS_BUS_DEVICE).as_ptr()).cast();

        if sbdev.is_null() {
            // Container, traverse it for children
            return object_child_foreach(obj, Some(find_sysbus_device), opaque);
        }

        ((*find).func.unwrap())(sbdev, (*find).opaque);
    }
    0
}

/// Loop through all dynamically created sysbus devices and call `func()` for
/// each instance.
#[no_mangle]
pub unsafe extern "C" fn foreach_dynamic_sysbus_device(
    func: FindSysbusDeviceFunc,
    opaque: *mut c_void,
) {
    let mut find = SysBusFind { opaque, func };
    let find: *mut c_void = (&raw mut find).cast();

    // Loop through all sysbus devices that were spawned outside the machine
    unsafe {
        for container in [c"peripheral", c"peripheral-anon"] {
            find_sysbus_device(machine_get_container(container.as_ptr()), find);
        }
    }
}

unsafe extern "C" fn system_bus_class_init(klass: *mut ObjectClass, _data: *const c_void) {
    let k = klass.cast::<BusClass>();

    unsafe {
        #[cfg(CONFIG_HMP)]
        {
            (*k).print_dev = Some(sysbus_dev_print);
        }
        (*k).get_fw_dev_path = Some(sysbus_get_fw_dev_path);
    }
}

/// Check whether an IRQ source exists
#[no_mangle]
pub unsafe extern "C" fn sysbus_has_irq(dev: *const SysBusDevice, n: c_int) -> bool {
    let irq = cstr(SYSBUS_DEVICE_GPIO_IRQ).to_str().unwrap();
    let prop = CString::new(format!("{irq}[{n}]")).unwrap();

    let r = unsafe { object_property_find(dev.cast_mut().cast(), prop.as_ptr()) };

    !r.is_null()
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_is_irq_connected(dev: *const SysBusDevice, n: c_int) -> bool {
    unsafe { !sysbus_get_connected_irq(dev, n).is_null() }
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_get_connected_irq(dev: *const SysBusDevice, n: c_int) -> qemu_irq {
    unsafe {
        let d = device(dev, c"sysbus_get_connected_irq");
        qdev_get_gpio_out_connector(d, cstr(SYSBUS_DEVICE_GPIO_IRQ).as_ptr(), n)
    }
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_connect_irq(dev: *mut SysBusDevice, n: c_int, irq: qemu_irq) {
    unsafe {
        qdev_connect_gpio_out_named(
            device(dev, c"sysbus_connect_irq"),
            cstr(SYSBUS_DEVICE_GPIO_IRQ).as_ptr(),
            n,
            irq,
        );
    }
}

/// Check whether an MMIO region exists
#[no_mangle]
pub unsafe extern "C" fn sysbus_has_mmio(dev: *const SysBusDevice, n: u32) -> bool {
    unsafe { i64::from(n) < i64::from((*dev).num_mmio) }
}

/// The MMIO region `n` of `dev`.
///
/// # Safety
///
/// `dev` must be a valid sysbus device, and `n` less than `QDEV_MAX_MMIO`.
unsafe fn mmio(dev: *mut SysBusDevice, n: c_int) -> *mut system_sys::SysBusDevice__bindgen_ty_1 {
    unsafe { (&raw mut (*dev).mmio).cast::<system_sys::SysBusDevice__bindgen_ty_1>() }
        .wrapping_add(usize::try_from(n).unwrap())
}

unsafe fn sysbus_mmio_map_common(
    dev: *mut SysBusDevice,
    n: c_int,
    addr: hwaddr,
    may_overlap: bool,
    priority: c_int,
) {
    unsafe {
        assert!(n >= 0 && n < (*dev).num_mmio);
        let mmio = mmio(dev, n);

        if (*mmio).addr == addr {
            // ??? region already mapped here.
            return;
        }
        if (*mmio).addr != hwaddr::MAX {
            // Unregister previous mapping.
            memory_region_del_subregion(get_system_memory(), (*mmio).memory);
        }
        (*mmio).addr = addr;
        if may_overlap {
            memory_region_add_subregion_overlap(
                get_system_memory(),
                addr,
                (*mmio).memory,
                priority,
            );
        } else {
            memory_region_add_subregion(get_system_memory(), addr, (*mmio).memory);
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_mmio_map(dev: *mut SysBusDevice, n: c_int, addr: hwaddr) {
    unsafe {
        sysbus_mmio_map_common(dev, n, addr, false, 0);
    }
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_mmio_map_name(
    dev: *mut SysBusDevice,
    name: *const c_char,
    addr: hwaddr,
) -> c_int {
    unsafe {
        let name = CStr::from_ptr(name);
        for i in 0..(*dev).num_mmio {
            if CStr::from_ptr((*(*mmio(dev, i)).memory).name) == name {
                sysbus_mmio_map(dev, i, addr);
                return i;
            }
        }
    }
    -1
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_mmio_map_overlap(
    dev: *mut SysBusDevice,
    n: c_int,
    addr: hwaddr,
    priority: c_int,
) {
    unsafe {
        sysbus_mmio_map_common(dev, n, addr, true, priority);
    }
}

/// Request an IRQ source.  The actual IRQ object may be populated later.
#[no_mangle]
pub unsafe extern "C" fn sysbus_init_irq(dev: *mut SysBusDevice, p: *mut qemu_irq) {
    unsafe {
        qdev_init_gpio_out_named(
            device(dev, c"sysbus_init_irq"),
            p,
            cstr(SYSBUS_DEVICE_GPIO_IRQ).as_ptr(),
            1,
        );
    }
}

/// Pass IRQs from a target device.
#[no_mangle]
pub unsafe extern "C" fn sysbus_pass_irq(dev: *mut SysBusDevice, target: *mut SysBusDevice) {
    unsafe {
        qdev_pass_gpios(
            device(target, c"sysbus_pass_irq"),
            device(dev, c"sysbus_pass_irq"),
            cstr(SYSBUS_DEVICE_GPIO_IRQ).as_ptr(),
        );
    }
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_init_mmio(dev: *mut SysBusDevice, memory: *mut MemoryRegion) {
    unsafe {
        assert!((*dev).num_mmio < QDEV_MAX_MMIO as c_int);
        let n = (*dev).num_mmio;
        (*dev).num_mmio += 1;
        let mmio = mmio(dev, n);
        (*mmio).addr = hwaddr::MAX;
        (*mmio).memory = memory;
    }
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_mmio_get_region(
    dev: *const SysBusDevice,
    n: c_int,
) -> *mut MemoryRegion {
    assert!(n >= 0 && n < QDEV_MAX_MMIO as c_int);
    unsafe { (*mmio(dev.cast_mut(), n)).memory }
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_init_ioports(dev: *mut SysBusDevice, mut ioport: u32, size: u32) {
    for _ in 0..size {
        unsafe {
            assert!((*dev).num_pio < QDEV_MAX_PIO as c_int);
            let n = usize::try_from((*dev).num_pio).unwrap();
            (*dev).pio[n] = ioport;
            (*dev).num_pio += 1;
        }
        ioport += 1;
    }
}

/// The purpose of preserving this empty realize function is to prevent the
/// `parent_realize` field of some subclasses from being set to NULL to break
/// the normal init/realize of some devices.
unsafe extern "C" fn sysbus_device_realize(_dev: *mut DeviceState, _errp: *mut *mut Error) {}

#[no_mangle]
pub unsafe extern "C" fn sysbus_realize(dev: *mut SysBusDevice, errp: *mut *mut Error) -> bool {
    unsafe { qdev_realize(device(dev, c"sysbus_realize"), sysbus_get_default(), errp) }
}

#[no_mangle]
pub unsafe extern "C" fn sysbus_realize_and_unref(
    dev: *mut SysBusDevice,
    errp: *mut *mut Error,
) -> bool {
    unsafe {
        qdev_realize_and_unref(
            device(dev, c"sysbus_realize_and_unref"),
            sysbus_get_default(),
            errp,
        )
    }
}

#[cfg(CONFIG_HMP)]
extern "C" {
    fn monitor_hmp_printf(hmp: *mut hwcore_sys::MonitorHMP, fmt: *const c_char, ...) -> c_int;
}

#[cfg(CONFIG_HMP)]
unsafe extern "C" fn sysbus_dev_print(
    hmp: *mut hwcore_sys::MonitorHMP,
    dev: *mut DeviceState,
    indent: c_int,
) {
    unsafe {
        let s = sys_bus_device(dev, c"sysbus_dev_print");
        let indent = usize::try_from(indent).unwrap_or(0);

        for i in 0..(*s).num_mmio {
            let mmio = mmio(s, i);
            let addr = (*mmio).addr;
            let size = system_sys::memory_region_size((*mmio).memory);
            let line =
                CString::new(format!("{:indent$}mmio {addr:016x}/{size:016x}\n", "")).unwrap();
            monitor_hmp_printf(hmp, c"%s".as_ptr(), line.as_ptr());
        }
    }
}

unsafe extern "C" fn sysbus_get_fw_dev_path(dev: *mut DeviceState) -> *mut c_char {
    unsafe {
        let s = sys_bus_device(dev, c"sysbus_get_fw_dev_path");
        let sbc = object_get_class(s.cast()).cast::<SysBusDeviceClass>();
        let fw_name = CStr::from_ptr(qdev_fw_name(dev)).to_string_lossy();

        if let Some(explicit_ofw_unit_address) = (*sbc).explicit_ofw_unit_address {
            let addr = explicit_ofw_unit_address(s);
            if !addr.is_null() {
                let fw_dev_path = g_strdup(&format!(
                    "{fw_name}@{}",
                    CStr::from_ptr(addr).to_string_lossy()
                ));
                glib_sys::g_free(addr.cast());
                return fw_dev_path;
            }
        }
        if (*s).num_mmio != 0 {
            return g_strdup(&format!("{fw_name}@{:016x}", (*s).mmio[0].addr));
        }
        if (*s).num_pio != 0 {
            return g_strdup(&format!("{fw_name}@i{:04x}", (*s).pio[0]));
        }
        glib_sys::g_strdup(qdev_fw_name(dev))
    }
}

unsafe extern "C" fn sysbus_device_class_init(klass: *mut ObjectClass, _data: *const c_void) {
    let k = klass.cast::<DeviceClass>();

    unsafe {
        (*k).realize = Some(sysbus_device_realize);
        (*k).bus_type = cstr(TYPE_SYSTEM_BUS).as_ptr();
        // device_add plugs devices into a suitable bus.  For "real" buses,
        // that actually connects the device.  For sysbus, the connections
        // need to be made separately, and device_add can't do that.  The
        // device would be left unconnected, and will probably not work
        //
        // However, a few machines can handle device_add/-device with
        // a few specific sysbus devices. In those cases, the device
        // subclass needs to override it and set user_creatable=true.
        (*k).user_creatable = false;
    }
}

static MAIN_SYSTEM_BUS: AtomicPtr<BusState> = AtomicPtr::new(ptr::null_mut());

fn main_system_bus_create() {
    // assign main_system_bus before qbus_init()
    // in order to make "if (bus != sysbus_get_default())" work
    // SAFETY: g_malloc0 aborts rather than return NULL
    let bus = unsafe { glib_sys::g_malloc0(size_of::<BusState>()) }.cast::<BusState>();
    MAIN_SYSTEM_BUS.store(bus, Ordering::Relaxed);
    // SAFETY: bus is zeroed memory large enough for a BusState
    unsafe {
        qbus_init(
            bus.cast(),
            size_of::<BusState>(),
            cstr(TYPE_SYSTEM_BUS).as_ptr(),
            ptr::null_mut(),
            c"main-system-bus".as_ptr(),
        );
        (*bus.cast::<Object>()).free = Some(glib_sys::g_free);
    }
}

#[no_mangle]
pub extern "C" fn sysbus_get_default() -> *mut BusState {
    if MAIN_SYSTEM_BUS.load(Ordering::Relaxed).is_null() {
        main_system_bus_create();
    }
    MAIN_SYSTEM_BUS.load(Ordering::Relaxed)
}

unsafe extern "C" fn dynamic_sysbus_device_class_init(
    klass: *mut ObjectClass,
    _data: *const c_void,
) {
    let k = klass.cast::<DeviceClass>();

    unsafe {
        (*k).user_creatable = true;
        (*k).hotpluggable = false;
    }
}

pub fn register_types() {
    let types = Box::leak(Box::new([
        TypeInfo {
            name: cstr(TYPE_SYSTEM_BUS).as_ptr(),
            parent: cstr(TYPE_BUS).as_ptr(),
            instance_size: size_of::<BusState>(),
            class_init: Some(system_bus_class_init),
            ..Default::default()
        },
        TypeInfo {
            name: cstr(TYPE_SYS_BUS_DEVICE).as_ptr(),
            parent: cstr(TYPE_DEVICE).as_ptr(),
            instance_size: size_of::<SysBusDevice>(),
            abstract_: true,
            class_size: size_of::<SysBusDeviceClass>(),
            class_init: Some(sysbus_device_class_init),
            ..Default::default()
        },
        TypeInfo {
            name: cstr(TYPE_DYNAMIC_SYS_BUS_DEVICE).as_ptr(),
            parent: cstr(TYPE_SYS_BUS_DEVICE).as_ptr(),
            class_init: Some(dynamic_sysbus_device_class_init),
            abstract_: true,
            ..Default::default()
        },
    ]));
    for info in types.iter() {
        // SAFETY: the type infos live forever
        unsafe {
            type_register_static(info);
        }
    }
}
