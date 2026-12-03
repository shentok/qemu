// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Ownership and initialization of the machine object.
//!
//! C still selects the machine class.  This module owns the reference
//! returned by `object_new_with_class()`, keeps the machine attached to the
//! QOM root, and initializes its containers, page size, and guest memory.

use std::os::raw::c_int;
use std::sync::Mutex;

use hwcore_sys::sysbus_get_default;
use qom::{
    bindings::{
        object_get_root, object_new_with_class, object_property_add_child,
        object_property_add_new_container, object_unparent, Object as QomObject, ObjectClass,
    },
    Object, ObjectDeref, Ref,
};

// Declared in system/memory-internal.h, which pulls in internal types.
unsafe extern "C" {
    fn machine_memory_init();
    fn set_preferred_target_page_bits(bits: c_int) -> bool;
}

static MACHINE: Mutex<Option<Ref<Object>>> = Mutex::new(None);

/// The C-visible global.  Only this module writes it.
#[no_mangle]
pub static mut current_machine: *mut QomObject = std::ptr::null_mut();

/// Create the machine and take ownership of its QOM reference.
///
/// The machine is added to the QOM root, which takes another reference.
/// The caller must hold the BQL.
#[no_mangle]
pub unsafe extern "C" fn qemu_machine_create(
    class: *mut ObjectClass,
    minimum_page_bits: c_int,
) -> *mut QomObject {
    let mut slot = MACHINE.lock().unwrap();
    assert!(slot.is_none(), "machine created twice");

    // SAFETY: object_new_with_class() returns an owned reference, and the
    // caller guarantees that `class` is a valid machine class.
    let machine =
        unsafe { Ref::from_raw(object_new_with_class(class).cast::<Object>().cast_const()) };

    let ptr = machine.as_mut_ptr::<Object>().cast::<QomObject>();

    // SAFETY: `ptr` is the newly created machine.  Publish it before
    // initializing its containers and guest memory, which may consult the
    // current machine.
    unsafe {
        current_machine = ptr;
        object_property_add_child(object_get_root(), c"machine".as_ptr(), ptr);
    }

    // SAFETY: the containers are added to the newly created machine, and the
    // default system bus is attached to the "unattached" container for QOM
    // visibility.  The bus keeps its own static reference.
    unsafe {
        let unattached = object_property_add_new_container(ptr, c"unattached".as_ptr());
        object_property_add_new_container(ptr, c"peripheral".as_ptr());
        object_property_add_new_container(ptr, c"peripheral-anon".as_ptr());
        object_property_add_child(
            unattached,
            c"sysbus".as_ptr(),
            sysbus_get_default().cast::<QomObject>(),
        );
    }

    // SAFETY: the target page size must be fixed before guest memory is
    // initialized.
    unsafe {
        if minimum_page_bits != 0 {
            assert!(
                set_preferred_target_page_bits(minimum_page_bits),
                "machine requires a page size smaller than the target's fixed page size"
            );
        }
        machine_memory_init();
    }

    *slot = Some(machine);
    ptr
}

/// Detach the machine from the QOM root and keep it alive until process exit.
///
/// QOM device finalization queues RCU callbacks that can run after
/// `qemu_cleanup()` has returned.  Those callbacks dereference
/// `current_machine` through `current_accel()`, so releasing the last machine
/// reference here is not safe: QEMU's teardown does not quiesce them.
///
/// The caller must hold the BQL.
#[no_mangle]
pub unsafe extern "C" fn qemu_machine_destroy() {
    let machine = MACHINE.lock().unwrap().take();

    if let Some(machine) = machine {
        let ptr = machine.as_mut_ptr::<Object>().cast::<QomObject>();

        // SAFETY: the machine was added to the QOM root in
        // qemu_machine_create().
        unsafe {
            object_unparent(ptr);
        }

        // Keep `current_machine` and the machine allocation valid for RCU
        // callbacks that outlive the main thread.
        std::mem::forget(machine);
    }
}
