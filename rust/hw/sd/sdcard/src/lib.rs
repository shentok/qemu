// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! SD card, SPI SD card and eMMC device models.
//!
//! The card logic lives in the QEMU-independent `sdcard-core` crate; this
//! crate provides the QOM types (`sdmmc-common`, `sd-card`, `sd-card-spi`,
//! `emmc`), the `SDCardClass` hooks used by `hw/sd/core.c`, the block
//! backend and the `sd-card` migration stream.
//!
//! Unsafe code is confined to [`sys`] (safe wrappers of the C APIs) and
//! [`qom`] (QOM registration and the C interface); [`device`] is safe code.

mod bindings;
mod device;
mod migration;
mod qom;
mod sys;

::trace::include_trace!("hw_sd");

pub const TYPE_SDMMC_COMMON: &::std::ffi::CStr = c"sdmmc-common";
pub const TYPE_SD_CARD: &::std::ffi::CStr = c"sd-card";
pub const TYPE_SD_CARD_SPI: &::std::ffi::CStr = c"sd-card-spi";
pub const TYPE_EMMC: &::std::ffi::CStr = c"emmc";
pub const TYPE_SD_BUS: &::std::ffi::CStr = c"sd-bus";
