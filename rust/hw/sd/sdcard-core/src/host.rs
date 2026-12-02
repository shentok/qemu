// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The card's view of its environment.
//!
//! The card model is generic over [`Host`], so the QEMU device and the
//! unit tests plug in different storage, clocks and tracing, and every
//! call is statically dispatched and inlinable.

use core::{ffi::CStr, fmt};

/// Trace points, one per `sdcard_*` event in `hw/sd/trace-events`.
#[derive(Clone, Copy, Debug)]
pub enum Trace<'a> {
    NormalCommand {
        proto: &'static CStr,
        name: &'static CStr,
        cmd: u8,
        arg: u32,
        mode: &'static CStr,
        state: &'static CStr,
    },
    AppCommand {
        proto: &'static CStr,
        name: &'static CStr,
        cmd: u8,
        arg: u32,
        mode: &'static CStr,
        state: &'static CStr,
    },
    Response {
        name: &'static CStr,
        len: usize,
    },
    Transition {
        from: &'static CStr,
        to: &'static CStr,
        cmd: u8,
    },
    PowerUp,
    InquiryCmd41,
    Reset,
    SetRca(u16),
    SetBlockLen(u16),
    SetBlockCount(u32),
    Erase {
        first: u32,
        last: u32,
    },
    Lock,
    Unlock,
    ReqAddr {
        arg: u32,
        addr: u64,
    },
    ReadBlock {
        addr: u64,
        len: u32,
    },
    WriteBlock {
        addr: u64,
        len: u32,
    },
    ReadData {
        proto: &'static CStr,
        name: &'static CStr,
        cmd: u8,
        off: u32,
        size: u64,
        blk_len: u32,
    },
    WriteData {
        proto: &'static CStr,
        name: &'static CStr,
        cmd: u8,
        off: u32,
        data: &'a [u8],
    },
    SetVoltage(u16),
    ExtCsdUpdate {
        index: u32,
        old: u8,
        new: u8,
    },
    Switch {
        access: u32,
        index: u32,
        value: u32,
        set: u32,
    },
    RpmbReadBlock {
        resp: u16,
        addr: u16,
        result: u16,
    },
    RpmbWriteBlock {
        req: u16,
        result: u16,
    },
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Log {
    GuestError,
    Unimp,
    /// Host-side problems (`error_report`).
    HostError,
}

pub trait Host {
    /// Incremental HMAC-SHA256 state.
    type Hmac;

    /// Whether a medium is present.
    fn inserted(&self) -> bool;
    /// Number of 512-byte sectors of the backing image (0 if none).
    fn sectors(&self) -> u64;
    /// Whether the backing image is read-only (the write-protect switch).
    fn read_only(&self) -> bool;

    /// Read `buf.len()` bytes at `offset` of the image.
    fn read(&mut self, offset: u64, buf: &mut [u8]) -> Result<(), ()>;
    /// Write `buf` at `offset` of the image.
    fn write(&mut self, offset: u64, buf: &[u8]) -> Result<(), ()>;

    fn hmac_new(&mut self, key: &[u8; 32]) -> Option<Self::Hmac>;
    fn hmac_update(&mut self, h: &mut Self::Hmac, data: &[u8]) -> Result<(), ()>;
    fn hmac_final(&mut self, h: Self::Hmac, data: &[u8]) -> Option<[u8; 32]>;

    fn random_u16(&mut self) -> u16;

    /// Virtual clock, in nanoseconds.
    fn now_ns(&self) -> u64;
    /// Arm the OCR power-up timer at an absolute virtual-clock deadline.
    fn power_timer_arm(&mut self, deadline_ns: u64);
    fn power_timer_cancel(&mut self);
    fn power_timer_pending(&self) -> bool;

    fn trace_write_data_enabled(&self) -> bool {
        false
    }
    fn trace(&mut self, ev: Trace<'_>);
    fn log(&mut self, kind: Log, args: fmt::Arguments<'_>);
}
