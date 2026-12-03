// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! QOM types and the `SDCardClass` interface of the card models.

use std::{
    ffi::{c_void, CStr},
    pin::Pin,
    ptr,
};

use bql::prelude::*;
use common::uninit_field_mut;
use hwcore::{bindings as hw, prelude::*};
use migration::Migratable;
use qom::prelude::*;
use sdcard_core::Kind;
use util::timer::{Timer, CLOCK_VIRTUAL};

use crate::{
    bindings,
    device::{Emmc, SdCard, SdCardSpi, SdmmcCommon},
    migration::CardRt,
    sys::Hmac,
};

// --------------------------------------------------------------------------
// Class
// --------------------------------------------------------------------------

/// `SDCardClass`, extended with the card kind.  C code only sees the
/// leading `SDCardClass`.
#[repr(C)]
pub struct SdCardClassRs {
    parent_class: bindings::SDCardClass,
    kind: Kind,
}

/// Implemented by the concrete card types.
pub trait SdCardImpl: DeviceImpl + IsA<SdmmcCommon> {
    /// `None` inherits the parent class's kind.
    const KIND: Option<Kind> = None;
    const DESC: Option<&'static CStr> = None;
}

impl SdCardClassRs {
    fn class_init<T: SdCardImpl>(&mut self) {
        if let Some(kind) = T::KIND {
            self.kind = kind;
        }
        let dc = &mut self.parent_class.parent_class;
        if let Some(desc) = <T as SdCardImpl>::DESC {
            dc.desc = desc.as_ptr();
        }
        dc.class_init::<T>();
    }

    /// Base class: install the `SDCardClass` hooks, inherited by all cards.
    fn base_class_init(&mut self) {
        let sc = &mut self.parent_class;
        sc.do_command = Some(rust_do_command);
        sc.write_data = Some(rust_write_data);
        sc.read_data = Some(rust_read_data);
        sc.receive_ready = Some(rust_receive_ready);
        sc.data_ready = Some(rust_data_ready);
        sc.set_voltage = Some(rust_set_voltage);
        sc.get_dat_lines = Some(rust_get_dat_lines);
        sc.get_cmd_line = Some(rust_get_cmd_line);
        sc.get_inserted = Some(rust_get_inserted);
        sc.get_readonly = Some(rust_get_readonly);
        sc.set_cid = Some(rust_set_cid);
        sc.set_csd = Some(rust_set_csd);
        sc.proto = ptr::null();

        let dc = &mut sc.parent_class;
        dc.bus_type = bindings::TYPE_SD_BUS.as_ptr().cast();
        dc.categories[0] |= 1 << (hw::DeviceCategory::DEVICE_CATEGORY_STORAGE as u32);
        self.kind = Kind::Sd;
        self.class_init::<SdmmcCommon>();
    }

    fn emmc_class_init(&mut self) {
        assert!(Hmac::sha256_supported());
        self.class_init::<Emmc>();
    }
}

// --------------------------------------------------------------------------
// Types
// --------------------------------------------------------------------------

unsafe impl ObjectType for SdmmcCommon {
    type Class = SdCardClassRs;
    const TYPE_NAME: &'static CStr = crate::TYPE_SDMMC_COMMON;
}

impl ObjectImpl for SdmmcCommon {
    type ParentType = DeviceState;
    const ABSTRACT: bool = true;
    const INSTANCE_INIT: Option<unsafe fn(ParentInit<Self>)> = Some(Self::init);
    const CLASS_INIT: fn(&mut Self::Class) = Self::Class::base_class_init;
}

impl SdCardImpl for SdmmcCommon {}

impl SdmmcCommon {
    unsafe fn init(mut this: ParentInit<Self>) {
        uninit_field_mut!(*this, state).write(Migratable::new(CardRt {
            card: BqlRefCell::new(Self::default_card()),
            // SAFETY: Timer::new() is completed by init_full() below.
            ocr_power_timer: unsafe { Timer::new() },
        }));

        // SAFETY: every field is initialized now (the properties were
        // zeroed by object_initialize), and QOM objects never move.
        let sd: &mut Self = unsafe { (*this).assume_init_mut() };
        let sd = unsafe { Pin::new_unchecked(sd) };
        Timer::init_full(
            sd,
            None,
            CLOCK_VIRTUAL,
            Timer::NS,
            0,
            Self::ocr_power_timer_cb,
            |s| &mut s.state.ocr_power_timer,
        );
    }

    /// Call [`Self::change_media`] when the medium of the drive changes.
    pub(crate) fn watch_media(&self) {
        // SAFETY: `blk` is the `drive` property of `self`.
        unsafe { self.blk.set_change_media_cb(self, Self::change_media) };
    }

    pub(crate) fn kind(&self) -> Kind {
        self.get_class().kind
    }
}

