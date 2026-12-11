// SPDX-License-Identifier: GPL-2.0-or-later

//! A Rust implementation of the `virtio-gpu` device.
//!
//! The device currently implements feature negotiation, the configuration
//! space, the display information query and the 2D resource lifecycle
//! (`RESOURCE_CREATE_2D`, backing attach/detach, `RESOURCE_UNREF`) plus the
//! control commands that only need bounds validation.  Uploading pixel data
//! and integrating with a display console are left for the GL/display
//! phase.
//!
//! Command decoding assumes a little-endian host, like the rest of QEMU's
//! virtio-gpu protocol code; a big-endian host would additionally need the
//! byte swapping that the C implementation performs.

use std::{
    cmp::min,
    collections::HashMap,
    ffi::{c_int, c_void, CStr},
    mem::size_of,
    ptr,
    sync::Mutex,
};

use bql::prelude::*;
use common::prelude::*;
use hwcore::prelude::*;
use migration::{bindings as mig, prelude::*, MigrationBlocker};
use qom::prelude::*;
use virtio::{
    bindings::{self as sys, iovec, VirtQueue, VirtQueueElement},
    prelude::*,
};
use virtio_gpu::{mapping, sys as vgpu};

#[cfg(VIRGL)]
use std::{pin::Pin, ptr::NonNull};
#[cfg(VIRGL)]
use util::prelude::*;

#[cfg(VIRGL)]
use crate::hostmem;
#[cfg(VIRGL)]
use crate::virgl;
use crate::{bindings as gpu, udmabuf, ui};

/// QOM type name of the Rust device.
///
/// This is the canonical virtio-gpu type name, shared with the C
/// implementation; only one of the two is built.
pub const TYPE_VIRTIO_GPU: &CStr = c"virtio-gpu-device";

/// `VIRTIO_ID_GPU`.
const DEVICE_ID: u16 = 16;

const CONTROL_QUEUE_SIZE: i32 = 64;
const CURSOR_QUEUE_SIZE: i32 = 16;

/// The cursor size used by the virtio-gpu protocol.
const CURSOR_WIDTH: u16 = 64;
const CURSOR_HEIGHT: u16 = 64;

const MAX_SCANOUTS: u32 = 16;

/// `VIRTIO_GPU_F_EDID`.
const FEATURE_EDID: u64 = 1 << 1;

/// `VIRTIO_GPU_F_RESOURCE_BLOB`.
const FEATURE_RESOURCE_BLOB: u64 = 1 << 3;

/// `VIRTIO_GPU_FLAG_FENCE`.
const FLAG_FENCE: u32 = 1 << 0;

/// `VIRTIO_GPU_FLAG_INFO_RING_IDX`.
#[cfg(VIRGL)]
const FLAG_INFO_RING_IDX: u32 = 1 << 1;

/// `VIRTIO_GPU_MAX_CMD_SUBMIT_SIZE`.
#[cfg(VIRGL)]
const MAX_CMD_SUBMIT_SIZE: u32 = 4 << 20;

/// Capset ids advertised by the GL device.
#[cfg(VIRGL)]
const CAPSET_VIRGL: u32 = 1;
#[cfg(VIRGL)]
const CAPSET_VIRGL2: u32 = 2;

/// Minimum scanout rectangle size accepted by the C implementation.
const MIN_SCANOUT_SIZE: u32 = 16;

/// All supported virtio-gpu 2D formats are 32 bits per pixel.
const BYTES_PER_PIXEL: usize = 4;

/// Version of the virtio-gpu migration stream.
const VIRTIO_GPU_VM_VERSION: u8 = 1;

const EIO: c_int = 5;
const ENOMEM: c_int = 12;
const EINVAL: c_int = 22;

/// The host-side storage of a resource.
enum Backing {
    /// A 2D resource rendered by QEMU's pixman display code.
    Pixman { pixman_format: u32, data: Vec<u8> },
    /// A resource backed by guest memory, described by a blob command.
    Blob {
        blob_size: u64,
        /// The host view of the guest mapping, created on demand.
        udmabuf: Option<udmabuf::Mapping>,
    },
    /// A resource owned by virglrenderer.
    #[cfg_attr(not(VIRGL), allow(dead_code))]
    Virgl,
}

/// A GPU resource.
///
/// The mapping arrays are allocated by GLib and owned by this structure;
/// dropping it unmaps the guest memory.  A pixman resource also owns the
/// host-side pixels referenced by any display surface that shows it.
struct Resource {
    width: u32,
    height: u32,
    /// The virtio-gpu format, as sent by the guest.
    format: u32,
    backing: Backing,
    /// Host memory the 2D image occupies, like the C resource's `hostmem`.
    hostmem: u64,
    /// Whether this resource holds one of the registered large blobs.
    large_blob: bool,
    dma_as: *mut vgpu::AddressSpace,
    iov: *mut vgpu::iovec,
    iov_cnt: u32,
    addrs: *mut u64,
}

impl Resource {
    fn new(width: u32, height: u32, format: u32, backing: Backing) -> Self {
        Self {
            width,
            height,
            format,
            backing,
            hostmem: 0,
            large_blob: false,
            dma_as: ptr::null_mut(),
            iov: ptr::null_mut(),
            iov_cnt: 0,
            addrs: ptr::null_mut(),
        }
    }

    /// Create a 2D resource backed by host memory.
    fn new_pixman(width: u32, height: u32, format: u32) -> Option<Self> {
        let size = (width as usize)
            .checked_mul(height as usize)?
            .checked_mul(BYTES_PER_PIXEL)?;
        let mut data = Vec::new();
        data.try_reserve_exact(size).ok()?;
        data.resize(size, 0);

        let mut res = Self::new(
            width,
            height,
            format,
            Backing::Pixman {
                pixman_format: pixman_format(format),
                data,
            },
        );
        res.hostmem = image_hostmem(width, height)?;
        Some(res)
    }

    /// Create a resource owned by virglrenderer.
    #[cfg(VIRGL)]
    fn new_virgl(width: u32, height: u32) -> Self {
        Self::new(width, height, 0, Backing::Virgl)
    }

    /// Create a guest-backed blob resource.
    ///
    /// The pixels live in guest memory and are mapped by a later
    /// `RESOURCE_ATTACH_BACKING` or by the create command itself.
    fn new_blob(blob_size: u64) -> Self {
        Self::new(
            0,
            0,
            0,
            Backing::Blob {
                blob_size,
                udmabuf: None,
            },
        )
    }

    /// Whether this is a blob resource.
    fn is_blob(&self) -> bool {
        matches!(&self.backing, Backing::Blob { .. })
    }

    /// The host view of a blob's pixels, if it has been mapped.
    fn blob_ptr(&self) -> *mut u8 {
        match &self.backing {
            Backing::Blob { udmabuf, .. } => udmabuf
                .as_ref()
                .map_or(ptr::null_mut(), udmabuf::Mapping::as_ptr),
            _ => ptr::null_mut(),
        }
    }

    /// Release the guest mapping, if any.
    fn detach(&mut self) {
        if self.iov.is_null() {
            return;
        }
        unsafe {
            mapping::cleanup_mapping(self.dma_as, self.iov.cast(), self.iov_cnt, self.addrs);
        }
        self.iov = ptr::null_mut();
        self.iov_cnt = 0;
        self.addrs = ptr::null_mut();
        if let Backing::Blob { udmabuf, .. } = &mut self.backing {
            *udmabuf = None;
        }
    }

    /// Destroy a virgl resource, detaching its guest mapping first.
    #[cfg(VIRGL)]
    fn destroy_virgl(&mut self, id: u32) {
        let mut iov = ptr::null_mut();
        let mut iov_cnt = 0;
        unsafe {
            virgl::virgl_renderer_resource_detach_iov(id, &mut iov, &mut iov_cnt);
            if !iov.is_null() && iov_cnt != 0 {
                mapping::cleanup_iov(self.dma_as, iov.cast(), iov_cnt as u32);
            }
            virgl::virgl_renderer_resource_unref(id);
        }
        self.iov = ptr::null_mut();
        self.iov_cnt = 0;
        self.addrs = ptr::null_mut();
    }
}

/// The number of large blobs and the migration blocker they install.
///
/// Large blobs cannot be represented in the 32-bit migration stream, so the
/// C device blocks migration while one exists.  The state is global because
/// migration blockers affect the whole machine.
static LARGE_BLOBS: Mutex<(usize, Option<MigrationBlocker>)> = Mutex::new((0, None));

/// Block migration if this is the first large blob.
fn add_large_blob() -> bool {
    let mut state = LARGE_BLOBS.lock().unwrap();
    if state.0 == 0 {
        let Some(blocker) = MigrationBlocker::new(c"a large virtio-gpu blob is present") else {
            return false;
        };
        state.1 = Some(blocker);
    }
    state.0 += 1;
    true
}

/// Account for a destroyed large blob, allowing migration again if it was the
/// last one.
fn remove_large_blob() {
    let mut state = LARGE_BLOBS.lock().unwrap();
    state.0 = state.0.saturating_sub(1);
    if state.0 == 0 {
        state.1 = None;
    }
}

impl Drop for Resource {
    fn drop(&mut self) {
        self.detach();
        if self.large_blob {
            remove_large_blob();
        }
    }
}

/// The part of the device state that is visible through a scanout.
#[derive(Clone, Copy, Default)]
struct Scanout {
    resource_id: u32,
    x: u32,
    y: u32,
    width: u32,
    height: u32,
    /// The framebuffer state of the C device, which migration carries.
    fb_format: u32,
    fb_width: u32,
    fb_height: u32,
    fb_stride: u32,
    fb_offset: u32,
}

/// The display configuration requested by the host UI for one output.
#[derive(Clone, Copy, Default)]
struct ReqState {
    x: i32,
    y: i32,
    width: u32,
    height: u32,
    width_mm: u16,
    height_mm: u16,
    refresh_rate: u32,
}

/// A control command whose response is waiting for a virgl fence.
#[cfg(VIRGL)]
struct PendingCmd {
    elem: *mut VirtQueueElement,
    vq: *mut VirtQueue,
    fence_id: u64,
    ctx_id: u32,
    ring_idx: u8,
    ring: bool,
}

/// The timer that polls virglrenderer for fence callbacks.
#[cfg(VIRGL)]
struct FenceTimer {
    timer: Timer,
    dev: NonNull<VirtIOGPURust>,
}

#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct VirtIOGPURust {
    parent_obj: ParentField<VirtIODevice>,

    #[property(rename = "max_outputs", default = 1)]
    max_outputs: u32,
    #[property(rename = "xres", default = 1280)]
    xres: u32,
    #[property(rename = "yres", default = 800)]
    yres: u32,
    #[property(rename = "edid", default = true)]
    edid: bool,
    #[property(rename = "blob", default = false)]
    blob: bool,
    #[property(rename = "hostmem", default = 0)]
    hostmem: hwcore::Size,
    #[property(rename = "hostmem-mr", default = 0)]
    hostmem_mr: u64,
    #[property(rename = "max_hostmem", default = 268435456)]
    max_hostmem: hwcore::Size,
    #[property(rename = "x-scanout-vmstate-version", default = 2)]
    scanout_vmstate_version: u32,

    config: BqlCell<gpu::virtio_gpu_config>,
    resources: BqlRefCell<HashMap<u32, Resource>>,
    /// Host memory currently used by 2D resources.
    hostmem_used: BqlCell<u64>,
    scanouts: BqlRefCell<[Scanout; MAX_SCANOUTS as usize]>,
    consoles: BqlCell<[*mut ui::QemuConsole; MAX_SCANOUTS as usize]>,
    req_state: BqlRefCell<[ReqState; MAX_SCANOUTS as usize]>,
    enabled_outputs: BqlCell<u32>,

    /// Set once the guest has configured a scanout since the last reset.
    ///
    /// The virtio-vga wrapper uses this to switch between the GPU and the
    /// VGA display callbacks, like `VirtIOGPUBase::enable` in C.
    gpu_enabled: BqlCell<bool>,

    /// The cursor shown on each scanout, allocated on demand.
    cursors: BqlCell<[*mut ui::QEMUCursor; MAX_SCANOUTS as usize]>,
    /// The cursor position and hot spot last set by the guest.
    cursor_state: BqlRefCell<[gpu::virtio_gpu_update_cursor; MAX_SCANOUTS as usize]>,

    #[cfg(VIRGL)]
    gl_mode: BqlCell<bool>,
    #[cfg(VIRGL)]
    virgl_inited: BqlCell<bool>,
    #[cfg(VIRGL)]
    virgl_failed: BqlCell<bool>,
    #[cfg(VIRGL)]
    capsets: BqlRefCell<Vec<u32>>,
    #[cfg(VIRGL)]
    pending: BqlRefCell<Vec<PendingCmd>>,
    /// The callbacks passed to virglrenderer, which keeps a pointer to them.
    #[cfg(VIRGL)]
    callbacks: BqlCell<virgl::Callbacks>,
    #[cfg(VIRGL)]
    fence_timer: FenceTimer,
    /// Blocks migration while virgl resources may be in use.
    #[cfg(VIRGL)]
    migration_blocker: BqlCell<Option<MigrationBlocker>>,
    /// The host memory mapping shared with the guest, if any.
    #[cfg(VIRGL)]
    hostmem_handle: BqlCell<*mut hostmem::Hostmem>,
}

