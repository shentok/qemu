// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The SD card device model.  The C interfaces are wrapped in [`crate::sys`]
//! and [`crate::qom`]; this module is safe code only.

#![deny(unsafe_code)]

use std::{
    ffi::{c_int, CStr},
    fmt::{self, Write as _},
};

use block::{
    bindings::{BLK_PERM_ALL, BLK_PERM_CONSISTENT_READ, BLK_PERM_WRITE},
    BlockBackendRef,
};
use hwcore::{prelude::*, PropString};
use migration::{prelude::*, Migratable};
use qom::prelude::*;
use sdcard_core::{
    regs::{rpmb, HWBLOCK_SHIFT, SDSC_MAX_CAPACITY},
    Card, Config, Host, Kind, Log as CardLog, Trace,
};
use util::{
    cutils::size_to_str,
    ensure, guest_random,
    log::{Log, LogGuard},
    timer::CLOCK_VIRTUAL,
    Error, Result,
};

use crate::{
    migration::{CardRt, VMSTATE_SD},
    sys::{Hmac, SdBus},
};

// --------------------------------------------------------------------------
// Instance
// --------------------------------------------------------------------------

#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct SdmmcCommon {
    parent_obj: ParentField<DeviceState>,

    #[property(rename = "drive")]
    pub(crate) blk: BlockBackendRef,

    pub(crate) state: Migratable<CardRt>,
}

qom_isa!(SdmmcCommon: DeviceState, Object);

impl DeviceImpl for SdmmcCommon {
    const VMSTATE: Option<VMStateDescription<Self>> = Some(VMSTATE_SD);
    const BUS_TYPE: Option<&'static CStr> = Some(crate::TYPE_SD_BUS);
    const CATEGORIES: &'static [DeviceCategory] = &[DeviceCategory::DEVICE_CATEGORY_STORAGE];
}

impl ResettablePhasesImpl for SdmmcCommon {
    const HOLD: Option<fn(&Self, ResetType)> = Some(Self::reset_hold);
}

/// Configuration taken from the properties of the concrete card types.
struct Params<'a> {
    kind: Kind,
    spec_version: u8,
    boot_part_size: u64,
    rpmb_part_size: u64,
    boot_config: u8,
    auth_key: Option<&'a CStr>,
}

impl SdmmcCommon {
    /// The card before realize.
    pub(crate) fn default_card() -> Card {
        Card::new(Config {
            kind: Kind::Sd,
            spec_version: 3,
            boot_part_size: 0,
            rpmb_part_size: 0,
            boot_config: 0,
        })
    }

    /// Timer callback.
    pub(crate) fn ocr_power_timer_cb(&self) {
        self.with_card(|card, h| card.power_timer_expired(h));
    }

