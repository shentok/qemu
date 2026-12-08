// SPDX-License-Identifier: GPL-2.0-or-later

//! Rust virtio-gpu device model.

mod bindings;
mod device;
mod udmabuf;
mod ui;

#[cfg(VIRGL)]
mod virgl;

pub use device::*;