static GRAPHIC_OPS: ui::GraphicHwOps = ui::GraphicHwOps {
    get_flags: None,
    invalidate: None,
    gfx_update: Some(gfx_update),
    text_update: None,
    ui_info: Some(ui_info),
    gl_block: None,
};

#[cfg(VIRGL)]
static GL_GRAPHIC_OPS: ui::GraphicHwOps = ui::GraphicHwOps {
    get_flags: Some(get_flags_gl),
    invalidate: None,
    gfx_update: Some(gfx_update),
    text_update: None,
    ui_info: Some(ui_info),
    gl_block: None,
};

#[cfg(VIRGL)]
unsafe extern "C" fn get_flags_gl(_opaque: *mut c_void) -> c_int {
    // GRAPHIC_FLAGS_GL
    1
}

unsafe extern "C" fn gfx_update(_opaque: *mut c_void) -> bool {
    true
}

unsafe extern "C" fn ui_info(opaque: *mut c_void, head: u32, info: *mut ui::QemuUIInfo) {
    let dev = unsafe { &*(opaque as *const VirtIOGPURust) };
    let info = unsafe { &*info };
    dev.handle_ui_info(head, info);
}

unsafe extern "C" fn get_scanout_enabled(
    obj: *mut qom::bindings::Object,
    _errp: *mut *mut util::bindings::Error,
) -> bool {
    let dev = unsafe { &*(obj as *const VirtIOGPURust) };
    dev.gpu_enabled.get()
}

qom_isa!(VirtIOGPURust: VirtIODevice, DeviceState, Object);

unsafe impl ObjectType for VirtIOGPURust {
    type Class = <VirtIODevice as ObjectType>::Class;
    const TYPE_NAME: &'static CStr = TYPE_VIRTIO_GPU;
}

impl ObjectImpl for VirtIOGPURust {
    type ParentType = VirtIODevice;

    const INSTANCE_INIT: Option<unsafe fn(ParentInit<Self>)> = Some(Self::init);
    const CLASS_INIT: fn(&mut Self::Class) = Self::class_init;
}

impl DeviceImpl for VirtIOGPURust {
    const VMSTATE: Option<VMStateDescription<Self>> = Some(VMSTATE_VIRTIO_GPU);
}

impl ResettablePhasesImpl for VirtIOGPURust {}

impl VirtioDeviceImpl for VirtIOGPURust {
    const REALIZE: Option<fn(&Self) -> util::Result<()>> = Some(Self::realize);
    const GET_FEATURES: Option<fn(&Self, u64) -> u64> = Some(Self::get_features);
    const GET_CONFIG: Option<fn(&Self, &mut [u8])> = Some(Self::get_config);
    const SET_CONFIG: Option<fn(&Self, &[u8])> = Some(Self::set_config);
    const RESET: Option<fn(&Self)> = Some(Self::reset);
    const UNREALIZE: Option<fn(&Self)> = Some(Self::unrealize);
}

impl VirtIOGPURust {
    fn class_init(klass: &mut <Self as ObjectType>::Class) {
        <VirtIODevice as ObjectType>::Class::class_init::<Self>(klass);

        // The virtio-vga wrapper switches between the GPU and the VGA
        // display callbacks based on this property.
        unsafe {
            qom::bindings::object_class_property_add_bool(
                klass as *mut <Self as ObjectType>::Class as *mut qom::bindings::ObjectClass,
                c"scanout-enabled".as_ptr(),
                Some(get_scanout_enabled),
                None,
            );
        }
    }

    unsafe fn init(mut this: ParentInit<Self>) {
        uninit_field_mut!(*this, resources).write(BqlRefCell::new(HashMap::new()));
        uninit_field_mut!(*this, scanouts)
            .write(BqlRefCell::new([Scanout::default(); MAX_SCANOUTS as usize]));
        uninit_field_mut!(*this, consoles)
            .write(BqlCell::new([ptr::null_mut(); MAX_SCANOUTS as usize]));
        uninit_field_mut!(*this, req_state).write(BqlRefCell::new(
            [ReqState::default(); MAX_SCANOUTS as usize],
        ));
        uninit_field_mut!(*this, enabled_outputs).write(BqlCell::new(0));
        uninit_field_mut!(*this, gpu_enabled).write(BqlCell::new(false));
        uninit_field_mut!(*this, cursors)
            .write(BqlCell::new([ptr::null_mut(); MAX_SCANOUTS as usize]));
        uninit_field_mut!(*this, cursor_state).write(BqlRefCell::new(
            [gpu::virtio_gpu_update_cursor::default(); MAX_SCANOUTS as usize],
        ));

        #[cfg(VIRGL)]
        {
            uninit_field_mut!(*this, migration_blocker).write(BqlCell::new(None));
            uninit_field_mut!(*this, hostmem_handle).write(BqlCell::new(ptr::null_mut()));
            uninit_field_mut!(*this, gl_mode).write(BqlCell::new(false));
            uninit_field_mut!(*this, virgl_inited).write(BqlCell::new(false));
            uninit_field_mut!(*this, virgl_failed).write(BqlCell::new(false));
            uninit_field_mut!(*this, capsets).write(BqlRefCell::new(Vec::new()));
            uninit_field_mut!(*this, pending).write(BqlRefCell::new(Vec::new()));
            uninit_field_mut!(*this, callbacks).write(BqlCell::new(virgl::Callbacks {
                version: virgl::CALLBACKS_VERSION,
                write_fence: Some(write_fence),
                create_gl_context: Some(create_gl_context),
                destroy_gl_context: Some(destroy_gl_context),
                make_current: Some(make_current),
                get_drm_fd: None,
                write_context_fence: Some(write_context_fence),
            }));

            let dev = this.as_mut_ptr();
            let mut fence_timer_field = uninit_field_mut!(*this, fence_timer);
            let fence_timer = fence_timer_field.write(FenceTimer {
                timer: unsafe { Timer::new() },
                dev: unsafe { NonNull::new_unchecked(dev) },
            });
            Timer::init_full(
                unsafe { Pin::new_unchecked(fence_timer) },
                None,
                CLOCK_VIRTUAL,
                Timer::MS,
                0,
                poll_fence_timer,
                |t| &mut t.timer,
            );
        }
    }

    fn realize(&self) -> util::Result<()> {
        if self.max_outputs > MAX_SCANOUTS {
            return Err(util::Error::msg("invalid max_outputs > 16"));
        }

        // Guest-backed blobs need a way to turn guest memory into a host
        // mapping, just like the C device.
        #[cfg(VIRGL)]
        let blob_backend = self.gl_mode.get() || udmabuf::available();
        #[cfg(not(VIRGL))]
        let blob_backend = udmabuf::available();
        if self.blob && !blob_backend {
            return Err(util::Error::msg(
                "need rutabaga or udmabuf for blob resources",
            ));
        }

        self.req_state.borrow_mut()[0] = ReqState {
            width: self.xres,
            height: self.yres,
            ..Default::default()
        };
        self.enabled_outputs.set(1);

        let config = gpu::virtio_gpu_config {
            num_scanouts: self.max_outputs.to_le(),
            ..Default::default()
        };
        #[cfg(VIRGL)]
        let config = gpu::virtio_gpu_config {
            num_capsets: (self.capsets.borrow().len() as u32).to_le(),
            ..config
        };
        self.config.set(config);

        self.virtio_init(DEVICE_ID, size_of::<gpu::virtio_gpu_config>());
        self.virtio_add_queue(CONTROL_QUEUE_SIZE, Some(handle_control));
        self.virtio_add_queue(CURSOR_QUEUE_SIZE, Some(handle_cursor));

        #[cfg(VIRGL)]
        let ops = if self.gl_mode.get() {
            &GL_GRAPHIC_OPS
        } else {
            &GRAPHIC_OPS
        };
        #[cfg(not(VIRGL))]
        let ops = &GRAPHIC_OPS;

        let dev = self.upcast::<DeviceState>().as_mut_ptr().cast::<c_void>();
        let opaque = self as *const Self as *mut c_void;
        let mut consoles = self.consoles.get();
        for (i, con) in consoles
            .iter_mut()
            .enumerate()
            .take(self.max_outputs as usize)
        {
            *con = unsafe { ui::create_console(dev, i as u32, ops, opaque) };
        }
        self.consoles.set(consoles);

        // virglrenderer resources cannot be recreated on the destination, so
        // migration is blocked, like the C device does.
        #[cfg(VIRGL)]
        if self.gl_mode.get() {
            let blocker = MigrationBlocker::new(c"virgl is not yet migratable")
                .ok_or_else(|| util::Error::msg("virgl is not yet migratable"))?;
            self.migration_blocker.set(Some(blocker));
        }

        Ok(())
    }

    fn unrealize(&self) {
        self.disable_all_scanouts();
        #[cfg(VIRGL)]
        self.unrealize_gl();

        let mut consoles = self.consoles.get();
        for con in consoles.iter_mut().take(self.max_outputs as usize) {
            if !con.is_null() {
                unsafe { ui::close_console(*con) };
                *con = ptr::null_mut();
            }
        }
        self.consoles.set(consoles);

        let mut cursors = self.cursors.get();
        for cursor in cursors.iter_mut() {
            if !cursor.is_null() {
                unsafe { ui::unref_cursor(*cursor) };
                *cursor = ptr::null_mut();
            }
        }
        self.cursors.set(cursors);

        self.resources.borrow_mut().clear();
        self.hostmem_used.set(0);
        self.virtio_del_queue(0);
        self.virtio_del_queue(1);
        self.virtio_cleanup();

        #[cfg(VIRGL)]
        self.migration_blocker.set(None);
    }

    fn reset(&self) {
        self.disable_all_scanouts();
        #[cfg(VIRGL)]
        self.reset_gl();
        self.resources.borrow_mut().clear();
        self.hostmem_used.set(0);
        self.gpu_enabled.set(false);

        let mut config = self.config.get();
        config.events_read = 0;
        self.config.set(config);
    }

    fn get_features(&self, features: u64) -> u64 {
        let mut features = features;
        if self.edid {
            features |= FEATURE_EDID;
        }
        if self.blob {
            features |= FEATURE_RESOURCE_BLOB;
        }
        features
    }

    fn get_config(&self, config: &mut [u8]) {
        assert!(bql::is_locked());
        let src = self.config.get();
        let src = unsafe {
            std::slice::from_raw_parts(
                ptr::addr_of!(src).cast::<u8>(),
                size_of::<gpu::virtio_gpu_config>(),
            )
        };
        let len = min(src.len(), config.len());
        config[..len].copy_from_slice(&src[..len]);
    }

    fn set_config(&self, config: &[u8]) {
        assert!(bql::is_locked());
        if config.len() < size_of::<gpu::virtio_gpu_config>() {
            return;
        }

        let mut vgconfig = self.config.get();
        // Only `events_clear` is writable.
        let events_clear = u32::from_le_bytes(config[4..8].try_into().unwrap());
        if events_clear != 0 {
            vgconfig.events_read &= !events_clear;
            self.config.set(vgconfig);
        }
    }

    /// Remember a display size requested by the host and tell the guest.
    ///
    /// Mirrors `virtio_gpu_ui_info()` in `hw/display/virtio-gpu-base.c`.
    fn handle_ui_info(&self, head: u32, info: &ui::QemuUIInfo) {
        if head >= self.max_outputs {
            return;
        }

        let mut req_state = self.req_state.borrow_mut();
        let state = &mut req_state[head as usize];
        state.x = info.xoff;
        state.y = info.yoff;
        state.width = info.width;
        state.height = info.height;
        state.width_mm = info.width_mm;
        state.height_mm = info.height_mm;
        state.refresh_rate = info.refresh_rate;
        drop(req_state);

        let mut enabled = self.enabled_outputs.get();
        if info.width != 0 && info.height != 0 {
            enabled |= 1 << head;
        } else {
            enabled &= !(1 << head);
        }
        self.enabled_outputs.set(enabled);

        let mut config = self.config.get();
        config.events_read |= gpu::VIRTIO_GPU_EVENT_DISPLAY;
        self.config.set(config);
        self.virtio_notify_config();
    }

