// SPDX-License-Identifier: GPL-2.0-or-later

use std::{ffi::CStr, mem::size_of};

use hwcore::prelude::*;
use qom::prelude::*;
use virtio::{
    bindings::{self, VirtQueue},
    prelude::*,
};

pub const TYPE_VIRTIO_RUST_SPIKE: &CStr = c"virtio-rust-spike";

/// Device ID advertised to the guest.  This is `VIRTIO_ID_GPU`, which the
/// spike borrows because `virtio_init` requires a device ID with a name.
const DEVICE_ID: u16 = 16;

/// Number of descriptors in the single supported virtqueue.
const QUEUE_SIZE: i32 = 4;

#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct VirtioSpike {
    parent_obj: ParentField<VirtIODevice>,
}

qom_isa!(VirtioSpike: VirtIODevice, DeviceState, Object);

unsafe impl ObjectType for VirtioSpike {
    type Class = <VirtIODevice as ObjectType>::Class;
    const TYPE_NAME: &'static CStr = TYPE_VIRTIO_RUST_SPIKE;
}

impl ObjectImpl for VirtioSpike {
    type ParentType = VirtIODevice;

    const CLASS_INIT: fn(&mut Self::Class) =
        <VirtIODevice as ObjectType>::Class::class_init::<Self>;
}

impl DeviceImpl for VirtioSpike {}

impl ResettablePhasesImpl for VirtioSpike {}

impl VirtioDeviceImpl for VirtioSpike {
    const REALIZE: Option<fn(&Self) -> util::Result<()>> = Some(Self::realize);
    const GET_FEATURES: Option<fn(&Self, u64) -> u64> = Some(Self::get_features);
}

impl VirtioSpike {
    fn realize(&self) -> util::Result<()> {
        self.virtio_init(DEVICE_ID, 0);
        self.virtio_add_queue(QUEUE_SIZE, Some(handle_output));
        Ok(())
    }

    fn get_features(&self, requested_features: u64) -> u64 {
        // VIRTIO_F_VERSION_1, to prove that feature negotiation reaches us.
        requested_features & (1 << 32)
    }
}

/// Empty the queue: pop every buffer the guest made available and complete
/// it immediately.  This validates the queue API end to end once a driver
/// talks to the device.
unsafe extern "C" fn handle_output(_vdev: *mut bindings::VirtIODevice, vq: *mut VirtQueue) {
    loop {
        let elem = unsafe { bindings::virtqueue_pop(vq, size_of::<bindings::VirtQueueElement>()) }
            .cast::<bindings::VirtQueueElement>();
        if elem.is_null() {
            break;
        }
        unsafe {
            bindings::virtqueue_push(vq, elem, 0);
        }
    }
}
