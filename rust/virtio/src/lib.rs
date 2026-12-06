// SPDX-License-Identifier: GPL-2.0-or-later

//! Bindings to create virtio devices from Rust.

pub use virtio_sys as bindings;

#[rustfmt::skip]
pub mod prelude;

mod device;
pub use device::*;