    /// Stop showing the resource on one scanout.
    fn disable_scanout(&self, index: usize) {
        let con = self.consoles.get()[index];
        if !con.is_null() {
            #[cfg(VIRGL)]
            if self.gl_mode.get() {
                unsafe { ui::gl_scanout_disable(con) };
            }
            unsafe { ui::set_surface(con, ptr::null_mut()) };
        }
        self.scanouts.borrow_mut()[index] = Scanout::default();
    }

    /// Clear all scanouts that refer to `resource_id`.
    fn disable_scanouts(&self, resource_id: u32) {
        for i in 0..self.max_outputs as usize {
            if self.scanouts.borrow()[i].resource_id == resource_id {
                self.disable_scanout(i);
            }
        }
    }

    /// Clear all scanouts, for example on reset.
    fn disable_all_scanouts(&self) {
        for i in 0..self.max_outputs as usize {
            self.disable_scanout(i);
        }
    }

    /// Handle one control command.  Returns the number of bytes written to
    /// the guest's writable scatter-gather list.
    unsafe fn handle_control_cmd(&self, elem: *const VirtQueueElement) -> u32 {
        let Some(hdr) = (unsafe { read_cmd::<gpu::virtio_gpu_ctrl_hdr>(elem) }) else {
            return unsafe {
                self.respond_nodata(
                    elem,
                    &gpu::virtio_gpu_ctrl_hdr::default(),
                    gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER,
                )
            };
        };

        match hdr.type_ {
            gpu::VIRTIO_GPU_CMD_GET_DISPLAY_INFO => {
                let mut resp = gpu::virtio_gpu_resp_display_info::default();
                resp.hdr = self.response_header(&hdr, gpu::VIRTIO_GPU_RESP_OK_DISPLAY_INFO);

                let req_state = self.req_state.borrow();
                let enabled = self.enabled_outputs.get();
                let n = min(self.max_outputs, gpu::VIRTIO_GPU_MAX_SCANOUTS);
                for i in 0..n as usize {
                    if enabled & (1 << i) == 0 {
                        continue;
                    }
                    let p = &mut resp.pmodes[i];
                    p.enabled = 1u32.to_le();
                    p.r.width = req_state[i].width.to_le();
                    p.r.height = req_state[i].height.to_le();
                }

                drop(req_state);

                unsafe { self.respond(elem, &resp) }
            }

            gpu::VIRTIO_GPU_CMD_GET_EDID => {
                let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_cmd_get_edid>(elem) }) else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                if cmd.scanout >= self.max_outputs {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }

                let mut resp = gpu::virtio_gpu_resp_edid::default();
                resp.hdr = self.response_header(&hdr, gpu::VIRTIO_GPU_RESP_OK_EDID);
                resp.size = (resp.edid.len() as u32).to_le();
                let req_state = self.req_state.borrow();
                let state = &req_state[cmd.scanout as usize];
                let mut info = gpu::qemu_edid_info {
                    prefx: state.width,
                    prefy: state.height,
                    width_mm: state.width_mm,
                    height_mm: state.height_mm,
                    refresh_rate: state.refresh_rate,
                    ..Default::default()
                };
                unsafe {
                    gpu::qemu_edid_generate(resp.edid.as_mut_ptr(), resp.edid.len(), &mut info);
                }

                unsafe { self.respond(elem, &resp) }
            }

