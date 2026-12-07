// SPDX-License-Identifier: GPL-2.0-or-later

//! Minimal hand-written bindings to `virglrenderer`.
//!
//! `virglrenderer.h` is small enough that the handful of declarations the
//! device needs are written out here instead of running bindgen over the
//! header.  This also keeps the compiler flags needed to find the header out
//! of the Rust crate: the symbols are resolved by the final QEMU link, which
//! already links virglrenderer when the C device is built.

use std::ffi::{c_char, c_int, c_void};

/// The `VIRGL_RENDERER_CALLBACKS_VERSION` implemented by [`Callbacks`].
pub const CALLBACKS_VERSION: c_int = 3;

pub const FENCE_FLAG_MERGEABLE: u32 = 1;

/// `virgl_renderer_gl_ctx_param`.
#[repr(C)]
pub struct GlCtxParam {
    pub version: c_int,
    pub shared: bool,
    pub major_ver: c_int,
    pub minor_ver: c_int,
    pub compat_ctx: c_int,
}

/// `virgl_renderer_callbacks`, version 3.
#[repr(C)]
pub struct Callbacks {
    pub version: c_int,
    pub write_fence: Option<unsafe extern "C" fn(*mut c_void, u32)>,
    pub create_gl_context:
        Option<unsafe extern "C" fn(*mut c_void, c_int, *mut GlCtxParam) -> *mut c_void>,
    pub destroy_gl_context: Option<unsafe extern "C" fn(*mut c_void, *mut c_void)>,
    pub make_current: Option<unsafe extern "C" fn(*mut c_void, c_int, *mut c_void) -> c_int>,
    pub get_drm_fd: Option<unsafe extern "C" fn(*mut c_void) -> c_int>,
    pub write_context_fence: Option<unsafe extern "C" fn(*mut c_void, u32, u32, u64)>,
}

/// `virgl_renderer_resource_create_args`.
#[repr(C)]
#[derive(Default)]
pub struct ResourceCreateArgs {
    pub handle: u32,
    pub target: u32,
    pub format: u32,
    pub bind: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub array_size: u32,
    pub last_level: u32,
    pub nr_samples: u32,
    pub flags: u32,
}

/// `virgl_renderer_resource_info`.
#[repr(C)]
#[derive(Default)]
pub struct ResourceInfo {
    pub handle: u32,
    pub virgl_format: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub flags: u32,
    pub tex_id: u32,
    pub stride: u32,
    pub drm_fourcc: c_int,
    pub fd: c_int,
}

/// `virgl_renderer_resource_info_ext`.
#[repr(C)]
#[derive(Default)]
pub struct ResourceInfoExt {
    pub version: c_int,
    pub base: ResourceInfo,
    pub has_dmabuf_export: bool,
    pub planes: c_int,
    pub modifiers: u64,
    pub d3d_tex2d: *mut c_void,
}

unsafe extern "C" {
    pub fn virgl_renderer_init(
        cookie: *mut c_void,
        flags: c_int,
        callbacks: *mut Callbacks,
    ) -> c_int;
    pub fn virgl_renderer_cleanup(cookie: *mut c_void);
    pub fn virgl_renderer_reset();
    pub fn virgl_renderer_poll();
    pub fn virgl_renderer_force_ctx_0();

    pub fn virgl_renderer_create_fence(client_fence_id: u32, ctx_id: u32) -> c_int;
    pub fn virgl_renderer_context_create_fence(
        ctx_id: u32,
        flags: u32,
        ring_idx: u32,
        fence_id: u64,
    ) -> c_int;

    pub fn virgl_renderer_context_create(handle: u32, nlen: u32, name: *const c_char) -> c_int;
    pub fn virgl_renderer_context_create_with_flags(
        handle: u32,
        flags: u32,
        nlen: u32,
        name: *const c_char,
    ) -> c_int;
    pub fn virgl_renderer_context_destroy(handle: u32);

    pub fn virgl_renderer_submit_cmd(buffer: *mut c_void, ctx_id: c_int, ndw: c_int) -> c_int;

    pub fn virgl_renderer_resource_create(
        args: *mut ResourceCreateArgs,
        iov: *mut c_void,
        num_iovs: u32,
    ) -> c_int;
    pub fn virgl_renderer_resource_unref(handle: u32);
    pub fn virgl_renderer_resource_attach_iov(
        handle: u32,
        iov: *mut c_void,
        num_iovs: c_int,
    ) -> c_int;
    pub fn virgl_renderer_resource_detach_iov(
        handle: u32,
        iov: *mut *mut c_void,
        num_iovs: *mut c_int,
    );
    pub fn virgl_renderer_resource_get_info_ext(handle: u32, info: *mut ResourceInfoExt) -> c_int;

    pub fn virgl_renderer_transfer_read_iov(
        handle: u32,
        ctx_id: u32,
        level: u32,
        stride: u32,
        layer_stride: u32,
        box_: *mut c_void,
        offset: u64,
        iov: *mut c_void,
        iovec_cnt: c_int,
    ) -> c_int;
    pub fn virgl_renderer_transfer_write_iov(
        handle: u32,
        ctx_id: u32,
        level: c_int,
        stride: u32,
        layer_stride: u32,
        box_: *mut c_void,
        offset: u64,
        iov: *mut c_void,
        iovec_cnt: c_int,
    ) -> c_int;

    pub fn virgl_renderer_ctx_attach_resource(ctx_id: c_int, handle: c_int);
    pub fn virgl_renderer_ctx_detach_resource(ctx_id: c_int, handle: c_int);

    pub fn virgl_renderer_get_cap_set(set: u32, max_ver: *mut u32, max_size: *mut u32);
    pub fn virgl_renderer_fill_caps(set: u32, version: u32, caps: *mut c_void);

    pub fn virgl_renderer_get_cursor_data(
        resource_id: u32,
        width: *mut u32,
        height: *mut u32,
    ) -> *mut c_void;

    fn free(ptr: *mut c_void);
}

/// Free cursor data returned by `virgl_renderer_get_cursor_data()`.
///
/// # Safety
///
/// `data` must be null or a pointer returned by
/// `virgl_renderer_get_cursor_data()`.
pub unsafe fn free_cursor_data(data: *mut c_void) {
    unsafe { free(data) };
}

/// Query the maximum version and size of a capability set.
pub fn cap_set(set: u32) -> (u32, u32) {
    let mut version = 0;
    let mut size = 0;
    unsafe { virgl_renderer_get_cap_set(set, &mut version, &mut size) };
    (version, size)
}
