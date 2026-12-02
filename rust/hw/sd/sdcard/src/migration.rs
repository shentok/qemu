// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The `sd-card` migration stream.
//!
//! The card and its power-up timer migrate as a [`Migratable<CardRt>`],
//! which goes through [`SdMigration`], laid out for the stream of the C
//! device.  Its description, named `sd-card` like the one of the device,
//! carries all fields and subsections of the stream.
//!
//! [`Migratable<CardRt>`]: migration::Migratable

use bql::prelude::*;
use migration::{
    bindings::VMStateField, prelude::*, InvalidError, ToMigrationState, ToMigrationStateShared,
};
use sdcard_core::{migrate::Legacy, Card};
use util::timer::Timer;

use crate::device::SdmmcCommon;

/// The runtime state that migrates: the card and its power-up timer.
pub(crate) struct CardRt {
    pub(crate) card: BqlRefCell<Card>,
    pub(crate) ocr_power_timer: Timer,
}

/// The migrated form of [`CardRt`].
#[repr(C)]
#[derive(Default)]
pub(crate) struct SdMigration {
    sd: Legacy,
    ocr_power_timer: i64,

    // Not migrated: which subsections are sent.
    ocr_needed: bool,
    emmc_needed: bool,
    rpmb_needed: bool,
    data_size_needed: bool,
    data_cmd_needed: bool,
}

impl SdMigration {
    fn ocr_needed(&self) -> bool {
        self.ocr_needed
    }

    fn emmc_needed(&self) -> bool {
        self.emmc_needed
    }

    fn rpmb_needed(&self) -> bool {
        self.rpmb_needed
    }

    fn data_size_needed(&self) -> bool {
        self.data_size_needed
    }

    fn data_cmd_needed(&self) -> bool {
        self.data_cmd_needed
    }
}

impl ToMigrationState for CardRt {
    type Migrated = SdMigration;

    fn snapshot_migration_state(&self, target: &mut SdMigration) -> Result<(), InvalidError> {
        let card = self.card.borrow();
        target.sd.save(&card);
        self.ocr_power_timer
            .snapshot_migration_state(&mut target.ocr_power_timer)?;
        target.ocr_needed = !card.powered_up();
        target.emmc_needed = card.is_emmc();
        target.rpmb_needed = card.config().rpmb_part_size > 0;
        target.data_size_needed = Legacy::data_size_needed(&card);
        target.data_cmd_needed = Legacy::data_cmd_needed(&card);
        Ok(())
    }

    fn restore_migrated_state_mut(
        &mut self,
        source: SdMigration,
        version_id: u8,
    ) -> Result<(), InvalidError> {
        self.restore_migrated_state(source, version_id)
    }

    /// What the stream lacks keeps the current values.
    fn prepare_restore(&self, target: &mut SdMigration) -> Result<(), InvalidError> {
        target.sd.pre_load(&self.card.borrow());
        self.ocr_power_timer
            .snapshot_migration_state(&mut target.ocr_power_timer)
    }
}

impl ToMigrationStateShared for CardRt {
    fn restore_migrated_state(
        &self,
        source: SdMigration,
        version_id: u8,
    ) -> Result<(), InvalidError> {
        source.sd.load(&mut self.card.borrow_mut()).map_err(|e| {
            eprintln!("sd-card: invalid migration data: {e}");
            InvalidError
        })?;
        self.ocr_power_timer
            .restore_migrated_state(source.ocr_power_timer, version_id)
    }
}

/// `$field` under the name it has in the C device.
macro_rules! named {
    ($name:literal, $field:expr) => {
        VMStateField {
            name: concat!($name, "\0").as_ptr().cast(),
            ..$field
        }
    };
}

/// A field of the [`Legacy`] shadow, under its C name.
macro_rules! sd {
    ($name:literal, $field:ident) => {
        named!($name, vmstate_of!(SdMigration, sd.$field))
    };
}

const VMSTATE_SD_OCR: VMStateDescription<SdMigration> =
    VMStateDescriptionBuilder::<SdMigration>::new()
        .name(c"sd-card/ocr-state")
        .version_id(1)
        .minimum_version_id(1)
        .needed(&SdMigration::ocr_needed)
        .fields(vmstate_fields! {
            sd!("ocr", ocr),
            vmstate_of!(SdMigration, ocr_power_timer),
        })
        .build();

