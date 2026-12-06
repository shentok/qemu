// SPDX-License-Identifier: GPL-2.0-or-later

//! Bindings to create virtio devices and access virtio functionality from
//! Rust.
//!
//! A Rust virtio device subclasses [`VirtIODevice`] and implements
//! [`VirtioDeviceImpl`].  Note that `realize` lives in
//! `VirtioDeviceClass`, not in `DeviceClass`: the latter is filled in by
//! the virtio core and must not be overridden.

use std::{ffi::CStr, ptr::NonNull};

use common::Opaque;
use hwcore::prelude::*;
use qom::prelude::*;

use crate::bindings::{self, VirtQueue, VirtioDeviceClass};

/// A safe wrapper around [`bindings::VirtIODevice`].
#[repr(transparent)]
#[derive(Debug, common::Wrapper)]
pub struct VirtIODevice(Opaque<bindings::VirtIODevice>);

unsafe impl Send for VirtIODevice {}
unsafe impl Sync for VirtIODevice {}

unsafe impl ObjectType for VirtIODevice {
    type Class = VirtioDeviceClass;
    const TYPE_NAME: &'static CStr =
        unsafe { CStr::from_bytes_with_nul_unchecked(bindings::TYPE_VIRTIO_DEVICE) };
}

qom_isa!(VirtIODevice: DeviceState, Object);

/// Trait for virtual methods of [`VirtIODevice`] and its subclasses.
pub trait VirtioDeviceImpl: DeviceImpl + IsA<VirtIODevice> {
    /// Realize the device.  This is called from `virtio_device_realize` after
    /// the virtio core has initialized the parent object, and is where
    /// [`VirtIODeviceMethods::virtio_init`] and queues are set up.
    const REALIZE: Option<fn(&Self) -> util::Result<()>> = None;

    /// Return the features understood by the device, masked with
    /// `requested_features`.
    const GET_FEATURES: Option<fn(&Self, requested_features: u64) -> u64> = None;
}

unsafe extern "C" fn rust_virtio_realize_fn<T: VirtioDeviceImpl>(
    dev: *mut hwcore::bindings::DeviceState,
    errp: *mut *mut util::bindings::Error,
) {
    let state = NonNull::new(dev).unwrap().cast::<T>();
    let result = <T as VirtioDeviceImpl>::REALIZE.unwrap()(unsafe { state.as_ref() });
    unsafe {
        util::Error::ok_or_propagate(result, errp);
    }
}

unsafe extern "C" fn rust_virtio_get_features_fn<T: VirtioDeviceImpl>(
    vdev: *mut bindings::VirtIODevice,
    requested_features: u64,
    _errp: *mut *mut util::bindings::Error,
) -> u64 {
    let state = NonNull::new(vdev).unwrap().cast::<T>();
    <T as VirtioDeviceImpl>::GET_FEATURES.unwrap()(unsafe { state.as_ref() }, requested_features)
}

pub trait VirtioDeviceClassExt {
    fn class_init<T: VirtioDeviceImpl>(&mut self);
}

impl VirtioDeviceClassExt for VirtioDeviceClass {
    /// Fill in the virtual methods of `VirtioDeviceClass` based on the
    /// definitions in the [`VirtioDeviceImpl`] trait.
    fn class_init<T: VirtioDeviceImpl>(&mut self) {
        if <T as VirtioDeviceImpl>::REALIZE.is_some() {
            self.realize = Some(rust_virtio_realize_fn::<T>);
        }
        if <T as VirtioDeviceImpl>::GET_FEATURES.is_some() {
            self.get_features = Some(rust_virtio_get_features_fn::<T>);
        }
        self.parent.class_init::<T>();
    }
}

/// Trait for methods of [`VirtIODevice`] and its subclasses.
pub trait VirtioDeviceMethods: ObjectDeref
where
    Self::Target: IsA<VirtIODevice>,
{
    /// Initialize a virtio device.  Must be called from
    /// [`VirtioDeviceImpl::REALIZE`].
    fn virtio_init(&self, device_id: u16, config_size: usize) {
        assert!(bql::is_locked());
        unsafe {
            bindings::virtio_init(self.upcast().as_mut_ptr(), device_id, config_size);
        }
    }

    /// Add a virtqueue to the device and return it.
    fn virtio_add_queue(
        &self,
        queue_size: i32,
        handle_output: bindings::VirtIOHandleOutput,
    ) -> *mut VirtQueue {
        assert!(bql::is_locked());
        unsafe { bindings::virtio_add_queue(self.upcast().as_mut_ptr(), queue_size, handle_output) }
    }

    /// Report a device error to the guest.
    fn virtio_error(&self, msg: &CStr) {
        unsafe {
            bindings::virtio_error(self.upcast().as_mut_ptr(), c"%s".as_ptr(), msg.as_ptr());
        }
    }

    /// Pop a buffer from a virtqueue, waiting for the guest to provide one.
    fn virtqueue_pop(&self, vq: *mut VirtQueue, sz: usize) -> *mut bindings::VirtQueueElement {
        assert!(bql::is_locked());
        unsafe { bindings::virtqueue_pop(vq, sz).cast::<bindings::VirtQueueElement>() }
    }

    /// Push a buffer back to the guest.
    fn virtqueue_push(
        &self,
        vq: *mut VirtQueue,
        elem: *const bindings::VirtQueueElement,
        len: u32,
    ) {
        assert!(bql::is_locked());
        unsafe { bindings::virtqueue_push(vq, elem, len) }
    }

    /// Flush published buffers to the guest.
    fn virtqueue_flush(&self, vq: *mut VirtQueue, count: u32) {
        assert!(bql::is_locked());
        unsafe { bindings::virtqueue_flush(vq, count) }
    }

    /// Notify the guest that buffers are available.
    fn virtio_notify(&self, vq: *mut VirtQueue) {
        assert!(bql::is_locked());
        unsafe { bindings::virtio_notify(self.upcast().as_mut_ptr(), vq) }
    }
}

impl<R: ObjectDeref> VirtioDeviceMethods for R where R::Target: IsA<VirtIODevice> {}
