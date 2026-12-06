// SPDX-License-Identifier: GPL-2.0-or-later

//! A Rust implementation of the `virtio-gpu` device.
//!
//! This is still a skeleton: it implements the parts of the virtio-gpu
//! protocol needed for a guest to probe the display, i.e. feature
//! negotiation, the device configuration space and `GET_DISPLAY_INFO`.
//! Resource and command handling, and the display integration, are added
//! incrementally.

use std::{cmp::min, ffi::CStr, mem::size_of, ptr};

use bql::prelude::*;
use hwcore::prelude::*;
use qom::prelude::*;
use virtio::{
    bindings::{self as sys, iovec, VirtQueue, VirtQueueElement},
    prelude::*,
};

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
}

qom_isa!(VirtIOGPURust: VirtIODevice, DeviceState, Object);

unsafe impl ObjectType for VirtIOGPURust {
    type Class = <VirtIODevice as ObjectType>::Class;
    const TYPE_NAME: &'static CStr = TYPE_VIRTIO_GPU_RUST;
}

impl ObjectImpl for VirtIOGPURust {
    type ParentType = VirtIODevice;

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
}

impl VirtIOGPURust {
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

    /// Handle one control command.  Returns the number of bytes written to
    /// the guest's writable scatter-gather list.
    unsafe fn handle_control_cmd(&self, elem: *const VirtQueueElement) -> u32 {
        let elem = unsafe { &*elem };
        let mut cmd = gpu::virtio_gpu_ctrl_hdr::default();
        let cmd_bytes =
            unsafe { slice_from_ptr_mut(ptr::addr_of_mut!(cmd).cast::<u8>(), size_of_val(&cmd)) };
        let n = unsafe { iov_to_buf(elem.out_sg, elem.out_num, 0, cmd_bytes) };
        if n < size_of::<gpu::virtio_gpu_ctrl_hdr>() {
            return 0;
        }

        if cmd.type_ == gpu::VIRTIO_GPU_CMD_GET_DISPLAY_INFO {
            let mut resp = gpu::virtio_gpu_resp_display_info::default();
            resp.hdr = self.response_header(&cmd, gpu::VIRTIO_GPU_RESP_OK_DISPLAY_INFO);

            let scanouts = min(self.max_outputs, u32::from(gpu::VIRTIO_GPU_MAX_SCANOUTS));
            for i in 0..scanouts as usize {
                if i != 0 {
                    continue;
                }
                resp.pmodes[i].enabled = 1u32.to_le();
                resp.pmodes[i].r.width = self.xres.to_le();
                resp.pmodes[i].r.height = self.yres.to_le();
            }

            let resp_bytes =
                unsafe { slice_from_ptr(ptr::addr_of!(resp).cast::<u8>(), size_of_val(&resp)) };
            unsafe { iov_from_buf(elem.in_sg, elem.in_num, 0, resp_bytes) }
        } else {
            let resp = self.response_header(&cmd, gpu::VIRTIO_GPU_RESP_ERR_UNSPEC);
            let resp_bytes =
                unsafe { slice_from_ptr(ptr::addr_of!(resp).cast::<u8>(), size_of_val(&resp)) };
            unsafe { iov_from_buf(elem.in_sg, elem.in_num, 0, resp_bytes) }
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