    /// Run `f` on the card with the QEMU host environment.
    #[inline]
    pub(crate) fn with_card<R>(&self, f: impl FnOnce(&mut Card, &mut QemuHost<'_>) -> R) -> R {
        let mut card = self.state.card.borrow_mut();
        let mut h = QemuHost { sd: self };
        f(&mut card, &mut h)
    }

    fn reset_hold(&self, _type: ResetType) {
        self.with_card(|card, h| card.reset(h));
    }

    pub(crate) fn inserted(&self) -> bool {
        self.blk.is_inserted()
    }

    /// `realize` shared by all card types.
    fn realize_common(&self, p: &Params<'_>) -> Result<()> {
        let kind = p.kind;
        let spec_version = p.spec_version;
        ensure!(
            (2..=3).contains(&spec_version),
            "Invalid SD card Spec version: {}",
            spec_version
        );
        let dev_type = if kind == Kind::Emmc {
            "eMMC"
        } else {
            "SD card"
        };
        let parts = p.boot_part_size * 2 + p.rpmb_part_size;

        if self.blk.is_attached() {
            if !self.blk.supports_write_perm() {
                return Err(Error::msg("Cannot use read-only drive as SD card"));
            }
            if let Some(blk_size) = self.blk.length() {
                let size = blk_size - parts as i64;
                let size_err = |aligned: i64, rule: &str| {
                    Error::format(format_args!(
                        "Invalid {dev_type} size: {}\n{dev_type} size has to be {rule}, \
                         e.g. {}.\nYou can resize disk images with \
                         'qemu-img resize <imagefile> <new-size>'\n(note that this will lose \
                         data if you make the image smaller than it currently is).",
                        size_to_str(size as u64),
                        size_to_str(aligned as u64)
                    ))
                };
                if size > SDSC_MAX_CAPACITY as i64 {
                    if kind == Kind::Emmc && size % 512 != 0 {
                        return Err(size_err(
                            ((size >> HWBLOCK_SHIFT) + 1) << HWBLOCK_SHIFT,
                            "multiples of 512",
                        ));
                    } else if kind != Kind::Emmc && size % (512 * 1024) != 0 {
                        return Err(size_err(((size >> 19) + 1) << 19, "multiples of 512K"));
                    }
                } else if size > 0 && !(size as u64).is_power_of_two() {
                    return Err(size_err(
                        (size as u64).next_power_of_two() as i64,
                        "a power of 2",
                    ));
                } else if size < 0 {
                    return Err(Error::msg("eMMC image smaller than boot partitions"));
                }
            }
        }
        ensure!(
            p.boot_part_size % (128 * 1024) == 0 && p.boot_part_size <= 255 * 128 * 1024,
            "Invalid boot partition size: {}\nThe boot partition size must be multiples \
             of 128K and not larger than 32640K.",
            size_to_str(p.boot_part_size)
        );
        ensure!(
            p.rpmb_part_size % (128 * 1024) == 0 && p.rpmb_part_size <= 128 * 128 * 1024,
            "Invalid RPMB partition size: {}\nThe RPMB partition size must be multiples \
             of 128K and not larger than 16384K.",
            size_to_str(p.rpmb_part_size)
        );

        let mut rpmb_key = None;
        if let Some(s) = p.auth_key.filter(|_| kind == Kind::Emmc) {
            let s = s.to_bytes();
            ensure!(
                s.len() == 64,
                "Authentication key must be 32 bytes long, encoded hexadecimally"
            );
            let mut key = [0u8; 32];
            for (i, pair) in s.chunks(2).enumerate() {
                let hex = std::str::from_utf8(pair).ok();
                key[i] = hex
                    .and_then(|h| u8::from_str_radix(h, 16).ok())
                    .ok_or_else(|| Error::msg("Authentication key contains invalid characters"))?;
            }
            rpmb_key = Some(key);
        }

        self.blk.set_perm(
            u64::from(BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE),
            u64::from(BLK_PERM_ALL),
        )?;
        self.watch_media();

        let mut card = Card::new(Config {
            kind,
            spec_version,
            boot_part_size: p.boot_part_size,
            rpmb_part_size: p.rpmb_part_size,
            boot_config: p.boot_config,
        });
        if let Some(key) = rpmb_key {
            card.set_rpmb_key(key);
        }
        *self.state.card.borrow_mut() = card;
        Ok(())
    }
}

impl SdmmcCommon {
    pub(crate) fn change_media(&self, _load: bool) {
        let inserted = self.inserted();
        let readonly = self.state.card.borrow().wp_switch();
        if inserted {
            crate::trace::trace_sdcard_inserted(readonly);
            self.with_card(|card, h| card.reset(h));
        } else {
            crate::trace::trace_sdcard_ejected();
        }
        // The card borrow is released: the controller may call back.
        let readonly = self.state.card.borrow().wp_switch();
        let bus = SdBus::of(self.upcast());
        bus.set_inserted(inserted);
        if inserted {
            bus.set_readonly(readonly);
        }
    }
}

// --------------------------------------------------------------------------
// Concrete types
// --------------------------------------------------------------------------

#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct SdCard {
    parent_obj: ParentField<SdmmcCommon>,

    #[property(default = 3)]
    pub(crate) spec_version: u8,
}

