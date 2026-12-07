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

/// `QEMUCursor` from `include/ui/console.h`.
///
/// The pixel data is a flexible array member that follows the header.
#[repr(C)]
pub struct QEMUCursor {
    pub width: u16,
    pub height: u16,
    pub hot_x: c_int,
    pub hot_y: c_int,
    pub refcount: c_int,
    pub data: [u32; 0],
}

impl QEMUCursor {
    /// The cursor's RGBA pixel data, which follows the header.
    pub fn data_ptr(&mut self) -> *mut u32 {
        self.data.as_mut_ptr()
    }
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

/// `QEMUGLParams` from `include/ui/console.h`.
#[cfg(VIRGL)]
#[repr(C)]
pub struct QemuGLParams {
    pub major_ver: c_int,
    pub minor_ver: c_int,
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
    fn cursor_alloc(width: u16, height: u16) -> *mut QEMUCursor;
    fn cursor_unref(cursor: *mut QEMUCursor);
    fn qemu_console_set_cursor(con: *mut QemuConsole, cursor: *mut QEMUCursor);
    fn qemu_console_set_mouse(con: *mut QemuConsole, x: c_int, y: c_int, on: bool);

    #[cfg(VIRGL)]
    fn qemu_console_resize(con: *mut QemuConsole, width: c_int, height: c_int);
    #[cfg(VIRGL)]
    fn qemu_console_gl_scanout_texture(
        con: *mut QemuConsole,
        backing_id: u32,
        backing_y_0_top: bool,
        backing_width: u32,
        backing_height: u32,
        x: u32,
        y: u32,
        width: u32,
        height: u32,
        d3d_tex2d: *mut c_void,
    );
    #[cfg(VIRGL)]
    fn qemu_console_gl_update(con: *mut QemuConsole, x: u32, y: u32, width: u32, height: u32);
    #[cfg(VIRGL)]
    fn qemu_console_gl_scanout_disable(con: *mut QemuConsole);
    #[cfg(VIRGL)]
    fn qemu_console_gl_ctx_create(con: *mut QemuConsole, params: *mut QemuGLParams) -> *mut c_void;
    #[cfg(VIRGL)]
    fn qemu_console_gl_ctx_destroy(con: *mut QemuConsole, ctx: *mut c_void);
    #[cfg(VIRGL)]
    fn qemu_console_gl_ctx_make_current(con: *mut QemuConsole, ctx: *mut c_void) -> c_int;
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

/// Allocate a cursor with uninitialized pixel data.
pub unsafe fn alloc_cursor(width: u16, height: u16) -> *mut QEMUCursor {
    unsafe { cursor_alloc(width, height) }
}

/// Drop a reference to a cursor.
pub unsafe fn unref_cursor(cursor: *mut QEMUCursor) {
    unsafe { cursor_unref(cursor) };
}

/// Show `cursor` on the console's scanout.
///
/// The console takes its own reference to the cursor.
pub unsafe fn set_cursor(con: *mut QemuConsole, cursor: *mut QEMUCursor) {
    unsafe { qemu_console_set_cursor(con, cursor) };
}

/// Show or hide the mouse pointer at `x`/`y`.
pub unsafe fn set_mouse(con: *mut QemuConsole, x: c_int, y: c_int, on: bool) {
    unsafe { qemu_console_set_mouse(con, x, y, on) };
}

/// Create a GL context on the console for virglrenderer.
#[cfg(VIRGL)]
pub unsafe fn gl_ctx_create(con: *mut QemuConsole, params: &mut QemuGLParams) -> *mut c_void {
    unsafe { qemu_console_gl_ctx_create(con, params) }
}

/// Destroy a GL context created with [`gl_ctx_create`].
#[cfg(VIRGL)]
pub unsafe fn gl_ctx_destroy(con: *mut QemuConsole, ctx: *mut c_void) {
    unsafe { qemu_console_gl_ctx_destroy(con, ctx) };
}

/// Make a GL context current, returning 0 on success.
#[cfg(VIRGL)]
pub unsafe fn gl_ctx_make_current(con: *mut QemuConsole, ctx: *mut c_void) -> i32 {
    unsafe { qemu_console_gl_ctx_make_current(con, ctx) }
}

/// Resize the console's window.
#[cfg(VIRGL)]
pub unsafe fn resize(con: *mut QemuConsole, width: i32, height: i32) {
    unsafe { qemu_console_resize(con, width, height) };
}

/// Show a host texture on the console's scanout.
#[cfg(VIRGL)]
#[allow(clippy::too_many_arguments)]
pub unsafe fn gl_scanout_texture(
    con: *mut QemuConsole,
    backing_id: u32,
    backing_y_0_top: bool,
    backing_width: u32,
    backing_height: u32,
    x: u32,
    y: u32,
    width: u32,
    height: u32,
    d3d_tex2d: *mut c_void,
) {
    unsafe {
        qemu_console_gl_scanout_texture(
            con,
            backing_id,
            backing_y_0_top,
            backing_width,
            backing_height,
            x,
            y,
            width,
            height,
            d3d_tex2d,
        )
    };
}

/// Tell the display that the GL scanout changed.
#[cfg(VIRGL)]
pub unsafe fn gl_update(con: *mut QemuConsole, x: u32, y: u32, width: u32, height: u32) {
    unsafe { qemu_console_gl_update(con, x, y, width, height) };
}

/// Stop showing the console's GL scanout.
#[cfg(VIRGL)]
pub unsafe fn gl_scanout_disable(con: *mut QemuConsole) {
    unsafe { qemu_console_gl_scanout_disable(con) };
}