            gpu::VIRTIO_GPU_CMD_RESOURCE_CREATE_2D => {
                let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_create_2d>(elem) })
                else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                let mut resources = self.resources.borrow_mut();
                if cmd.resource_id == 0 || resources.contains_key(&cmd.resource_id) {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                }
                if !is_supported_format(cmd.format) {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                let Some(hostmem) = image_hostmem(cmd.width, cmd.height) else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY)
                    };
                };
                let used = self.hostmem_used.get();
                // C only allocates the image if it stays below the budget.
                if hostmem + used >= self.max_hostmem.0 {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY)
                    };
                }
                let Some(res) = Resource::new_pixman(cmd.width, cmd.height, cmd.format) else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY)
                    };
                };
                resources.insert(cmd.resource_id, res);
                drop(resources);
                self.hostmem_used.set(used + hostmem);

                unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA) }
            }

            gpu::VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB => {
                if !self.blob {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_create_blob>(elem) })
                else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                if cmd.resource_id == 0 {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                }
                if cmd.blob_mem != gpu::VIRTIO_GPU_BLOB_MEM_GUEST
                    && cmd.blob_flags != gpu::VIRTIO_GPU_BLOB_FLAG_USE_SHAREABLE
                {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }

                let mut resources = self.resources.borrow_mut();
                if resources.contains_key(&cmd.resource_id) {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                }

                let mut res = Resource::new_blob(cmd.size);
                if cmd.nr_entries != 0 {
                    let mut addrs = ptr::null_mut();
                    let mut iov = ptr::null_mut();
                    let mut iov_cnt = 0;
                    let ret = unsafe {
                        mapping::create_mapping(
                            c"virtio-gpu".as_ptr(),
                            self.dma_as().cast::<vgpu::AddressSpace>(),
                            (*elem).out_sg.cast(),
                            (*elem).out_num,
                            size_of::<gpu::virtio_gpu_resource_create_blob>(),
                            cmd.nr_entries,
                            &mut addrs,
                            &mut iov,
                            &mut iov_cnt,
                        )
                    };
                    if ret < 0 {
                        return unsafe {
                            self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                        };
                    }
                    res.dma_as = self.dma_as().cast::<vgpu::AddressSpace>();
                    res.addrs = addrs;
                    res.iov = iov;
                    res.iov_cnt = iov_cnt;
                    if unsafe { iov_size(res.iov, res.iov_cnt) } < cmd.size {
                        // Dropping `res` cleans up the mapping.
                        return unsafe {
                            self.respond_nodata(
                                elem,
                                &hdr,
                                gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER,
                            )
                        };
                    }
                    let Some(mapping) = udmabuf::Mapping::new(res.iov, res.iov_cnt, cmd.size)
                    else {
                        // Dropping `res` cleans up the mapping.
                        return unsafe {
                            self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                        };
                    };
                    if let Backing::Blob { udmabuf, .. } = &mut res.backing {
                        *udmabuf = Some(mapping);
                    }
                }

                // Large blobs cannot be stored in the migration stream, so
                // block migration while one exists.
                if cmd.size > u64::from(u32::MAX) {
                    if !add_large_blob() {
                        return unsafe {
                            self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                        };
                    }
                    res.large_blob = true;
                }

                resources.insert(cmd.resource_id, res);
                drop(resources);

                unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA) }
            }

            gpu::VIRTIO_GPU_CMD_RESOURCE_UNREF => {
                let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_unref>(elem) })
                else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                if !self.resources.borrow().contains_key(&cmd.resource_id) {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                }
                // The surfaces reference the resource's pixel buffer, so
                // remove them before dropping the resource.
                self.disable_scanouts(cmd.resource_id);
                let hostmem = self
                    .resources
                    .borrow()
                    .get(&cmd.resource_id)
                    .map_or(0, |res| res.hostmem);
                self.resources.borrow_mut().remove(&cmd.resource_id);
                self.hostmem_used
                    .set(self.hostmem_used.get().saturating_sub(hostmem));

                unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA) }
            }

            gpu::VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING => {
                let Some(cmd) =
                    (unsafe { read_cmd::<gpu::virtio_gpu_resource_attach_backing>(elem) })
                else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                let mut resources = self.resources.borrow_mut();
                let Some(res) = resources.get_mut(&cmd.resource_id) else {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                };
                if !res.iov.is_null() {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                    };
                }

                let mut addrs = ptr::null_mut();
                let mut iov = ptr::null_mut();
                let mut iov_cnt = 0;
                let ret = unsafe {
                    mapping::create_mapping(
                        c"virtio-gpu".as_ptr(),
                        self.dma_as().cast::<vgpu::AddressSpace>(),
                        (*elem).out_sg.cast(),
                        (*elem).out_num,
                        size_of::<gpu::virtio_gpu_resource_attach_backing>(),
                        cmd.nr_entries,
                        &mut addrs,
                        &mut iov,
                        &mut iov_cnt,
                    )
                };
                if ret < 0 {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                    };
                }

                res.dma_as = self.dma_as().cast::<vgpu::AddressSpace>();
                res.addrs = addrs;
                res.iov = iov;
                res.iov_cnt = iov_cnt;

                if let Backing::Blob { blob_size, .. } = &res.backing {
                    let blob_size = *blob_size;
                    if unsafe { iov_size(res.iov, res.iov_cnt) } < blob_size {
                        res.detach();
                        return unsafe {
                            self.respond_nodata(
                                elem,
                                &hdr,
                                gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER,
                            )
                        };
                    }
                    let Some(mapping) = udmabuf::Mapping::new(res.iov, res.iov_cnt, blob_size)
                    else {
                        res.detach();
                        return unsafe {
                            self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                        };
                    };
                    let Backing::Blob { udmabuf, .. } = &mut res.backing else {
                        unreachable!()
                    };
                    *udmabuf = Some(mapping);
                }

                unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA) }
            }

            gpu::VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING => {
                let Some(cmd) =
                    (unsafe { read_cmd::<gpu::virtio_gpu_resource_detach_backing>(elem) })
                else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                let mut resources = self.resources.borrow_mut();
                let Some(res) = resources.get_mut(&cmd.resource_id) else {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                };
                // The display surface of a blob points into the guest
                // mapping, so remove it before unmapping.
                if res.is_blob() {
                    self.disable_scanouts(cmd.resource_id);
                }
                res.detach();

                unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA) }
            }

            gpu::VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D => {
                let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_transfer_to_host_2d>(elem) })
                else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                let mut resources = self.resources.borrow_mut();
                let Some(res) = resources.get_mut(&cmd.resource_id) else {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                };
                if res.is_blob() {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                }
                if res.iov.is_null() || !rect_fits(&cmd.r, res.width, res.height) {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                let Backing::Pixman { data, .. } = &mut res.backing else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                let stride = res.width as usize * BYTES_PER_PIXEL;
                let src_offset = cmd.offset as usize;
                if cmd.r.x != 0 || cmd.r.width != res.width {
                    for h in 0..cmd.r.height as usize {
                        let src = src_offset + stride * h;
                        let dst =
                            (cmd.r.y as usize + h) * stride + cmd.r.x as usize * BYTES_PER_PIXEL;
                        let len = cmd.r.width as usize * BYTES_PER_PIXEL;
                        unsafe {
                            vgpu::read_entries(
                                res.iov,
                                res.iov_cnt,
                                src,
                                data.as_mut_ptr().add(dst).cast(),
                                len,
                            );
                        }
                    }
                } else {
                    let dst = cmd.r.y as usize * stride + cmd.r.x as usize * BYTES_PER_PIXEL;
                    let len = stride * cmd.r.height as usize;
                    unsafe {
                        vgpu::read_entries(
                            res.iov,
                            res.iov_cnt,
                            src_offset,
                            data.as_mut_ptr().add(dst).cast(),
                            len,
                        );
                    }
                }
                drop(resources);

                unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA) }
            }

            gpu::VIRTIO_GPU_CMD_RESOURCE_FLUSH => {
                let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_flush>(elem) })
                else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                let resources = self.resources.borrow();
                let Some(res) = resources.get(&cmd.resource_id) else {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                };
                let is_blob = res.is_blob();
                if !is_blob && !rect_fits(&cmd.r, res.width, res.height) {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                if is_blob {
                    // Blobs have no resource dimensions of their own; the
                    // flush rectangle only has to touch a scanout that shows
                    // the resource.
                    let scanouts = self.scanouts.borrow();
                    let within_bounds =
                        scanouts
                            .iter()
                            .take(self.max_outputs as usize)
                            .any(|scanout| {
                                scanout.resource_id == cmd.resource_id
                                    && u64::from(cmd.r.x)
                                        < u64::from(scanout.x) + u64::from(scanout.width)
                                    && u64::from(cmd.r.x) + u64::from(cmd.r.width)
                                        >= u64::from(scanout.x)
                                    && u64::from(cmd.r.y)
                                        < u64::from(scanout.y) + u64::from(scanout.height)
                                    && u64::from(cmd.r.y) + u64::from(cmd.r.height)
                                        >= u64::from(scanout.y)
                            });
                    if !within_bounds {
                        return unsafe {
                            self.respond_nodata(
                                elem,
                                &hdr,
                                gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER,
                            )
                        };
                    }
                }

                let scanouts = self.scanouts.borrow();
                let consoles = self.consoles.get();
                for (i, scanout) in scanouts.iter().enumerate().take(self.max_outputs as usize) {
                    if scanout.resource_id != cmd.resource_id {
                        continue;
                    }
                    if let Some((x, y, w, h)) = intersect(&cmd.r, scanout) {
                        let con = consoles[i];
                        if !con.is_null() {
                            unsafe { ui::update(con, x as i32, y as i32, w as i32, h as i32) };
                        }
                    }
                }
                drop(scanouts);
                drop(resources);

                unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA) }
            }

            gpu::VIRTIO_GPU_CMD_SET_SCANOUT => {
                let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_set_scanout>(elem) }) else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                if cmd.scanout_id >= self.max_outputs {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID)
                    };
                }

                if cmd.resource_id == 0 {
                    self.disable_scanout(cmd.scanout_id as usize);
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA)
                    };
                }

                let resources = self.resources.borrow();
                let Some(res) = resources.get(&cmd.resource_id) else {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                };

                if res.is_blob() {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                }

                if cmd.r.width < MIN_SCANOUT_SIZE
                    || cmd.r.height < MIN_SCANOUT_SIZE
                    || !rect_fits(&cmd.r, res.width, res.height)
                {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }

                let stride = res.width as usize * BYTES_PER_PIXEL;
                if stride > i32::MAX as usize {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                let Backing::Pixman {
                    pixman_format,
                    data,
                } = &res.backing
                else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };
                let offset = cmd.r.y as usize * stride + cmd.r.x as usize * BYTES_PER_PIXEL;
                let data = unsafe { data.as_ptr().add(offset) as *mut u8 };
                // From here on the guest uses the GPU display, like the C
                // device setting `VirtIOGPUBase::enable`.
                self.gpu_enabled.set(true);
                let surface = unsafe {
                    ui::create_surface(
                        cmd.r.width as i32,
                        cmd.r.height as i32,
                        *pixman_format,
                        stride as i32,
                        data,
                    )
                };
                if surface.is_null() {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                    };
                }

                let con = self.consoles.get()[cmd.scanout_id as usize];
                if con.is_null() {
                    unsafe { ui::free_surface(surface) };
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                    };
                }
                unsafe { ui::set_surface(con, surface) };
                let fb_width = res.width;
                let fb_height = res.height;
                let fb_format = *pixman_format;
                drop(resources);

                self.scanouts.borrow_mut()[cmd.scanout_id as usize] = Scanout {
                    resource_id: cmd.resource_id,
                    x: cmd.r.x,
                    y: cmd.r.y,
                    width: cmd.r.width,
                    height: cmd.r.height,
                    fb_format,
                    fb_width,
                    fb_height,
                    fb_stride: stride as u32,
                    fb_offset: offset as u32,
                };

                unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA) }
            }

            gpu::VIRTIO_GPU_CMD_SET_SCANOUT_BLOB => {
                if !self.blob {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_set_scanout_blob>(elem) })
                else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                };

                if cmd.scanout_id >= self.max_outputs {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID)
                    };
                }
                if cmd.resource_id == 0 {
                    self.disable_scanout(cmd.scanout_id as usize);
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA)
                    };
                }

                let resources = self.resources.borrow();
                let Some(res) = resources.get(&cmd.resource_id) else {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                };
                let Backing::Blob { blob_size, .. } = &res.backing else {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                };
                if res.iov.is_null() {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                }

                let pixman_format = pixman_format(cmd.format);
                if pixman_format == 0 {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }

                // All supported formats are 32 bits per pixel.
                let bytes_pp = BYTES_PER_PIXEL as u64;
                let width = u64::from(cmd.width);
                let stride = u64::from(cmd.strides[0]);
                if stride < width * bytes_pp || stride > i32::MAX as u64 {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                let offset = u64::from(cmd.offsets[0])
                    + u64::from(cmd.r.x) * bytes_pp
                    + u64::from(cmd.r.y) * stride;
                let fbend = offset + stride * u64::from(cmd.r.height);
                if offset > u64::from(u32::MAX) || fbend > *blob_size {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                if cmd.r.width < MIN_SCANOUT_SIZE
                    || cmd.r.height < MIN_SCANOUT_SIZE
                    || u64::from(cmd.r.x) + u64::from(cmd.r.width) > width
                    || u64::from(cmd.r.y) + u64::from(cmd.r.height) > u64::from(cmd.height)
                {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }

                // The pixels may live in non-contiguous guest ranges, which
                // the C helper maps as a udmabuf.
                let data = res.blob_ptr();
                if data.is_null() {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                    };
                }
                // From here on the guest uses the GPU display, like the C
                // device setting `VirtIOGPUBase::enable`.
                self.gpu_enabled.set(true);
                let surface = unsafe {
                    ui::create_surface(
                        cmd.r.width as i32,
                        cmd.r.height as i32,
                        pixman_format,
                        stride as i32,
                        data.add(offset as usize),
                    )
                };
                if surface.is_null() {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                    };
                }

                let con = self.consoles.get()[cmd.scanout_id as usize];
                if con.is_null() {
                    unsafe { ui::free_surface(surface) };
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC)
                    };
                }
                unsafe { ui::set_surface(con, surface) };
                let fb_width = cmd.width;
                let fb_height = cmd.height;
                let fb_stride = cmd.strides[0];
                drop(resources);

                self.scanouts.borrow_mut()[cmd.scanout_id as usize] = Scanout {
                    resource_id: cmd.resource_id,
                    x: cmd.r.x,
                    y: cmd.r.y,
                    width: cmd.r.width,
                    height: cmd.r.height,
                    fb_format: pixman_format,
                    fb_width,
                    fb_height,
                    fb_stride,
                    fb_offset: offset as u32,
                };

                unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_OK_NODATA) }
            }

            _ => unsafe { self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC) },
        }
    }

    fn response_header(
        &self,
        cmd: &gpu::virtio_gpu_ctrl_hdr,
        resp_type: gpu::virtio_gpu_ctrl_type,
    ) -> gpu::virtio_gpu_ctrl_hdr {
        let mut resp = gpu::virtio_gpu_ctrl_hdr {
            type_: resp_type,
            ..Default::default()
        };
        if cmd.flags & FLAG_FENCE != 0 {
            resp.flags |= FLAG_FENCE;
            resp.fence_id = cmd.fence_id;
            resp.ctx_id = cmd.ctx_id;
        }
        resp
    }

    /// Write a response to the guest and return its length.
    unsafe fn respond<T>(&self, elem: *const VirtQueueElement, resp: &T) -> u32 {
        let bytes = unsafe { slice_from_ptr(ptr::addr_of!(*resp).cast::<u8>(), size_of::<T>()) };
        unsafe { iov_from_buf((*elem).in_sg, (*elem).in_num, 0, bytes) }
    }

    /// Respond with a header-only command response.
    unsafe fn respond_nodata(
        &self,
        elem: *const VirtQueueElement,
        cmd: &gpu::virtio_gpu_ctrl_hdr,
        resp_type: gpu::virtio_gpu_ctrl_type,
    ) -> u32 {
        let resp = self.response_header(cmd, resp_type);
        unsafe { self.respond(elem, &resp) }
    }

    /// Update the cursor of one scanout, as requested by the cursor queue.
    fn update_cursor(&self, cmd: &gpu::virtio_gpu_update_cursor) {
        if cmd.pos.scanout_id >= self.max_outputs {
            return;
        }
        let scanout_id = cmd.pos.scanout_id as usize;
        let con = self.consoles.get()[scanout_id];
        if con.is_null() {
            return;
        }

        if cmd.hdr.type_ != gpu::VIRTIO_GPU_CMD_MOVE_CURSOR {
            let mut cursors = self.cursors.get();
            let mut cursor = cursors[scanout_id];
            if cursor.is_null() {
                cursor = unsafe { ui::alloc_cursor(CURSOR_WIDTH, CURSOR_HEIGHT) };
                cursors[scanout_id] = cursor;
                self.cursors.set(cursors);
            }
            if cursor.is_null() {
                return;
            }

            unsafe {
                (*cursor).hot_x = cmd.hot_x as c_int;
                (*cursor).hot_y = cmd.hot_y as c_int;
            }
            if cmd.resource_id > 0 {
                self.update_cursor_data(scanout_id, cmd.resource_id);
            }
            unsafe { ui::set_cursor(con, cursor) };

            self.cursor_state.borrow_mut()[scanout_id] = *cmd;
        } else {
            let mut state = self.cursor_state.borrow_mut();
            state[scanout_id].pos.x = cmd.pos.x;
            state[scanout_id].pos.y = cmd.pos.y;
        }

        unsafe {
            ui::set_mouse(
                con,
                cmd.pos.x as c_int,
                cmd.pos.y as c_int,
                cmd.resource_id != 0,
            )
        };
    }

    /// Copy the cursor image of `resource_id` into the scanout's cursor.
    fn update_cursor_data(&self, scanout_id: usize, resource_id: u32) {
        let resources = self.resources.borrow();
        let Some(res) = resources.get(&resource_id) else {
            return;
        };

        match &res.backing {
            Backing::Pixman { data, .. } => {
                if res.width != u32::from(CURSOR_WIDTH)
                    || res.height != u32::from(CURSOR_HEIGHT)
                    || data.len() < usize::from(CURSOR_WIDTH) * usize::from(CURSOR_HEIGHT) * 4
                {
                    return;
                }
                self.copy_cursor_data(scanout_id, data.as_ptr().cast());
            }
            Backing::Blob { blob_size, .. } => {
                let len = usize::from(CURSOR_WIDTH) * usize::from(CURSOR_HEIGHT) * 4;
                if *blob_size < len as u64 {
                    return;
                }
                let data = res.blob_ptr();
                if data.is_null() {
                    return;
                }
                self.copy_cursor_data(scanout_id, data.cast());
            }
            Backing::Virgl => {
                #[cfg(VIRGL)]
                {
                    if !self.gl_mode.get() || !self.virgl_inited.get() {
                        return;
                    }
                    let mut width = 0;
                    let mut height = 0;
                    let data = unsafe {
                        virgl::virgl_renderer_get_cursor_data(resource_id, &mut width, &mut height)
                    };
                    if data.is_null() {
                        return;
                    }
                    if width == u32::from(CURSOR_WIDTH) && height == u32::from(CURSOR_HEIGHT) {
                        self.copy_cursor_data(scanout_id, data.cast());
                    }
                    unsafe { virgl::free_cursor_data(data) };
                }
            }
        }
    }

    /// Copy one cursor image into the scanout's cursor.
    fn copy_cursor_data(&self, scanout_id: usize, data: *const u32) {
        let cursor = self.cursors.get()[scanout_id];
        if cursor.is_null() {
            return;
        }
        let len = usize::from(CURSOR_WIDTH) * usize::from(CURSOR_HEIGHT);
        unsafe { ptr::copy_nonoverlapping(data, (*cursor).data_ptr(), len) };
    }
}

#[cfg(VIRGL)]
unsafe extern "C" {
    /// Whether a display backend with OpenGL support is active.
    static display_opengl: c_int;
}

#[cfg(VIRGL)]
fn poll_fence_timer(timer: &FenceTimer) {
    unsafe { timer.dev.as_ref() }.poll_gl();
}

#[cfg(VIRGL)]
impl VirtIOGPURust {
    /// Capsets advertised by virglrenderer, without initializing it.
    fn gl_capsets() -> Vec<u32> {
        let mut capsets = vec![CAPSET_VIRGL];
        if virgl::cap_set(CAPSET_VIRGL2).0 != 0 {
            capsets.push(CAPSET_VIRGL2);
        }
        capsets
    }

    /// Initialize virglrenderer on first use.
    fn ensure_virgl_init(&self) -> bool {
        if self.virgl_inited.get() {
            return true;
        }
        if self.virgl_failed.get() {
            return false;
        }

        // virglrenderer keeps the pointer, so the callbacks live in the
        // device rather than on the stack.
        let ret = unsafe {
            virgl::virgl_renderer_init(
                self as *const Self as *mut c_void,
                0,
                self.callbacks.as_ptr(),
            )
        };
        if ret != 0 {
            self.virgl_failed.set(true);
            return false;
        }

        self.virgl_inited.set(true);
        true
    }

    /// Poll virglrenderer for completed fences.
    fn poll_gl(&self) {
        if !self.virgl_inited.get() {
            return;
        }
        unsafe { virgl::virgl_renderer_poll() };
        if !self.pending.borrow().is_empty() {
            self.schedule_fence_poll();
        }
    }

    fn schedule_fence_poll(&self) {
        self.fence_timer
            .timer
            .modify_ns(CLOCK_VIRTUAL.get_ns() + 10_000_000);
    }

