// SPDX-License-Identifier: GPL-2.0-or-later
#![allow(
    dead_code,
    improper_ctypes_definitions,
    improper_ctypes,
    non_camel_case_types,
    non_snake_case,
    non_upper_case_globals,
    unnecessary_transmutes,
    unsafe_op_in_unsafe_fn,
    clippy::complexity,
    clippy::pedantic,
    clippy::restriction,
    clippy::style,
    clippy::missing_const_for_fn,
    clippy::ptr_offset_with_cast,
    clippy::useless_transmute,
    clippy::missing_safety_doc,
    clippy::too_many_arguments
)]

use common::Zeroable;
use hwcore_sys::{DeviceClass, DeviceRealize, DeviceState, DeviceUnrealize};
use migration_sys::{VMStateDescription, VMStateInfo};
use qom_sys::Object;
pub use system_sys::AddressSpace;
use system_sys::{hwaddr, MemoryListener, MemoryRegion, MemoryRegionSection};
use util_sys::{AioContext, Error, EventNotifier, QEMUBHFunc, QEMUFile, QEMUBH};

#[cfg(MESON)]
include!("bindings.inc.rs");

#[cfg(not(MESON))]
include!(concat!(env!("OUT_DIR"), "/bindings.inc.rs"));

// SAFETY: these are plain data types
unsafe impl Send for VirtioDeviceClass {}
unsafe impl Sync for VirtioDeviceClass {}

unsafe impl Zeroable for VirtioDeviceClass {}