const VMSTATE_SD_EXT_CSD: VMStateDescription<SdMigration> =
    VMStateDescriptionBuilder::<SdMigration>::new()
        .name(c"sd-card/ext_csd_modes-state")
        .version_id(1)
        .minimum_version_id(1)
        .needed(&SdMigration::emmc_needed)
        .fields(vmstate_fields! {
            sd!("ext_csd_rw", ext_csd_rw),
        })
        .build();

const VMSTATE_SD_RPMB: VMStateDescription<SdMigration> =
    VMStateDescriptionBuilder::<SdMigration>::new()
        .name(c"sd-card/rpmb-state")
        .version_id(1)
        .minimum_version_id(1)
        .needed(&SdMigration::rpmb_needed)
        .fields(vmstate_fields! {
            sd!("rpmb.result.key_mac", rpmb_result_key_mac),
            sd!("rpmb.result.data", rpmb_result_data),
            sd!("rpmb.result.nonce", rpmb_result_nonce),
            sd!("rpmb.result.write_counter", rpmb_result_write_counter),
            sd!("rpmb.result.address", rpmb_result_address),
            sd!("rpmb.result.block_count", rpmb_result_block_count),
            sd!("rpmb.result.result", rpmb_result_result),
            sd!("rpmb.result.req_resp", rpmb_result_req_resp),
            sd!("rpmb.write_counter", rpmb_write_counter),
            sd!("rpmb.key", rpmb_key),
            sd!("rpmb.key_set", rpmb_key_set),
        })
        .build();

const VMSTATE_SD_DATA_SIZE: VMStateDescription<SdMigration> =
    VMStateDescriptionBuilder::<SdMigration>::new()
        .name(c"sd-card/data-size")
        .version_id(1)
        .minimum_version_id(1)
        .needed(&SdMigration::data_size_needed)
        .fields(vmstate_fields! {
            sd!("data_size", data_size),
        })
        .build();

const VMSTATE_SD_DATA_CMD: VMStateDescription<SdMigration> =
    VMStateDescriptionBuilder::<SdMigration>::new()
        .name(c"sd-card/data-cmd")
        .version_id(1)
        .minimum_version_id(1)
        .needed(&SdMigration::data_cmd_needed)
        .fields(vmstate_fields! {
            sd!("data_cmd", data_cmd),
        })
        .build();

/// The fields and subsections of the stream.  Subsections must carry the
/// name of the description they belong to, hence `sd-card` once more.
const VMSTATE_SD_CARD: VMStateDescription<SdMigration> =
    VMStateDescriptionBuilder::<SdMigration>::new()
        .name(c"sd-card")
        .version_id(2)
        .minimum_version_id(2)
        .fields(vmstate_fields! {
            vmstate_unused!(4),
            sd!("state", state),
            sd!("cid", cid),
            sd!("csd", csd),
            sd!("rca", rca),
            sd!("card_status", card_status),
            named!("sd_status", vmstate_buffer!(SdMigration, sd.sd_status)),
            sd!("vhs", vhs),
            named!(
                "wp_group_bmap",
                vmstate_bitmap!(SdMigration, sd.wp_group_bmap, sd.wp_group_bits)
            ),
            sd!("blk_len", blk_len),
            sd!("multi_blk_cnt", multi_blk_cnt),
            sd!("erase_start", erase_start),
            sd!("erase_end", erase_end),
            sd!("pwd", pwd),
            sd!("pwd_len", pwd_len),
            sd!("function_group", function_group),
            sd!("current_cmd", current_cmd),
            sd!("expecting_acmd", expecting_acmd),
            sd!("blk_written", blk_written),
            sd!("data_start", data_start),
            sd!("data_offset", data_offset),
            sd!("data", data),
            vmstate_unused!(512, version_id = 1),
            vmstate_unused!(1),
        })
        .subsections(vmstate_subsections! {
            VMSTATE_SD_OCR,
            VMSTATE_SD_EXT_CSD,
            VMSTATE_SD_RPMB,
            VMSTATE_SD_DATA_SIZE,
            VMSTATE_SD_DATA_CMD,
        })
        .build();

impl_vmstate_struct!(SdMigration, VMSTATE_SD_CARD);

pub(crate) const VMSTATE_SD: VMStateDescription<SdmmcCommon> =
    VMStateDescriptionBuilder::<SdmmcCommon>::new()
        .name(c"sd-card")
        .version_id(2)
        .minimum_version_id(2)
        .fields(vmstate_fields! {
            vmstate_of!(SdmmcCommon, state),
        })
        .build();
