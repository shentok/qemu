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

use std::{cmp::min, collections::HashMap, ffi::CStr, mem::size_of, ptr};

use bql::prelude::*;
use common::prelude::*;
use hwcore::prelude::*;
use qom::prelude::*;
use virtio::{
    bindings::{self as sys, iovec, VirtQueue, VirtQueueElement},
    prelude::*,
};
use virtio_gpu::{mapping, sys as vgpu};

use crate::bindings as gpu;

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

/// A 2D resource.
///
/// The mapping arrays are allocated by GLib and owned by this structure;
/// dropping it unmaps the guest memory.
struct Resource {
    width: u32,
    height: u32,
    _format: u32,
    dma_as: *mut vgpu::AddressSpace,
    iov: *mut vgpu::iovec,
    iov_cnt: u32,
    addrs: *mut u64,
}

impl Resource {
    fn new(width: u32, height: u32, format: u32) -> Self {
        Self {
            width,
            height,
            _format: format,
            dma_as: ptr::null_mut(),
            iov: ptr::null_mut(),
            iov_cnt: 0,
            addrs: ptr::null_mut(),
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
    }

    fn realize(&self) -> util::Result<()> {
        if self.max_outputs > MAX_SCANOUTS {
            return Err(util::Error::msg("invalid max_outputs > 16"));
        }

        let config = gpu::virtio_gpu_config {
            num_scanouts: self.max_outputs.to_le(),
            ..Default::default()
        };
        self.config.set(config);

        self.virtio_init(DEVICE_ID, size_of::<gpu::virtio_gpu_config>());
        self.virtio_add_queue(CONTROL_QUEUE_SIZE, Some(handle_control));
        self.virtio_add_queue(CURSOR_QUEUE_SIZE, Some(handle_cursor));
        Ok(())
    }

    fn unrealize(&self) {
        self.resources.borrow_mut().clear();
        self.virtio_del_queue(0);
        self.virtio_del_queue(1);
        self.virtio_cleanup();
    }

    fn reset(&self) {
        self.resources.borrow_mut().clear();
        self.scanouts.borrow_mut().fill(Scanout::default());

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

    /// Clear all scanouts that refer to `resource_id`.
    fn disable_scanouts(&self, resource_id: u32) {
        for scanout in self.scanouts.borrow_mut().iter_mut() {
            if scanout.resource_id == resource_id {
                *scanout = Scanout::default();
            }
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

                let scanouts = self.scanouts.borrow();
                let n = min(self.max_outputs, gpu::VIRTIO_GPU_MAX_SCANOUTS);
                for i in 0..n as usize {
                    let p = &mut resp.pmodes[i];
                    if i == 0 && scanouts[0].resource_id == 0 {
                        p.enabled = 1u32.to_le();
                        p.r.width = self.xres.to_le();
                        p.r.height = self.yres.to_le();
                    } else if scanouts[i].resource_id != 0 {
                        p.enabled = 1u32.to_le();
                        p.r.x = scanouts[i].x.to_le();
                        p.r.y = scanouts[i].y.to_le();
                        p.r.width = scanouts[i].width.to_le();
                        p.r.height = scanouts[i].height.to_le();
                    }
                }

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
                let mut info = gpu::qemu_edid_info {
                    prefx: if cmd.scanout == 0 { self.xres } else { 0 },
                    prefy: if cmd.scanout == 0 { self.yres } else { 0 },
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
                resources.insert(
                    cmd.resource_id,
                    Resource::new(cmd.width, cmd.height, cmd.format),
                );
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

                if self
                    .resources
                    .borrow_mut()
                    .remove(&cmd.resource_id)
                    .is_none()
                {
                    return unsafe {
                        self.respond_nodata(
                            elem,
                            &hdr,
                            gpu::VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
                        )
                    };
                }
                self.disable_scanouts(cmd.resource_id);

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
                if res.iov.is_null() || !rect_fits(&cmd.r, res.width, res.height) {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }
                drop(resources);

                // Copying the pixels needs a host image; this is done together
                // with the display integration.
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
                    self.scanouts.borrow_mut()[cmd.scanout_id as usize] = Scanout::default();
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
                let (width, height) = (res.width, res.height);
                drop(resources);

                if cmd.r.width < MIN_SCANOUT_SIZE
                    || cmd.r.height < MIN_SCANOUT_SIZE
                    || !rect_fits(&cmd.r, width, height)
                {
                    return unsafe {
                        self.respond_nodata(elem, &hdr, gpu::VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
                    };
                }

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
        }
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
