// SPDX-License-Identifier: GPL-2.0-or-later

//! Phase 0 spike: a minimal Rust virtio device.
//!
//! The device does nothing useful.  It exists to validate that a Rust QOM
//! type can subclass `VirtIODevice`, override `VirtioDeviceClass` virtual
//! methods, register a virtqueue and be instantiated by QEMU.

mod device;

pub use device::*;
