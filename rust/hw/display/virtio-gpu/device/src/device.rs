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
    ffi::{c_void, CStr},
    mem::size_of,
    ptr,
};

use bql::prelude::*;
use common::prelude::*;
use hwcore::prelude::*;
use qom::prelude::*;
use virtio::{
    bindings::{self as sys, iovec, VirtQueue, VirtQueueElement},
    prelude::*,
};
use virtio_gpu::{mapping, sys as vgpu};

use crate::{bindings as gpu, ui};

/// QOM type name of the Rust device.
///
/// It intentionally differs from the C device's `virtio-gpu-device` so that
/// both implementations can coexist while the port is in progress.
pub const TYPE_VIRTIO_GPU_RUST: &CStr = c"virtio-gpu-rust-device";

/// `VIRTIO_ID_GPU`.
const DEVICE_ID: u16 = 16;

const CONTROL_QUEUE_SIZE: i32 = 64;
const CURSOR_QUEUE_SIZE: i32 = 16;

const MAX_SCANOUTS: u32 = 16;

/// `VIRTIO_GPU_F_EDID`.
const FEATURE_EDID: u64 = 1 << 1;

/// `VIRTIO_GPU_FLAG_FENCE`.
const FLAG_FENCE: u32 = 1 << 0;

/// Minimum scanout rectangle size accepted by the C implementation.
const MIN_SCANOUT_SIZE: u32 = 16;

/// All supported virtio-gpu 2D formats are 32 bits per pixel.
const BYTES_PER_PIXEL: usize = 4;

/// A 2D resource.
///
/// The mapping arrays are allocated by GLib and owned by this structure;
/// dropping it unmaps the guest memory.  `data` holds the host-side pixels
/// and is referenced by any display surface that shows this resource.
struct Resource {
    width: u32,
    height: u32,
    pixman_format: u32,
    data: Vec<u8>,
    dma_as: *mut vgpu::AddressSpace,
    iov: *mut vgpu::iovec,
    iov_cnt: u32,
    addrs: *mut u64,
}

impl Resource {
    fn new(width: u32, height: u32, format: u32) -> Option<Self> {
        let size = (width as usize)
            .checked_mul(height as usize)?
            .checked_mul(BYTES_PER_PIXEL)?;
        let mut data = Vec::new();
        data.try_reserve_exact(size).ok()?;
        data.resize(size, 0);

        Some(Self {
            width,
            height,
            pixman_format: pixman_format(format),
            data,
            dma_as: ptr::null_mut(),
            iov: ptr::null_mut(),
            iov_cnt: 0,
            addrs: ptr::null_mut(),
        })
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
    }
}

impl Drop for Resource {
    fn drop(&mut self) {
        self.detach();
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

    config: BqlCell<gpu::virtio_gpu_config>,
    resources: BqlRefCell<HashMap<u32, Resource>>,
    scanouts: BqlRefCell<[Scanout; MAX_SCANOUTS as usize]>,
    consoles: BqlCell<[*mut ui::QemuConsole; MAX_SCANOUTS as usize]>,
    req_state: BqlRefCell<[ReqState; MAX_SCANOUTS as usize]>,
    enabled_outputs: BqlCell<u32>,
}

static GRAPHIC_OPS: ui::GraphicHwOps = ui::GraphicHwOps {
    get_flags: None,
    invalidate: None,
    gfx_update: Some(gfx_update),
    text_update: None,
    ui_info: Some(ui_info),
    gl_block: None,
};

unsafe extern "C" fn gfx_update(_opaque: *mut c_void) -> bool {
    true
}

unsafe extern "C" fn ui_info(opaque: *mut c_void, head: u32, info: *mut ui::QemuUIInfo) {
    let dev = unsafe { &*(opaque as *const VirtIOGPURust) };
    let info = unsafe { &*info };
    dev.handle_ui_info(head, info);
}

qom_isa!(VirtIOGPURust: VirtIODevice, DeviceState, Object);

unsafe impl ObjectType for VirtIOGPURust {
    type Class = <VirtIODevice as ObjectType>::Class;
    const TYPE_NAME: &'static CStr = TYPE_VIRTIO_GPU_RUST;
}

impl ObjectImpl for VirtIOGPURust {
    type ParentType = VirtIODevice;