unsafe impl ObjectType for SdCard {
    type Class = SdCardClassRs;
    const TYPE_NAME: &'static CStr = crate::TYPE_SD_CARD;
}

impl ObjectImpl for SdCard {
    type ParentType = SdmmcCommon;
    const CLASS_INIT: fn(&mut Self::Class) = Self::Class::class_init::<Self>;
}

impl SdCardImpl for SdCard {
    const KIND: Option<Kind> = Some(Kind::Sd);
}

unsafe impl ObjectType for SdCardSpi {
    type Class = SdCardClassRs;
    const TYPE_NAME: &'static CStr = crate::TYPE_SD_CARD_SPI;
}

impl ObjectImpl for SdCardSpi {
    type ParentType = SdCard;
    const CLASS_INIT: fn(&mut Self::Class) = Self::Class::class_init::<Self>;
}

impl SdCardImpl for SdCardSpi {
    const KIND: Option<Kind> = Some(Kind::Spi);
    const DESC: Option<&'static CStr> = Some(c"SD SPI");
}

unsafe impl ObjectType for Emmc {
    type Class = SdCardClassRs;
    const TYPE_NAME: &'static CStr = crate::TYPE_EMMC;
}

impl ObjectImpl for Emmc {
    type ParentType = SdmmcCommon;
    const CLASS_INIT: fn(&mut Self::Class) = Self::Class::emmc_class_init;
}

impl SdCardImpl for Emmc {
    const KIND: Option<Kind> = Some(Kind::Emmc);
    const DESC: Option<&'static CStr> = Some(c"eMMC");
}

// --------------------------------------------------------------------------
// SDCardClass hooks
// --------------------------------------------------------------------------

/// # Safety
///
/// `sd` must point to a live object derived from `sdmmc-common`.
#[inline]
unsafe fn sd_ref<'a>(sd: *mut bindings::SDState) -> &'a SdmmcCommon {
    unsafe { &*sd.cast::<SdmmcCommon>() }
}

unsafe extern "C" fn rust_do_command(
    sd: *mut bindings::SDState,
    req: *mut bindings::SDRequest,
    resp: *mut u8,
    respsz: usize,
) -> usize {
    let sd = unsafe { sd_ref(sd) };
    let req = unsafe { &*req };
    let resp = unsafe { std::slice::from_raw_parts_mut(resp, respsz) };
    sd.with_card(|card, h| card.do_command(h, req.cmd, req.arg, resp))
}

unsafe extern "C" fn rust_write_data(
    sd: *mut bindings::SDState,
    buf: *const c_void,
    len: usize,
) -> usize {
    let sd = unsafe { sd_ref(sd) };
    let data = unsafe { std::slice::from_raw_parts(buf.cast::<u8>(), len) };
    sd.with_card(|card, h| card.write_data(h, data))
}

unsafe extern "C" fn rust_read_data(
    sd: *mut bindings::SDState,
    buf: *mut c_void,
    len: usize,
) -> usize {
    let sd = unsafe { sd_ref(sd) };
    let out = unsafe { std::slice::from_raw_parts_mut(buf.cast::<u8>(), len) };
    sd.with_card(|card, h| card.read_data(h, out))
}

unsafe extern "C" fn rust_receive_ready(sd: *mut bindings::SDState) -> bool {
    unsafe { sd_ref(sd) }.state.card.borrow().receive_ready()
}

unsafe extern "C" fn rust_data_ready(sd: *mut bindings::SDState) -> bool {
    unsafe { sd_ref(sd) }.state.card.borrow().data_ready()
}

unsafe extern "C" fn rust_set_voltage(sd: *mut bindings::SDState, millivolts: u16) {
    unsafe { sd_ref(sd) }.with_card(|card, h| card.set_voltage(h, millivolts));
}

unsafe extern "C" fn rust_get_dat_lines(sd: *mut bindings::SDState) -> u8 {
    unsafe { sd_ref(sd) }.state.card.borrow().dat_lines()
}

unsafe extern "C" fn rust_get_cmd_line(sd: *mut bindings::SDState) -> bool {
    unsafe { sd_ref(sd) }.state.card.borrow().cmd_line()
}

unsafe extern "C" fn rust_get_inserted(sd: *mut bindings::SDState) -> bool {
    unsafe { sd_ref(sd) }.inserted()
}

unsafe extern "C" fn rust_get_readonly(sd: *mut bindings::SDState) -> bool {
    unsafe { sd_ref(sd) }.state.card.borrow().wp_switch()
}

unsafe extern "C" fn rust_set_cid(sd: *mut bindings::SDState) {
    unsafe { sd_ref(sd) }.state.card.borrow_mut().set_cid();
}

unsafe extern "C" fn rust_set_csd(sd: *mut bindings::SDState, size: u64) {
    unsafe { sd_ref(sd) }.state.card.borrow_mut().set_csd(size);
}