    /// Respond to every pending command matching `matches`.
    fn flush_fences(&self, matches: impl Fn(&PendingCmd) -> bool) {
        let mut done = Vec::new();
        {
            let mut pending = self.pending.borrow_mut();
            let mut i = 0;
            while i < pending.len() {
                if matches(&pending[i]) {
                    done.push(pending.remove(i));
                } else {
                    i += 1;
                }
            }
        }
        for cmd in done {
            self.complete_fence(&cmd);
        }
    }

    /// Send the response for a command whose fence has been signalled.
    fn complete_fence(&self, cmd: &PendingCmd) {
        let resp = gpu::virtio_gpu_ctrl_hdr {
            type_: gpu::VIRTIO_GPU_RESP_OK_NODATA,
            flags: FLAG_FENCE,
            fence_id: cmd.fence_id,
            ctx_id: cmd.ctx_id,
            ..Default::default()
        };
        let len = size_of::<gpu::virtio_gpu_ctrl_hdr>() as u32;
        unsafe {
            let bytes = slice_from_ptr(ptr::addr_of!(resp).cast::<u8>(), len as usize);
            iov_from_buf((*cmd.elem).in_sg, (*cmd.elem).in_num, 0, bytes);
            sys::virtqueue_push(cmd.vq, cmd.elem, len);
            sys::virtio_notify(self.upcast::<VirtIODevice>().as_mut_ptr(), cmd.vq);
            g_free(cmd.elem.cast());
        }
    }

    /// Keep the element around until virglrenderer signals its fence.
    unsafe fn defer_fence(
        &self,
        elem: *mut VirtQueueElement,
        vq: *mut VirtQueue,
        hdr: &gpu::virtio_gpu_ctrl_hdr,
    ) {
        let ring = hdr.flags & FLAG_INFO_RING_IDX != 0;
        unsafe {
            if ring {
                virgl::virgl_renderer_context_create_fence(
                    hdr.ctx_id,
                    virgl::FENCE_FLAG_MERGEABLE,
                    hdr.ring_idx as u32,
                    hdr.fence_id,
                );
            } else {
                virgl::virgl_renderer_create_fence(hdr.fence_id as u32, 0);
            }
        }

        self.pending.borrow_mut().push(PendingCmd {
            elem,
            vq,
            fence_id: hdr.fence_id,
            ctx_id: hdr.ctx_id,
            ring_idx: hdr.ring_idx,
            ring,
        });
        self.schedule_fence_poll();
    }

    /// Free elements of commands that never got their response.
    fn detach_pending(&self) {
        let mut pending = self.pending.borrow_mut();
        for cmd in pending.drain(..) {
            unsafe {
                sys::virtqueue_detach_element(cmd.vq, cmd.elem, 0);
                g_free(cmd.elem.cast());
            }
        }
    }

    fn destroy_all_gl_resources(&self) {
        let mut resources = self.resources.borrow_mut();
        for (id, res) in resources.iter_mut() {
            res.destroy_virgl(*id);
        }
        resources.clear();
    }

    fn reset_gl(&self) {
        self.fence_timer.timer.delete();
        self.detach_pending();

        if !self.gl_mode.get() {
            return;
        }
        self.destroy_all_gl_resources();
        if self.virgl_inited.get() {
            unsafe {
                virgl::virgl_renderer_force_ctx_0();
                virgl::virgl_renderer_reset();
            }
            self.virgl_inited.set(false);
        }
    }

    fn unrealize_gl(&self) {
        self.fence_timer.timer.delete();
        self.detach_pending();

        if !self.gl_mode.get() {
            return;
        }
        self.destroy_all_gl_resources();
        if self.virgl_inited.get() {
            unsafe { virgl::virgl_renderer_cleanup(ptr::null_mut()) };
            self.virgl_inited.set(false);
        }
    }

    unsafe fn handle_gl_control_cmd(
        &self,
        elem: *mut VirtQueueElement,
        vq: *mut VirtQueue,
    ) -> Option<u32> {
        let Some(hdr) = (unsafe { read_cmd::<gpu::virtio_gpu_ctrl_hdr>(elem) }) else {
            let hdr = gpu::virtio_gpu_ctrl_hdr::default();
            return Some(unsafe {
                self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
            });
        };

        unsafe { virgl::virgl_renderer_force_ctx_0() };

        match hdr.type_ {
            gpu::VIRTIO_GPU_CMD_GET_DISPLAY_INFO | gpu::VIRTIO_GPU_CMD_GET_EDID => {
                return Some(unsafe { self.handle_control_cmd(elem) });
            }
            gpu::VIRTIO_GPU_CMD_GET_CAPSET_INFO => {
                return Some(self.gl_get_capset_info(elem));
            }
            gpu::VIRTIO_GPU_CMD_GET_CAPSET => return Some(self.gl_get_capset(elem)),
            _ => {}
        }

        let resp = match hdr.type_ {
            gpu::VIRTIO_GPU_CMD_RESOURCE_CREATE_2D => unsafe { self.gl_create_2d(elem) },
            gpu::VIRTIO_GPU_CMD_RESOURCE_CREATE_3D => unsafe { self.gl_create_3d(elem) },
            gpu::VIRTIO_GPU_CMD_RESOURCE_UNREF => unsafe { self.gl_unref(elem) },
            gpu::VIRTIO_GPU_CMD_CTX_CREATE => unsafe { self.gl_ctx_create(elem) },
            gpu::VIRTIO_GPU_CMD_CTX_DESTROY => unsafe { self.gl_ctx_destroy(elem) },
            gpu::VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE => unsafe { self.gl_ctx_attach(elem) },
            gpu::VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE => unsafe { self.gl_ctx_detach(elem) },
            gpu::VIRTIO_GPU_CMD_SUBMIT_3D => unsafe { self.gl_submit_3d(elem) },
            gpu::VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D => unsafe { self.gl_transfer_2d(elem) },
            gpu::VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D => unsafe { self.gl_transfer_3d(elem) },
            gpu::VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D => unsafe { self.gl_transfer_from_3d(elem) },
            gpu::VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING => unsafe { self.gl_attach_backing(elem) },
            gpu::VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING => unsafe { self.gl_detach_backing(elem) },
            gpu::VIRTIO_GPU_CMD_SET_SCANOUT => unsafe { self.gl_set_scanout(elem) },
            gpu::VIRTIO_GPU_CMD_RESOURCE_FLUSH => unsafe { self.gl_flush(elem) },
            _ => gpu::VIRTIO_GPU_RESP_ERR_UNSPEC,
        };

        if resp != gpu::VIRTIO_GPU_RESP_OK_NODATA || hdr.flags & FLAG_FENCE == 0 {
            return Some(unsafe { self.respond_nodata(elem, &hdr, resp) });
        }

        unsafe { self.defer_fence(elem, vq, &hdr) };
        None
    }

