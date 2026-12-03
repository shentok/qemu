// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The C API of parts of the system emulator, implemented in Rust.
//!
//! The functions mirror the C code they replace, on the C structures,
//! whose layout C code relies on.  `sysbus_create_varargs` stays in C, in
//! hw/core/sysbus-helpers.c, as Rust cannot define variadic functions.

#![allow(clippy::missing_safety_doc)]

mod machine;
mod sysbus;

/// `module_init` for the types defined here.
unsafe extern "C" fn register_types() {
    sysbus::register_types();
}

#[used]
#[link_section = ".init_array"]
static REGISTER_TYPES: unsafe extern "C" fn() = {
    unsafe extern "C" fn ctor() {
        // SAFETY: called once, at startup
        unsafe {
            util_sys::register_module_init(
                Some(register_types),
                util_sys::module_init_type::MODULE_INIT_QOM,
            );
        }
    }
    ctor
};