qom_isa!(SdCard: SdmmcCommon, DeviceState, Object);

impl DeviceImpl for SdCard {
    const REALIZE: Option<fn(&Self) -> Result<()>> = Some(Self::realize);
}

impl ResettablePhasesImpl for SdCard {}

impl SdCard {
    fn realize(&self) -> Result<()> {
        let sd = &*self.parent_obj;
        sd.realize_common(&Params {
            kind: sd.kind(),
            spec_version: self.spec_version,
            boot_part_size: 0,
            rpmb_part_size: 0,
            boot_config: 0,
            auth_key: None,
        })
    }
}

/// We do not model the chip select pin, so the board selects whether the
/// card is in SPI or SD mode.  The board also ensures that SSI transfers
/// only occur while the chip select is asserted.
#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct SdCardSpi {
    parent_obj: ParentField<SdCard>,
}

qom_isa!(SdCardSpi: SdCard, SdmmcCommon, DeviceState, Object);

impl DeviceImpl for SdCardSpi {
    const DESC: Option<&'static CStr> = Some(c"SD SPI");
}
impl ResettablePhasesImpl for SdCardSpi {}

#[repr(C)]
#[derive(qom::Object, hwcore::Device)]
pub struct Emmc {
    parent_obj: ParentField<SdmmcCommon>,

    #[property(rename = "boot-partition-size")]
    pub(crate) boot_part_size: u64,
    #[property(rename = "boot-config")]
    pub(crate) boot_config: u8,
    #[property(rename = "rpmb-partition-size")]
    pub(crate) rpmb_part_size: u64,
    #[property(rename = "auth-key")]
    pub(crate) auth_key: PropString,
}

qom_isa!(Emmc: SdmmcCommon, DeviceState, Object);

impl DeviceImpl for Emmc {
    const REALIZE: Option<fn(&Self) -> Result<()>> = Some(Self::realize);
    const DESC: Option<&'static CStr> = Some(c"eMMC");
}

impl ResettablePhasesImpl for Emmc {}

impl Emmc {
    fn realize(&self) -> Result<()> {
        self.parent_obj.realize_common(&Params {
            kind: Kind::Emmc,
            // Actually v4.5.
            spec_version: 3,
            boot_part_size: self.boot_part_size,
            rpmb_part_size: self.rpmb_part_size,
            boot_config: self.boot_config,
            auth_key: self.auth_key.as_c_str(),
        })
    }
}

// --------------------------------------------------------------------------
// The card's QEMU environment
// --------------------------------------------------------------------------

pub(crate) struct QemuHost<'a> {
    sd: &'a SdmmcCommon,
}