    fn gl_get_capset_info(&self, elem: *const VirtQueueElement) -> u32 {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_get_capset_info>(elem) }) else {
            let hdr = gpu::virtio_gpu_ctrl_hdr::default();
            return unsafe {
                self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
            };
        };

        let mut resp = gpu::virtio_gpu_resp_capset_info {
            hdr: self.response_header(&cmd.hdr, gpu::VIRTIO_GPU_RESP_OK_CAPSET_INFO),
            ..Default::default()
        };
        if let Some(&capset_id) = self.capsets.borrow().get(cmd.capset_index as usize) {
            let (max_version, max_size) = virgl::cap_set(capset_id);
            resp.capset_id = capset_id;
            resp.capset_max_version = max_version;
            resp.capset_max_size = max_size;
        }

        unsafe { self.respond(elem, &resp) }
    }

    fn gl_get_capset(&self, elem: *const VirtQueueElement) -> u32 {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_get_capset>(elem) }) else {
            let hdr = gpu::virtio_gpu_ctrl_hdr::default();
            return unsafe {
                self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
            };
        };

        let (_, max_size) = virgl::cap_set(cmd.capset_id);
        if max_size == 0 {
            return unsafe {
                self.respond_nodata(elem, &cmd.hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
            };
        }

        let hdr_len = size_of::<gpu::virtio_gpu_ctrl_hdr>();
        let len = hdr_len + max_size as usize;
        let mut resp = Vec::new();
        if resp.try_reserve_exact(len).is_err() {
            return unsafe {
                self.respond_nodata(elem, &cmd.hdr, gpu::VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY)
            };
        }
        resp.resize(len, 0);

        unsafe {
            let hdr = self.response_header(&cmd.hdr, gpu::VIRTIO_GPU_RESP_OK_CAPSET);
            ptr::copy_nonoverlapping(ptr::addr_of!(hdr).cast::<u8>(), resp.as_mut_ptr(), hdr_len);
            virgl::virgl_renderer_fill_caps(
                cmd.capset_id,
                cmd.capset_version,
                resp.as_mut_ptr().add(hdr_len).cast(),
            );
            iov_from_buf((*elem).in_sg, (*elem).in_num, 0, &resp)
        }
    }

    unsafe fn gl_create_2d(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_create_2d>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };
        if cmd.resource_id == 0 || self.resources.borrow().contains_key(&cmd.resource_id) {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        }

        self.resources
            .borrow_mut()
            .insert(cmd.resource_id, Resource::new_virgl(cmd.width, cmd.height));

        let mut args = virgl::ResourceCreateArgs {
            handle: cmd.resource_id,
            target: 2,
            format: cmd.format,
            bind: 1 << 1,
            width: cmd.width,
            height: cmd.height,
            depth: 1,
            array_size: 1,
            last_level: 0,
            nr_samples: 0,
            flags: gpu::VIRTIO_GPU_RESOURCE_FLAG_Y_0_TOP,
        };
        unsafe { virgl::virgl_renderer_resource_create(&mut args, ptr::null_mut(), 0) };

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_create_3d(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_create_3d>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };
        if cmd.resource_id == 0 || self.resources.borrow().contains_key(&cmd.resource_id) {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        }

        self.resources
            .borrow_mut()
            .insert(cmd.resource_id, Resource::new_virgl(cmd.width, cmd.height));

        let mut args = virgl::ResourceCreateArgs {
            handle: cmd.resource_id,
            target: cmd.target,
            format: cmd.format,
            bind: cmd.bind,
            width: cmd.width,
            height: cmd.height,
            depth: cmd.depth,
            array_size: cmd.array_size,
            last_level: cmd.last_level,
            nr_samples: cmd.nr_samples,
            flags: cmd.flags,
        };
        unsafe { virgl::virgl_renderer_resource_create(&mut args, ptr::null_mut(), 0) };

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_unref(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_unref>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };
        if !self.resources.borrow().contains_key(&cmd.resource_id) {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        }

        self.disable_scanouts(cmd.resource_id);
        unsafe { virgl::virgl_renderer_force_ctx_0() };
        if let Some(mut res) = self.resources.borrow_mut().remove(&cmd.resource_id) {
            res.destroy_virgl(cmd.resource_id);
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_ctx_create(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_ctx_create>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        let nlen = min(cmd.nlen, cmd.debug_name.len() as u32);
        if cmd.context_init != 0 {
            unsafe {
                virgl::virgl_renderer_context_create_with_flags(
                    cmd.hdr.ctx_id,
                    cmd.context_init,
                    nlen,
                    cmd.debug_name.as_ptr(),
                );
            }
        } else {
            unsafe {
                virgl::virgl_renderer_context_create(cmd.hdr.ctx_id, nlen, cmd.debug_name.as_ptr());
            }
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_ctx_destroy(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_ctx_destroy>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        unsafe { virgl::virgl_renderer_context_destroy(cmd.hdr.ctx_id) };

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_ctx_attach(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_ctx_resource>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        unsafe {
            virgl::virgl_renderer_ctx_attach_resource(
                cmd.hdr.ctx_id as c_int,
                cmd.resource_id as c_int,
            );
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_ctx_detach(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_ctx_resource>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        unsafe {
            virgl::virgl_renderer_ctx_detach_resource(
                cmd.hdr.ctx_id as c_int,
                cmd.resource_id as c_int,
            );
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_submit_3d(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_cmd_submit>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };
        if cmd.size > MAX_CMD_SUBMIT_SIZE {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        }

        let size = cmd.size as usize;
        let mut buf = Vec::new();
        if buf.try_reserve_exact(size).is_err() {
            return gpu::VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        }
        buf.resize(size, 0);

        let n = unsafe {
            iov_to_buf(
                (*elem).out_sg,
                (*elem).out_num,
                size_of::<gpu::virtio_gpu_cmd_submit>(),
                &mut buf,
            )
        };
        if n != size {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        }

        unsafe {
            virgl::virgl_renderer_submit_cmd(
                buf.as_mut_ptr().cast(),
                cmd.hdr.ctx_id as c_int,
                (cmd.size / 4) as c_int,
            );
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_transfer_2d(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_transfer_to_host_2d>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        let mut box_ = gpu::virtio_gpu_box {
            x: cmd.r.x,
            y: cmd.r.y,
            z: 0,
            w: cmd.r.width,
            h: cmd.r.height,
            d: 1,
        };
        unsafe {
            virgl::virgl_renderer_transfer_write_iov(
                cmd.resource_id,
                0,
                0,
                0,
                0,
                ptr::addr_of_mut!(box_).cast(),
                cmd.offset,
                ptr::null_mut(),
                0,
            );
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_transfer_3d(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(mut cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_transfer_host_3d>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        unsafe {
            virgl::virgl_renderer_transfer_write_iov(
                cmd.resource_id,
                cmd.hdr.ctx_id,
                cmd.level as c_int,
                cmd.stride,
                cmd.layer_stride,
                ptr::addr_of_mut!(cmd.box_).cast(),
                cmd.offset,
                ptr::null_mut(),
                0,
            );
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_transfer_from_3d(
        &self,
        elem: *const VirtQueueElement,
    ) -> gpu::virtio_gpu_ctrl_type {
        let Some(mut cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_transfer_host_3d>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        unsafe {
            virgl::virgl_renderer_transfer_read_iov(
                cmd.resource_id,
                cmd.hdr.ctx_id,
                cmd.level,
                cmd.stride,
                cmd.layer_stride,
                ptr::addr_of_mut!(cmd.box_).cast(),
                cmd.offset,
                ptr::null_mut(),
                0,
            );
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_attach_backing(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_attach_backing>(elem) })
        else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        let dma_as = self.dma_as().cast::<vgpu::AddressSpace>();
        let mut iov = ptr::null_mut();
        let mut iov_cnt = 0;
        let ret = unsafe {
            mapping::create_mapping(
                c"virtio-gpu".as_ptr(),
                dma_as,
                (*elem).out_sg.cast(),
                (*elem).out_num,
                size_of::<gpu::virtio_gpu_resource_attach_backing>(),
                cmd.nr_entries,
                ptr::null_mut(),
                &mut iov,
                &mut iov_cnt,
            )
        };
        if ret < 0 {
            return gpu::VIRTIO_GPU_RESP_ERR_UNSPEC;
        }

        let ret = unsafe {
            virgl::virgl_renderer_resource_attach_iov(cmd.resource_id, iov.cast(), iov_cnt as c_int)
        };
        if ret != 0 {
            unsafe { mapping::cleanup_iov(dma_as, iov.cast(), iov_cnt) };
            return gpu::VIRTIO_GPU_RESP_ERR_UNSPEC;
        }

        if let Some(res) = self.resources.borrow_mut().get_mut(&cmd.resource_id) {
            res.dma_as = dma_as;
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_detach_backing(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_detach_backing>(elem) })
        else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        let mut iov = ptr::null_mut();
        let mut iov_cnt = 0;
        unsafe {
            virgl::virgl_renderer_resource_detach_iov(cmd.resource_id, &mut iov, &mut iov_cnt);
        }
        if !iov.is_null() && iov_cnt != 0 {
            unsafe {
                mapping::cleanup_iov(self.dma_as().cast(), iov.cast(), iov_cnt as u32);
            }
        }

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_set_scanout(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_set_scanout>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };
        if cmd.scanout_id >= self.max_outputs {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
        }
        // The C GL device marks the GPU display as active before looking at
        // the resource, so mirror that here.
        self.gpu_enabled.set(true);
        if cmd.resource_id == 0 {
            self.disable_scanout(cmd.scanout_id as usize);
            return gpu::VIRTIO_GPU_RESP_OK_NODATA;
        }

        let mut ext = virgl::ResourceInfoExt {
            version: 0,
            ..Default::default()
        };
        if unsafe { virgl::virgl_renderer_resource_get_info_ext(cmd.resource_id, &mut ext) } != 0 {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        }
        let d3d_tex2d = ext.d3d_tex2d;
        let info = ext.base;

        if cmd.r.width < MIN_SCANOUT_SIZE
            || cmd.r.height < MIN_SCANOUT_SIZE
            || !rect_fits(&cmd.r, info.width, info.height)
        {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        }

        let con = self.consoles.get()[cmd.scanout_id as usize];
        if con.is_null() {
            return gpu::VIRTIO_GPU_RESP_ERR_UNSPEC;
        }

        unsafe {
            ui::resize(con, cmd.r.width as i32, cmd.r.height as i32);
            virgl::virgl_renderer_force_ctx_0();
            ui::gl_scanout_texture(
                con,
                info.tex_id,
                info.flags & gpu::VIRTIO_GPU_RESOURCE_FLAG_Y_0_TOP != 0,
                info.width,
                info.height,
                cmd.r.x,
                cmd.r.y,
                cmd.r.width,
                cmd.r.height,
                d3d_tex2d,
            );
        }

        self.scanouts.borrow_mut()[cmd.scanout_id as usize] = Scanout {
            resource_id: cmd.resource_id,
            x: cmd.r.x,
            y: cmd.r.y,
            width: cmd.r.width,
            height: cmd.r.height,
            ..Scanout::default()
        };

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }

    unsafe fn gl_flush(&self, elem: *const VirtQueueElement) -> gpu::virtio_gpu_ctrl_type {
        let Some(cmd) = (unsafe { read_cmd::<gpu::virtio_gpu_resource_flush>(elem) }) else {
            return gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        };

        let scanouts = self.scanouts.borrow();
        let consoles = self.consoles.get();
        for (i, scanout) in scanouts.iter().enumerate().take(self.max_outputs as usize) {
            if scanout.resource_id == cmd.resource_id && !consoles[i].is_null() {
                unsafe {
                    ui::gl_update(consoles[i], cmd.r.x, cmd.r.y, cmd.r.width, cmd.r.height);
                }
            }
        }

        // Display callbacks may change the current GL context.
        unsafe { virgl::virgl_renderer_force_ctx_0() };

        gpu::VIRTIO_GPU_RESP_OK_NODATA
    }
}

#[cfg(VIRGL)]
unsafe extern "C" fn write_fence(opaque: *mut c_void, fence: u32) {
    let dev = unsafe { &*(opaque as *const VirtIOGPURust) };
    dev.flush_fences(|cmd| !cmd.ring && cmd.fence_id <= fence as u64);
}

#[cfg(VIRGL)]
unsafe extern "C" fn write_context_fence(
    opaque: *mut c_void,
    ctx_id: u32,
    ring_idx: u32,
    fence_id: u64,
) {
    let dev = unsafe { &*(opaque as *const VirtIOGPURust) };
    dev.flush_fences(|cmd| {
        cmd.ring
            && cmd.ctx_id == ctx_id
            && u32::from(cmd.ring_idx) == ring_idx
            && cmd.fence_id <= fence_id
    });
}

#[cfg(VIRGL)]
unsafe extern "C" fn create_gl_context(
    opaque: *mut c_void,
    scanout_idx: c_int,
    param: *mut virgl::GlCtxParam,
) -> *mut c_void {
    let dev = unsafe { &*(opaque as *const VirtIOGPURust) };
    if scanout_idx < 0 || scanout_idx as u32 >= dev.max_outputs {
        return ptr::null_mut();
    }
    let con = dev.consoles.get()[scanout_idx as usize];
    if con.is_null() {
        return ptr::null_mut();
    }

    let param = unsafe { &*param };
    let mut params = ui::QemuGLParams {
        major_ver: param.major_ver,
        minor_ver: param.minor_ver,
    };
    unsafe { ui::gl_ctx_create(con, &mut params) }
}

#[cfg(VIRGL)]
unsafe extern "C" fn destroy_gl_context(opaque: *mut c_void, ctx: *mut c_void) {
    let dev = unsafe { &*(opaque as *const VirtIOGPURust) };
    let con = dev.consoles.get()[0];
    if !con.is_null() {
        unsafe { ui::gl_ctx_destroy(con, ctx) };
    }
}

#[cfg(VIRGL)]
unsafe extern "C" fn make_current(
    opaque: *mut c_void,
    scanout_idx: c_int,
    ctx: *mut c_void,
) -> c_int {
    let dev = unsafe { &*(opaque as *const VirtIOGPURust) };
    if scanout_idx < 0 || scanout_idx as u32 >= dev.max_outputs {
        return -1;
    }
    let con = dev.consoles.get()[scanout_idx as usize];
    if con.is_null() {
        return -1;
    }
    unsafe { ui::gl_ctx_make_current(con, ctx) }
}

/// QOM type name of the Rust GL device.
#[cfg(VIRGL)]
pub const TYPE_VIRTIO_GPU_GL: &CStr = c"virtio-gpu-gl-device";

/// The OpenGL variant of the Rust virtio-gpu device.
#[cfg(VIRGL)]
#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct VirtIOGPURustGl {
    parent_obj: ParentField<VirtIOGPURust>,
}

#[cfg(VIRGL)]
qom_isa!(VirtIOGPURustGl: VirtIOGPURust, VirtIODevice, DeviceState, Object);

#[cfg(VIRGL)]
unsafe impl ObjectType for VirtIOGPURustGl {
    type Class = <VirtIOGPURust as ObjectType>::Class;
    const TYPE_NAME: &'static CStr = TYPE_VIRTIO_GPU_GL;
}

#[cfg(VIRGL)]
impl ObjectImpl for VirtIOGPURustGl {
    type ParentType = VirtIOGPURust;

    const CLASS_INIT: fn(&mut Self::Class) =
        <VirtIOGPURust as ObjectType>::Class::class_init::<Self>;
}

#[cfg(VIRGL)]
impl DeviceImpl for VirtIOGPURustGl {}

#[cfg(VIRGL)]
impl ResettablePhasesImpl for VirtIOGPURustGl {}

#[cfg(VIRGL)]
impl VirtioDeviceImpl for VirtIOGPURustGl {
    const REALIZE: Option<fn(&Self) -> util::Result<()>> = Some(Self::gl_realize);
    const GET_FEATURES: Option<fn(&Self, u64) -> u64> = Some(Self::gl_get_features);
    const GET_CONFIG: Option<fn(&Self, &mut [u8])> = Some(Self::gl_get_config);
    const SET_CONFIG: Option<fn(&Self, &[u8])> = Some(Self::gl_set_config);
    const RESET: Option<fn(&Self)> = Some(Self::gl_reset);
    const UNREALIZE: Option<fn(&Self)> = Some(Self::gl_unrealize);
}

#[cfg(VIRGL)]
impl VirtIOGPURustGl {
    fn gl_realize(&self) -> util::Result<()> {
        if cfg!(target_endian = "big") {
            return Err(util::Error::msg(
                "virtio-gpu-gl is not supported on big-endian hosts",
            ));
        }
        // virglrenderer keeps global state, so only one GL device may exist.
        // At realize time this device is already in the QOM tree, so the
        // lookup finds it; a second device makes the lookup ambiguous.
        let existing = unsafe {
            qom::bindings::object_resolve_path_type(
                c"".as_ptr(),
                TYPE_VIRTIO_GPU_GL.as_ptr(),
                ptr::null_mut(),
            )
        };
        if existing.is_null() {
            return Err(util::Error::msg(
                "at most one virtio-gpu-gl-device is permitted",
            ));
        }
        if unsafe { display_opengl } == 0 {
            return Err(util::Error::msg("virtio-gpu-gl requires OpenGL support"));
        }

        self.parent_obj.gl_mode.set(true);
        *self.parent_obj.capsets.borrow_mut() = VirtIOGPURust::gl_capsets();

        // The PCI wrapper provides the shared memory region.  Map it
        // before the parent realize, like the C GL device does.
        let parent = &self.parent_obj;
        if parent.hostmem.0 > 0 {
            let Some(handle) = hostmem::init(parent.hostmem_mr, parent.hostmem.0) else {
                return Err(util::Error::msg(
                    "virgl hostmem region could not be initialized",
                ));
            };
            parent.hostmem_handle.set(handle);
        }

        self.parent_obj.realize()
    }

    fn gl_get_features(&self, features: u64) -> u64 {
        // Blob resources are not implemented by the GL device yet.
        let features = self.parent_obj.get_features(features) & !FEATURE_RESOURCE_BLOB;
        features | (1 << gpu::VIRTIO_GPU_F_VIRGL) | (1 << gpu::VIRTIO_GPU_F_CONTEXT_INIT)
    }

    fn gl_get_config(&self, config: &mut [u8]) {
        self.parent_obj.get_config(config);
    }

    fn gl_set_config(&self, config: &[u8]) {
        self.parent_obj.set_config(config);
    }

    fn gl_reset(&self) {
        self.parent_obj.reset();
    }

    fn gl_unrealize(&self) {
        self.parent_obj.unrealize();
    }
}

/// `PIXMAN_FORMAT` from `pixman.h`.
const fn pixman_format_code(bpp: u32, type_: u32, a: u32, r: u32, g: u32, b: u32) -> u32 {
    (bpp << 24) | (type_ << 16) | (a << 12) | (r << 8) | (g << 4) | b
}

const PIXMAN_TYPE_ARGB: u32 = 2;
const PIXMAN_TYPE_ABGR: u32 = 3;
const PIXMAN_TYPE_BGRA: u32 = 8;
const PIXMAN_TYPE_RGBA: u32 = 9;

/// Translate a virtio-gpu pixel format to a pixman format.
///
/// Mirrors `virtio_gpu_get_pixman_format()` and the `PIXMAN_BE_*`
/// definitions in `include/ui/qemu-pixman.h`.
fn pixman_format(format: u32) -> u32 {
    if cfg!(target_endian = "big") {
        match format {
            gpu::VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_BGRA, 0, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_BGRA, 8, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_ARGB, 0, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_ARGB, 8, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_RGBA, 0, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_RGBA, 8, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_ABGR, 0, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_ABGR, 8, 8, 8, 8)
            }
            _ => 0,
        }
    } else {
        match format {
            gpu::VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_ARGB, 0, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_ARGB, 8, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_BGRA, 0, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_BGRA, 8, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_ABGR, 0, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_ABGR, 8, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_RGBA, 0, 8, 8, 8)
            }
            gpu::VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM => {
                pixman_format_code(32, PIXMAN_TYPE_RGBA, 8, 8, 8, 8)
            }
            _ => 0,
        }
    }
}

/// Return whether the host supports a virtio-gpu 2D pixel format.
///
/// The host memory a 2D image of the given size occupies.
///
/// This mirrors `calc_image_hostmem()` in C, which fails for images that
/// do not fit in 32 bits.
fn image_hostmem(width: u32, height: u32) -> Option<u64> {
    let stride = u64::from(width) * BYTES_PER_PIXEL as u64;
    let size = u64::from(height) * stride;
    (size <= u64::from(u32::MAX)).then_some(size)
}

/// Mirrors `virtio_gpu_get_pixman_format()`: all supported formats are
/// 32 bits per pixel.
fn is_supported_format(format: u32) -> bool {
    matches!(
        format,
        gpu::VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM
            | gpu::VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM
            | gpu::VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM
            | gpu::VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM
            | gpu::VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM
            | gpu::VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM
            | gpu::VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM
            | gpu::VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM
    )
}

/// Intersect a flush rectangle with a scanout.
///
/// The returned rectangle is relative to the scanout surface.
fn intersect(r: &gpu::virtio_gpu_rect, scanout: &Scanout) -> Option<(u32, u32, u32, u32)> {
    let x0 = u64::from(r.x).max(u64::from(scanout.x));
    let y0 = u64::from(r.y).max(u64::from(scanout.y));
    let x1 =
        (u64::from(r.x) + u64::from(r.width)).min(u64::from(scanout.x) + u64::from(scanout.width));
    let y1 = (u64::from(r.y) + u64::from(r.height))
        .min(u64::from(scanout.y) + u64::from(scanout.height));

    if x0 >= x1 || y0 >= y1 {
        return None;
    }

    Some((
        (x0 - u64::from(scanout.x)) as u32,
        (y0 - u64::from(scanout.y)) as u32,
        (x1 - x0) as u32,
        (y1 - y0) as u32,
    ))
}

/// Total length of the mapped guest buffers.
unsafe fn iov_size(iov: *const vgpu::iovec, count: u32) -> u64 {
    let mut size = 0u64;
    for i in 0..count as usize {
        size += unsafe { (*iov.add(i)).iov_len } as u64;
    }
    size
}

/// Return whether `r` lies completely inside a `width` x `height` resource.
fn rect_fits(r: &gpu::virtio_gpu_rect, width: u32, height: u32) -> bool {
    u64::from(r.x) + u64::from(r.width) <= u64::from(width)
        && u64::from(r.y) + u64::from(r.height) <= u64::from(height)
        && r.width <= width
        && r.height <= height
}

unsafe extern "C" fn handle_control(vdev: *mut sys::VirtIODevice, vq: *mut VirtQueue) {
    let dev = unsafe { &*vdev.cast::<VirtIOGPURust>() };

    #[cfg(VIRGL)]
    if dev.gl_mode.get() && !dev.ensure_virgl_init() {
        return;
    }

    loop {
        let elem = unsafe { sys::virtqueue_pop(vq, size_of::<VirtQueueElement>()) }
            .cast::<VirtQueueElement>();
        if elem.is_null() {
            break;
        }

        #[cfg(VIRGL)]
        let len = if dev.gl_mode.get() {
            unsafe { dev.handle_gl_control_cmd(elem, vq) }
        } else {
            Some(unsafe { dev.handle_control_cmd(elem) })
        };
        #[cfg(not(VIRGL))]
        let len = Some(unsafe { dev.handle_control_cmd(elem) });

        let Some(len) = len else {
            continue;
        };

        unsafe {
            sys::virtqueue_push(vq, elem, len);
            sys::virtio_notify(vdev, vq);
            g_free(elem.cast());
        }
    }
}

unsafe extern "C" fn handle_cursor(vdev: *mut sys::VirtIODevice, vq: *mut VirtQueue) {
    let dev = unsafe { &*vdev.cast::<VirtIOGPURust>() };

    loop {
        let elem = unsafe { sys::virtqueue_pop(vq, size_of::<VirtQueueElement>()) }
            .cast::<VirtQueueElement>();
        if elem.is_null() {
            break;
        }

        if let Some(cmd) = unsafe { read_cmd::<gpu::virtio_gpu_update_cursor>(elem) } {
            dev.update_cursor(&cmd);
        }

        unsafe {
            sys::virtqueue_push(vq, elem, 0);
            sys::virtio_notify(vdev, vq);
            g_free(elem.cast());
        }
    }
}

unsafe extern "C" {
    /// The virtio core state, saved by the generic virtio code.
    static virtio_vmstate_info: mig::VMStateInfo;

    /// Free a `VirtQueueElement` returned by `virtqueue_pop()`.
    fn g_free(ptr: *mut c_void);

    /// Allocate zeroed memory.
    fn g_malloc0(size: usize) -> *mut c_void;
}

static VMSTATE_INFO_VIRTIO_GPU: mig::VMStateInfo = mig::VMStateInfo {
    name: c"virtio-gpu".as_ptr(),
    get: Some(virtio_gpu_get),
    put: Some(virtio_gpu_put),
    load: None,
    save: None,
};

static VMSTATE_INFO_VIRTIO_GPU_BLOB: mig::VMStateInfo = mig::VMStateInfo {
    name: c"blob".as_ptr(),
    get: Some(virtio_gpu_blob_get),
    put: Some(virtio_gpu_blob_put),
    load: None,
    save: None,
};

const VMSTATE_VIRTIO_GPU_BLOB: VMStateDescription<VirtIOGPURust> =
    VMStateDescriptionBuilder::<VirtIOGPURust>::new()
        .name(c"virtio-gpu/blob")
        .version_id(VIRTIO_GPU_VM_VERSION)
        .minimum_version_id(VIRTIO_GPU_VM_VERSION)
        .needed(&VirtIOGPURust::blob_needed)
        .fields(vmstate_fields! {
            mig::VMStateField {
                name: c"virtio-gpu/blob".as_ptr(),
                info: std::ptr::addr_of!(VMSTATE_INFO_VIRTIO_GPU_BLOB),
                flags: mig::VMStateFlags::VMS_SINGLE,
                ..common::Zeroable::ZERO
            },
        })
        .build();

const VMSTATE_VIRTIO_GPU: VMStateDescription<VirtIOGPURust> =
    VMStateDescriptionBuilder::<VirtIOGPURust>::new()
        .name(c"virtio-gpu")
        .version_id(VIRTIO_GPU_VM_VERSION)
        .minimum_version_id(VIRTIO_GPU_VM_VERSION)
        .post_load(&VirtIOGPURust::post_load)
        .fields(vmstate_fields! {
            mig::VMStateField {
                name: c"virtio".as_ptr(),
                info: std::ptr::addr_of!(virtio_vmstate_info),
                flags: mig::VMStateFlags::VMS_SINGLE,
                ..common::Zeroable::ZERO
            },
            mig::VMStateField {
                name: c"virtio-gpu".as_ptr(),
                info: std::ptr::addr_of!(VMSTATE_INFO_VIRTIO_GPU),
                flags: mig::VMStateFlags::VMS_SINGLE,
                ..common::Zeroable::ZERO
            },
        })
        .subsections(vmstate_subsections! {
            VMSTATE_VIRTIO_GPU_BLOB
        })
        .build();

/// Save the resources and scanouts in the format used by the C device.
unsafe extern "C" fn virtio_gpu_put(
    f: *mut util::bindings::QEMUFile,
    pv: *mut c_void,
    _size: usize,
    _field: *const mig::VMStateField,
    _vmdesc: *mut util::bindings::JSONWriter,
) -> c_int {
    let dev = unsafe { &*pv.cast::<VirtIOGPURust>() };
    let resources = unsafe { &*dev.resources.as_ptr() };

    for (id, res) in resources {
        let Backing::Pixman { data, .. } = &res.backing else {
            continue;
        };
        unsafe {
            mig::qemu_put_be32(f, *id);
            mig::qemu_put_be32(f, res.width);
            mig::qemu_put_be32(f, res.height);
            mig::qemu_put_be32(f, res.format);
            mig::qemu_put_be32(f, res.iov_cnt);
            for i in 0..res.iov_cnt as usize {
                mig::qemu_put_be64(f, *res.addrs.add(i));
                mig::qemu_put_be32(f, (*res.iov.add(i)).iov_len as u32);
            }
            mig::qemu_put_buffer(f, data.as_ptr(), data.len());
        }
    }

    let scanouts = unsafe { &*dev.scanouts.as_ptr() };
    let cursors = unsafe { &*dev.cursor_state.as_ptr() };
    unsafe {
        mig::qemu_put_be32(f, 0);
        mig::qemu_put_be32(f, u32::from(*dev.gpu_enabled.as_ptr()));
        mig::qemu_put_be32(f, dev.max_outputs);
    }
    for i in 0..dev.max_outputs as usize {
        let scanout = &scanouts[i];
        let cursor = &cursors[i];
        unsafe {
            mig::qemu_put_be32(f, scanout.resource_id);
            mig::qemu_put_be32(f, scanout.width);
            mig::qemu_put_be32(f, scanout.height);
            mig::qemu_put_be32(f, scanout.x);
            mig::qemu_put_be32(f, scanout.y);
            mig::qemu_put_be32(f, cursor.resource_id);
            mig::qemu_put_be32(f, cursor.hot_x);
            mig::qemu_put_be32(f, cursor.hot_y);
            mig::qemu_put_be32(f, cursor.pos.x);
            mig::qemu_put_be32(f, cursor.pos.y);
            if dev.scanout_vmstate_version >= 2 {
                mig::qemu_put_be32(f, scanout.fb_format);
                mig::qemu_put_be32(f, 0);
                mig::qemu_put_be32(f, scanout.fb_width);
                mig::qemu_put_be32(f, scanout.fb_height);
                mig::qemu_put_be32(f, scanout.fb_stride);
                mig::qemu_put_be32(f, scanout.fb_offset);
            }
        }
    }

    unsafe { mig::qemu_file_get_error(f) }
}

/// Load the resources and scanouts in the format used by the C device.
unsafe extern "C" fn virtio_gpu_get(
    f: *mut util::bindings::QEMUFile,
    pv: *mut c_void,
    _size: usize,
    _field: *const mig::VMStateField,
) -> c_int {
    let dev = unsafe { &*pv.cast::<VirtIOGPURust>() };
    let resources = unsafe { &mut *dev.resources.as_ptr() };
    resources.clear();
    dev.hostmem_used.set(0);

    loop {
        let id = unsafe { mig::qemu_get_be32(f) };
        if id == 0 {
            break;
        }
        if resources.contains_key(&id) {
            return -EINVAL;
        }

        let width = unsafe { mig::qemu_get_be32(f) };
        let height = unsafe { mig::qemu_get_be32(f) };
        let format = unsafe { mig::qemu_get_be32(f) };
        if pixman_format(format) == 0 {
            return -EINVAL;
        }
        // C rejects images it cannot account for instead of allocating them.
        if image_hostmem(width, height).is_none() {
            return -EINVAL;
        }
        let Some(mut res) = Resource::new_pixman(width, height, format) else {
            return -ENOMEM;
        };

        let iov_cnt = unsafe { mig::qemu_get_be32(f) };
        let mut addrs = ptr::null_mut::<u64>();
        let mut iov = ptr::null_mut::<vgpu::iovec>();
        if iov_cnt > 0 {
            addrs = unsafe { g_malloc0(iov_cnt as usize * size_of::<u64>()) }.cast::<u64>();
            iov = unsafe { g_malloc0(iov_cnt as usize * size_of::<vgpu::iovec>()) }
                .cast::<vgpu::iovec>();
            if addrs.is_null() || iov.is_null() {
                unsafe {
                    g_free(addrs.cast());
                    g_free(iov.cast());
                }
                return -ENOMEM;
            }
            for i in 0..iov_cnt as usize {
                unsafe {
                    *addrs.add(i) = mig::qemu_get_be64(f);
                    (*iov.add(i)).iov_len = mig::qemu_get_be32(f) as usize;
                }
            }
        }

        let Backing::Pixman { data, .. } = &mut res.backing else {
            unreachable!();
        };
        let n = unsafe { mig::qemu_get_buffer(f, data.as_mut_ptr(), data.len()) };
        if n != data.len() {
            unsafe {
                g_free(addrs.cast());
                g_free(iov.cast());
            }
            return -EIO;
        }

        let mut mapped = iov_cnt;
        if iov_cnt > 0
            && !unsafe {
                mapping::restore_mapping(
                    dev.dma_as().cast::<vgpu::AddressSpace>(),
                    addrs,
                    iov,
                    &mut mapped,
                )
            }
        {
            unsafe {
                mapping::cleanup_iov(dev.dma_as().cast::<vgpu::AddressSpace>(), iov, mapped);
                g_free(addrs.cast());
            }
            return -EIO;
        }

        res.dma_as = dev.dma_as().cast();
        res.addrs = addrs;
        res.iov = iov;
        res.iov_cnt = iov_cnt;
        dev.hostmem_used.set(dev.hostmem_used.get() + res.hostmem);
        resources.insert(id, res);
    }

    let enabled = unsafe { mig::qemu_get_be32(f) };
    unsafe {
        *dev.gpu_enabled.as_ptr() = enabled != 0;
    }

    let max_outputs = unsafe { mig::qemu_get_be32(f) };
    if max_outputs != dev.max_outputs {
        return -EINVAL;
    }

    let scanouts = unsafe { &mut *dev.scanouts.as_ptr() };
    let cursors = unsafe { &mut *dev.cursor_state.as_ptr() };
    for i in 0..dev.max_outputs as usize {
        let mut scanout = Scanout::default();
        let mut cursor = gpu::virtio_gpu_update_cursor::default();
        unsafe {
            scanout.resource_id = mig::qemu_get_be32(f);
            scanout.width = mig::qemu_get_be32(f);
            scanout.height = mig::qemu_get_be32(f);
            scanout.x = mig::qemu_get_be32(f);
            scanout.y = mig::qemu_get_be32(f);
            cursor.resource_id = mig::qemu_get_be32(f);
            cursor.hot_x = mig::qemu_get_be32(f);
            cursor.hot_y = mig::qemu_get_be32(f);
            cursor.pos.x = mig::qemu_get_be32(f);
            cursor.pos.y = mig::qemu_get_be32(f);
            cursor.pos.scanout_id = i as u32;
            if dev.scanout_vmstate_version >= 2 {
                scanout.fb_format = mig::qemu_get_be32(f);
                let _ = mig::qemu_get_be32(f);
                scanout.fb_width = mig::qemu_get_be32(f);
                scanout.fb_height = mig::qemu_get_be32(f);
                scanout.fb_stride = mig::qemu_get_be32(f);
                scanout.fb_offset = mig::qemu_get_be32(f);
            }
        }
        scanouts[i] = scanout;
        cursors[i] = cursor;
    }

    unsafe { mig::qemu_file_get_error(f) }
}

/// Save the guest-backed blobs in the format used by the C device.
unsafe extern "C" fn virtio_gpu_blob_put(
    f: *mut util::bindings::QEMUFile,
    pv: *mut c_void,
    _size: usize,
    _field: *const mig::VMStateField,
    _vmdesc: *mut util::bindings::JSONWriter,
) -> c_int {
    let dev = unsafe { &*pv.cast::<VirtIOGPURust>() };
    let resources = unsafe { &*dev.resources.as_ptr() };

    for (id, res) in resources {
        let Backing::Blob { blob_size, .. } = &res.backing else {
            continue;
        };
        unsafe {
            mig::qemu_put_be32(f, *id);
            // The C stream stores the size in 32 bits.
            mig::qemu_put_be32(f, *blob_size as u32);
            mig::qemu_put_be32(f, res.iov_cnt);
            for i in 0..res.iov_cnt as usize {
                mig::qemu_put_be64(f, *res.addrs.add(i));
                mig::qemu_put_be32(f, (*res.iov.add(i)).iov_len as u32);
            }
        }
    }
    unsafe { mig::qemu_put_be32(f, 0) };

    unsafe { mig::qemu_file_get_error(f) }
}

/// Load the guest-backed blobs in the format used by the C device.
unsafe extern "C" fn virtio_gpu_blob_get(
    f: *mut util::bindings::QEMUFile,
    pv: *mut c_void,
    _size: usize,
    _field: *const mig::VMStateField,
) -> c_int {
    let dev = unsafe { &*pv.cast::<VirtIOGPURust>() };
    let resources = unsafe { &mut *dev.resources.as_ptr() };

    loop {
        let id = unsafe { mig::qemu_get_be32(f) };
        if id == 0 {
            break;
        }
        if resources.contains_key(&id) {
            return -EINVAL;
        }

        let blob_size = u64::from(unsafe { mig::qemu_get_be32(f) });
        let mut res = Resource::new_blob(blob_size);
        let mut blob_mapping = None;
        let iov_cnt = unsafe { mig::qemu_get_be32(f) };
        let mut addrs = ptr::null_mut::<u64>();
        let mut iov = ptr::null_mut::<vgpu::iovec>();
        if iov_cnt > 0 {
            addrs = unsafe { g_malloc0(iov_cnt as usize * size_of::<u64>()) }.cast::<u64>();
            iov = unsafe { g_malloc0(iov_cnt as usize * size_of::<vgpu::iovec>()) }
                .cast::<vgpu::iovec>();
            if addrs.is_null() || iov.is_null() {
                unsafe {
                    g_free(addrs.cast());
                    g_free(iov.cast());
                }
                return -EINVAL;
            }
            for i in 0..iov_cnt as usize {
                unsafe {
                    *addrs.add(i) = mig::qemu_get_be64(f);
                    (*iov.add(i)).iov_len = mig::qemu_get_be32(f) as usize;
                }
            }
            if unsafe { iov_size(iov, iov_cnt) } < blob_size {
                unsafe {
                    g_free(addrs.cast());
                    g_free(iov.cast());
                }
                return -EINVAL;
            }

            let mut mapped = iov_cnt;
            if !unsafe {
                mapping::restore_mapping(
                    dev.dma_as().cast::<vgpu::AddressSpace>(),
                    addrs,
                    iov,
                    &mut mapped,
                )
            } {
                unsafe {
                    mapping::cleanup_iov(dev.dma_as().cast::<vgpu::AddressSpace>(), iov, mapped);
                    g_free(addrs.cast());
                }
                return -EINVAL;
            }

            let Some(mapping) = udmabuf::Mapping::new(iov, iov_cnt, blob_size) else {
                unsafe {
                    mapping::cleanup_iov(dev.dma_as().cast::<vgpu::AddressSpace>(), iov, mapped);
                    g_free(addrs.cast());
                }
                return -EINVAL;
            };
            blob_mapping = Some(mapping);
        }

        res.backing = Backing::Blob {
            blob_size,
            udmabuf: blob_mapping,
        };
        res.dma_as = dev.dma_as().cast();
        res.addrs = addrs;
        res.iov = iov;
        res.iov_cnt = iov_cnt;
        resources.insert(id, res);
    }

    unsafe { mig::qemu_file_get_error(f) }
}

impl VirtIOGPURust {
    fn blob_needed(&self) -> bool {
        self.blob
    }

    fn post_load(&self, _version_id: u8) -> Result<(), migration::InvalidError> {
        let scanouts = self.scanouts.borrow();
        let resources = self.resources.borrow();
        let consoles = self.consoles.get();

        for i in 0..self.max_outputs as usize {
            let scanout = &scanouts[i];
            if scanout.resource_id == 0 {
                continue;
            }
            let Some(res) = resources.get(&scanout.resource_id) else {
                return Err(migration::InvalidError);
            };
            let con = consoles[i];
            if con.is_null() {
                continue;
            }

            let (data, width, height, stride, format, offset) = match &res.backing {
                Backing::Pixman {
                    pixman_format,
                    data,
                } => {
                    let (width, height, stride, offset, format) = if scanout.fb_format != 0 {
                        (
                            scanout.width,
                            scanout.height,
                            scanout.fb_stride as i32,
                            scanout.fb_offset as usize,
                            scanout.fb_format,
                        )
                    } else {
                        (
                            res.width,
                            res.height,
                            res.width as i32 * BYTES_PER_PIXEL as i32,
                            0,
                            *pixman_format,
                        )
                    };
                    (
                        data.as_ptr() as *mut u8,
                        width,
                        height,
                        stride,
                        format,
                        offset,
                    )
                }
                Backing::Blob { .. } => {
                    // The pixels live in guest memory and are mapped again
                    // when the blob subsection is loaded.
                    let data = res.blob_ptr();
                    if scanout.fb_format == 0 || data.is_null() {
                        return Err(migration::InvalidError);
                    }
                    (
                        data,
                        scanout.width,
                        scanout.height,
                        scanout.fb_stride as i32,
                        scanout.fb_format,
                        scanout.fb_offset as usize,
                    )
                }
                Backing::Virgl => continue,
            };

            let surface = unsafe {
                ui::create_surface(
                    width as i32,
                    height as i32,
                    format,
                    stride,
                    data.add(offset),
                )
            };
            if surface.is_null() {
                return Err(migration::InvalidError);
            }
            unsafe {
                ui::set_surface(con, surface);
                ui::update(con, 0, 0, 0, 0);
            }

            let cursor = self.cursor_state.borrow()[i];
            if cursor.resource_id != 0 {
                self.update_cursor(&cursor);
            }
        }

        Ok(())
    }
}

/// Read a fixed-size command structure from the guest's readable
/// scatter-gather list.  Returns `None` if the buffer is too short.
unsafe fn read_cmd<T: Default>(elem: *const VirtQueueElement) -> Option<T> {
    let mut cmd = T::default();
    let bytes = unsafe { slice_from_ptr_mut(ptr::addr_of_mut!(cmd).cast::<u8>(), size_of::<T>()) };
    let n = unsafe { iov_to_buf((*elem).out_sg, (*elem).out_num, 0, bytes) };
    (n == size_of::<T>()).then_some(cmd)
}

/// Copy from a virtio scatter-gather list into `buf`, returning the number
/// of bytes copied.
unsafe fn iov_to_buf(mut iov: *const iovec, count: u32, offset: usize, buf: &mut [u8]) -> usize {
    let mut done = 0;
    let mut skip = offset;
    for _i in 0..count as usize {
        let v = unsafe { &*iov };
        if skip >= v.iov_len {
            skip -= v.iov_len;
        } else {
            let n = min(v.iov_len - skip, buf.len() - done);
            unsafe {
                ptr::copy_nonoverlapping(
                    (v.iov_base as *const u8).add(skip),
                    buf.as_mut_ptr().add(done),
                    n,
                );
            }
            done += n;
            skip = 0;
            if done == buf.len() {
                break;
            }
        }
        iov = unsafe { iov.add(1) };
    }
    done
}

/// Copy `buf` to a virtio scatter-gather list, returning the number of
/// bytes copied.
unsafe fn iov_from_buf(mut iov: *const iovec, count: u32, offset: usize, buf: &[u8]) -> u32 {
    let mut done = 0;
    let mut skip = offset;
    for _i in 0..count as usize {
        let v = unsafe { &*iov };
        if skip >= v.iov_len {
            skip -= v.iov_len;
        } else {
            let n = min(v.iov_len - skip, buf.len() - done);
            unsafe {
                ptr::copy_nonoverlapping(
                    buf.as_ptr().add(done),
                    (v.iov_base as *mut u8).add(skip),
                    n,
                );
            }
            done += n;
            skip = 0;
            if done == buf.len() {
                break;
            }
        }
        iov = unsafe { iov.add(1) };
    }
    done as u32
}

unsafe fn slice_from_ptr<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
    unsafe { std::slice::from_raw_parts(ptr, len) }
}

unsafe fn slice_from_ptr_mut<'a>(ptr: *mut u8, len: usize) -> &'a mut [u8] {
    unsafe { std::slice::from_raw_parts_mut(ptr, len) }
}
