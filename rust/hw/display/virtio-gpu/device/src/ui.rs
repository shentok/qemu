// SPDX-License-Identifier: GPL-2.0-or-later

//! Minimal bindings to the QEMU display console.
//!
//! The full `ui/console.h` header pulls in a large part of the UI and QOM
//! machinery.  The device only needs a handful of opaque handles and entry
//! points, so they are declared here by hand instead of running bindgen over
//! the header.

use std::ffi::{c_int, c_void};

/// Opaque `QemuConsole`.
#[repr(C)]
pub struct QemuConsole {
    _private: [u8; 0],
}

/// Opaque `DisplaySurface`.
#[repr(C)]
pub struct DisplaySurface {
    _private: [u8; 0],
}

/// `QemuUIInfo` from `include/ui/console.h`.
#[repr(C)]
pub struct QemuUIInfo {
    pub width_mm: u16,
    pub height_mm: u16,
    pub xoff: i32,
    pub yoff: i32,
    pub width: u32,
    pub height: u32,
    pub refresh_rate: u32,
}

/// `GraphicHwOps` from `include/ui/console.h`.
#[repr(C)]
pub struct GraphicHwOps {
    pub get_flags: Option<unsafe extern "C" fn(*mut c_void) -> c_int>,
    pub invalidate: Option<unsafe extern "C" fn(*mut c_void)>,
    pub gfx_update: Option<unsafe extern "C" fn(*mut c_void) -> bool>,
    pub text_update: Option<unsafe extern "C" fn(*mut c_void, *mut u32)>,
    pub ui_info: Option<unsafe extern "C" fn(*mut c_void, u32, *mut QemuUIInfo)>,
    pub gl_block: Option<unsafe extern "C" fn(*mut c_void, bool)>,
}

unsafe extern "C" {
    fn qemu_graphic_console_create(
        dev: *mut c_void,
        head: u32,
        ops: *const GraphicHwOps,
        opaque: *mut c_void,
    ) -> *mut QemuConsole;
    fn qemu_graphic_console_close(con: *mut QemuConsole);
    fn qemu_console_set_surface(con: *mut QemuConsole, surface: *mut DisplaySurface);
    fn qemu_console_update(con: *mut QemuConsole, x: c_int, y: c_int, w: c_int, h: c_int);
    fn qemu_create_displaysurface_from(
        width: c_int,
        height: c_int,
        format: u32,
        linesize: c_int,
        data: *mut u8,
    ) -> *mut DisplaySurface;
    fn qemu_free_displaysurface(surface: *mut DisplaySurface);
}

/// Create the console for one scanout.
pub unsafe fn create_console(
    dev: *mut c_void,
    head: u32,
    ops: &'static GraphicHwOps,
    opaque: *mut c_void,
) -> *mut QemuConsole {
    unsafe { qemu_graphic_console_create(dev, head, ops, opaque) }
}

/// Destroy a console created with [`create_console`].
pub unsafe fn close_console(con: *mut QemuConsole) {
    unsafe { qemu_graphic_console_close(con) };
}

/// Set (or, with a null surface, clear) the console's display surface.
///
/// The console takes ownership of `surface`.
pub unsafe fn set_surface(con: *mut QemuConsole, surface: *mut DisplaySurface) {
    unsafe { qemu_console_set_surface(con, surface) };
}

/// Tell the display that a rectangle of the console's surface changed.
pub unsafe fn update(con: *mut QemuConsole, x: i32, y: i32, width: i32, height: i32) {
    unsafe { qemu_console_update(con, x, y, width, height) };
}

/// Create a display surface that shows `width` x `height` pixels of `data`.
///
/// `data` must remain valid and unchanged until the console drops the
/// surface.
pub unsafe fn create_surface(
    width: i32,
    height: i32,
    format: u32,
    linesize: i32,
    data: *mut u8,
) -> *mut DisplaySurface {
    unsafe { qemu_create_displaysurface_from(width, height, format, linesize, data) }
}

/// Free a surface that was never handed to a console.
pub unsafe fn free_surface(surface: *mut DisplaySurface) {
    unsafe { qemu_free_displaysurface(surface) };
}