impl Host for QemuHost<'_> {
    type Hmac = Hmac;

    #[inline]
    fn inserted(&self) -> bool {
        self.sd.inserted()
    }

    fn sectors(&self) -> u64 {
        self.sd.blk.sectors()
    }

    fn read_only(&self) -> bool {
        !self.sd.blk.is_writable()
    }

    #[inline]
    fn read(&mut self, offset: u64, buf: &mut [u8]) -> std::result::Result<(), ()> {
        self.sd.blk.pread(offset, buf)
    }

    #[inline]
    fn write(&mut self, offset: u64, buf: &[u8]) -> std::result::Result<(), ()> {
        self.sd.blk.pwrite(offset, buf)
    }

    fn hmac_new(&mut self, key: &[u8; 32]) -> Option<Hmac> {
        Hmac::sha256(key)
    }

    fn hmac_update(&mut self, h: &mut Hmac, data: &[u8]) -> std::result::Result<(), ()> {
        h.update(data)
    }

    fn hmac_final(&mut self, h: Hmac, data: &[u8]) -> Option<[u8; 32]> {
        const { assert!(Hmac::LEN == rpmb::KEY_MAC_LEN) };
        h.finalize(data)
    }

    fn random_u16(&mut self) -> u16 {
        let mut v = [0u8; 2];
        guest_random::fill(&mut v);
        u16::from_ne_bytes(v)
    }

    fn now_ns(&self) -> u64 {
        CLOCK_VIRTUAL.get_ns()
    }

    fn power_timer_arm(&mut self, deadline_ns: u64) {
        self.sd.state.ocr_power_timer.modify_ns(deadline_ns);
    }

    fn power_timer_cancel(&mut self) {
        self.sd.state.ocr_power_timer.delete();
    }

    fn power_timer_pending(&self) -> bool {
        self.sd.state.ocr_power_timer.expire_time_ns().is_some()
    }

    #[inline]
    fn trace_write_data_enabled(&self) -> bool {
        crate::trace::trace_sdcard_write_data_enabled()
    }

    #[inline]
    fn trace(&mut self, ev: Trace<'_>) {
        use crate::trace::*;
        match ev {
            Trace::NormalCommand {
                proto,
                name,
                cmd,
                arg,
                mode,
                state,
            } => trace_sdcard_normal_command(proto, name, cmd, arg, mode, state),
            Trace::AppCommand {
                proto,
                name,
                cmd,
                arg,
                mode,
                state,
            } => trace_sdcard_app_command(proto, name, cmd, arg, mode, state),
            Trace::Response { name, len } => trace_sdcard_response(name, len as c_int),
            Trace::Transition { from, to, cmd } => trace_sdcard_transition(from, to, cmd),
            Trace::PowerUp => trace_sdcard_powerup(),
            Trace::InquiryCmd41 => trace_sdcard_inquiry_cmd41(),
            Trace::Reset => trace_sdcard_reset(),
            Trace::SetRca(v) => trace_sdcard_set_rca(v),
            Trace::SetBlockLen(v) => trace_sdcard_set_blocklen(v),
            Trace::SetBlockCount(v) => trace_sdcard_set_block_count(v),
            Trace::Erase { first, last } => trace_sdcard_erase(first, last),
            Trace::Lock => trace_sdcard_lock(),
            Trace::Unlock => trace_sdcard_unlock(),
            Trace::ReqAddr { arg, addr } => trace_sdcard_req_addr(arg, addr),
            Trace::ReadBlock { addr, len } => trace_sdcard_read_block(addr, len),
            Trace::WriteBlock { addr, len } => trace_sdcard_write_block(addr, len),
            Trace::ReadData {
                proto,
                name,
                cmd,
                off,
                size,
                blk_len,
            } => trace_sdcard_read_data(proto, name, cmd, off, size, blk_len),
            Trace::WriteData {
                proto,
                name,
                cmd,
                off,
                data,
            } => {
                let mut s = String::with_capacity(data.len() * 3);
                for (i, b) in data.iter().enumerate() {
                    if i > 0 && i % 8 == 0 {
                        s.push(' ');
                    }
                    let _ = write!(s, "{b:02x}");
                }
                s.push('\0');
                let hex = CStr::from_bytes_with_nul(s.as_bytes()).unwrap();
                trace_sdcard_write_data(proto, name, cmd, off, hex);
            }
            Trace::SetVoltage(mv) => trace_sdcard_set_voltage(mv),
            Trace::ExtCsdUpdate { index, old, new } => trace_sdcard_ext_csd_update(index, old, new),
            Trace::Switch {
                access,
                index,
                value,
                set,
            } => trace_sdcard_switch(access, index, value, set),
            Trace::RpmbReadBlock { resp, addr, result } => {
                trace_sdcard_rpmb_read_block(resp, addr, result);
            }
            Trace::RpmbWriteBlock { req, result } => trace_sdcard_rpmb_write_block(req, result),
        }
    }

    fn log(&mut self, kind: CardLog, args: fmt::Arguments<'_>) {
        let mask = match kind {
            CardLog::GuestError => Log::GuestError,
            CardLog::Unimp => Log::Unimp,
            CardLog::HostError => {
                eprintln!("{args}");
                return;
            }
        };
        if mask.enabled() {
            let _ = LogGuard::log_fmt(args);
        }
    }
}