    const INSTANCE_INIT: Option<unsafe fn(ParentInit<Self>)> = Some(Self::init);
    const CLASS_INIT: fn(&mut Self::Class) =
        <VirtIODevice as ObjectType>::Class::class_init::<Self>;
}

impl DeviceImpl for VirtIOGPURust {}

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
    }

    fn realize(&self) -> util::Result<()> {
        if self.max_outputs > MAX_SCANOUTS {
            return Err(util::Error::msg("invalid max_outputs > 16"));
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
        self.config.set(config);

        self.virtio_init(DEVICE_ID, size_of::<gpu::virtio_gpu_config>());
        self.virtio_add_queue(CONTROL_QUEUE_SIZE, Some(handle_control));
        self.virtio_add_queue(CURSOR_QUEUE_SIZE, Some(handle_cursor));

        let dev = self.upcast::<DeviceState>().as_mut_ptr().cast::<c_void>();
        let opaque = self as *const Self as *mut c_void;
        let mut consoles = self.consoles.get();
        for (i, con) in consoles
            .iter_mut()
            .enumerate()
            .take(self.max_outputs as usize)
        {
            *con = unsafe { ui::create_console(dev, i as u32, &GRAPHIC_OPS, opaque) };
        }
        self.consoles.set(consoles);

        Ok(())
    }

    fn unrealize(&self) {
        self.disable_all_scanouts();

        let mut consoles = self.consoles.get();
        for con in consoles.iter_mut().take(self.max_outputs as usize) {
            if !con.is_null() {
                unsafe { ui::close_console(*con) };
                *con = ptr::null_mut();
            }
        }
        self.consoles.set(consoles);

        self.resources.borrow_mut().clear();
        self.virtio_del_queue(0);
        self.virtio_del_queue(1);
        self.virtio_cleanup();
    }

    fn reset(&self) {
        self.disable_all_scanouts();
        self.resources.borrow_mut().clear();

        let mut config = self.config.get();
        config.events_read = 0;
        self.config.set(config);
    }

    fn get_features(&self, features: u64) -> u64 {
        if self.edid {
            features | FEATURE_EDID
        } else {
            features
        }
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
                if !is_supported_format(cmd.format)
                    || u64::from(cmd.width) * u64::from(cmd.height) * 4 > u64::from(u32::MAX)
                {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                let Some(res) = Resource::new(cmd.width, cmd.height, cmd.format) else {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY)
                    };
                };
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
                self.resources.borrow_mut().remove(&cmd.resource_id);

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
                if res.iov.is_null() || !rect_fits(&cmd.r, res.width, res.height) {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }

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
                                res.data.as_mut_ptr().add(dst).cast(),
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
                            res.data.as_mut_ptr().add(dst).cast(),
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
                if !rect_fits(&cmd.r, res.width, res.height) {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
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
                let offset = cmd.r.y as usize * stride + cmd.r.x as usize * BYTES_PER_PIXEL;
                let data = unsafe { res.data.as_ptr().add(offset) as *mut u8 };
                let surface = unsafe {
                    ui::create_surface(
                        cmd.r.width as i32,
                        cmd.r.height as i32,
                        res.pixman_format,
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
                drop(resources);

                self.scanouts.borrow_mut()[cmd.scanout_id as usize] = Scanout {
                    resource_id: cmd.resource_id,
                    x: cmd.r.x,
                    y: cmd.r.y,
                    width: cmd.r.width,
                    height: cmd.r.height,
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

/// Return whether `r` lies completely inside a `width` x `height` resource.
fn rect_fits(r: &gpu::virtio_gpu_rect, width: u32, height: u32) -> bool {
    u64::from(r.x) + u64::from(r.width) <= u64::from(width)
        && u64::from(r.y) + u64::from(r.height) <= u64::from(height)
        && r.width <= width
        && r.height <= height
}

unsafe extern "C" fn handle_control(vdev: *mut sys::VirtIODevice, vq: *mut VirtQueue) {
    loop {
        let elem = unsafe { sys::virtqueue_pop(vq, size_of::<VirtQueueElement>()) }
            .cast::<VirtQueueElement>();
        if elem.is_null() {
            break;
        }

        let dev = unsafe { &*vdev.cast::<VirtIOGPURust>() };
        let len = unsafe { dev.handle_control_cmd(elem) };

        unsafe {
            sys::virtqueue_push(vq, elem, len);
            sys::virtio_notify(vdev, vq);
            g_free(elem.cast());
        }
    }
}

unsafe extern "C" fn handle_cursor(vdev: *mut sys::VirtIODevice, vq: *mut VirtQueue) {
    loop {
        let elem = unsafe { sys::virtqueue_pop(vq, size_of::<VirtQueueElement>()) }
            .cast::<VirtQueueElement>();
        if elem.is_null() {
            break;
        }

        unsafe {
            sys::virtqueue_push(vq, elem, 0);
            sys::virtio_notify(vdev, vq);
            g_free(elem.cast());
        }
    }
}

unsafe extern "C" {
    /// Free a `VirtQueueElement` returned by `virtqueue_pop()`.
    fn g_free(ptr: *mut c_void);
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
