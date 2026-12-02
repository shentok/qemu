// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Command tables.
//!
//! Each protocol (SD, SPI, eMMC) is a pair of `const` tables indexed by
//! command number.  An entry carries the command class, its type, its
//! name, the set of states in which it is legal, and the operation to
//! run.  Dispatch is one indexed load, one AND against the current
//! state's bit, and a `match` on [`Op`] that compiles to a jump table.

use core::ffi::CStr;

use crate::state::{StateId, StateSet};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CmdType {
    Spi,
    /// Broadcast, no response.
    Bc,
    /// Broadcast with response.
    Bcr,
    /// Addressed, no data transfer.
    Ac,
    /// Addressed, with data transfer.
    Adtc,
}

/// What a command does.  `None` marks an empty table slot.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Op {
    None,
    Optional,
    Unimplemented,
    GoIdle,
    SendOpCond,
    AllSendCid,
    SendRelativeAddr,
    EmmcSetRelativeAddr,
    EmmcSleepAwake,
    SwitchFunction,
    EmmcSwitch,
    DeSelectCard,
    SendIfCond,
    EmmcSendExtCsd,
    SpiSendCsd,
    SendCsd,
    SpiSendCid,
    SendCid,
    StopTransmission,
    SendStatus,
    GoInactive,
    SetBlockLen,
    ReadSingleBlock,
    ReadMultipleBlock,
    SendTuningBlock,
    SetBlockCount,
    WriteSingleBlock,
    WriteMultipleBlock,
    EmmcProgramCid,
    ProgramCsd,
    SetWriteProt,
    ClrWriteProt,
    SendWriteProt,
    EraseStart,
    EraseEnd,
    Erase,
    LockUnlock,
    AppCmd,
    GenCmd,
    SpiReadOcr,
    SpiCrcOnOff,
    AcmdSetBusWidth,
    AcmdSdStatus,
    AcmdSendNumWrBlocks,
    AcmdSetWrBlkEraseCount,
    AcmdSetClrCardDetect,
    AcmdSendScr,
}

#[derive(Clone, Copy, Debug)]
pub struct CmdSpec {
    pub class: u8,
    pub ty: CmdType,
    pub name: &'static CStr,
    /// States in which the command is accepted.  A state outside this
    /// set yields an illegal-command response without running `op`.
    pub allowed: StateSet,
    pub op: Op,
}

impl CmdSpec {
    pub const EMPTY: CmdSpec = CmdSpec {
        class: 0,
        ty: CmdType::Bc,
        name: c"UNKNOWN_CMD",
        allowed: StateSet::NONE,
        op: Op::None,
    };

    #[inline]
    pub const fn exists(&self) -> bool {
        !matches!(self.op, Op::None)
    }
}

#[derive(Debug)]
pub struct Proto {
    pub name: &'static CStr,
    pub cmd: [CmdSpec; 64],
    pub acmd: [CmdSpec; 64],
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    Sd,
    Spi,
    Emmc,
}

impl Kind {
    pub const fn proto(self) -> &'static Proto {
        match self {
            Kind::Sd => &SD,
            Kind::Spi => &SPI,
            Kind::Emmc => &EMMC,
        }
    }
}

use StateId::*;

/// Transfer state only: the guard of most commands.
const TRAN: StateSet = StateSet::of(&[Transfer]);
/// Every data-transfer-mode state.
const DATA: StateSet = StateSet::of(&[
    Standby,
    Transfer,
    SendingData,
    ReceivingData,
    Programming,
    Disconnect,
]);
const ANY: StateSet = StateSet::ALL;
const APP: StateSet = StateSet::ALL.without(&[Ready, Identification, Inactive, Sleep]);
const SELECT: StateSet = StateSet::of(&[Standby, Transfer, SendingData, Disconnect, Programming]);

macro_rules! proto_table {
    ($($idx:literal => ($class:literal, $ty:ident, $name:literal, $op:ident, $allowed:expr)),* $(,)?) => {{
        let mut t = [CmdSpec::EMPTY; 64];
        $(
            t[$idx] = CmdSpec {
                class: $class,
                ty: CmdType::$ty,
                name: $name,
                allowed: $allowed,
                op: Op::$op,
            };
        )*
        t
    }};
}

pub static SPI: Proto = Proto {
    name: c"SPI",
    cmd: proto_table! {
        0  => (0,  Spi, c"GO_IDLE_STATE", GoIdle, ANY),
        1  => (0,  Spi, c"SEND_OP_COND", SendOpCond, StateSet::of(&[Idle])),
        5  => (9,  Spi, c"IO_SEND_OP_COND", Optional, ANY),
        6  => (10, Spi, c"SWITCH_FUNCTION", SwitchFunction, TRAN),
        8  => (0,  Spi, c"SEND_IF_COND", SendIfCond, StateSet::of(&[Idle])),
        // No state check: ssi-sd issues these in idle state.
        9  => (0,  Spi, c"SEND_CSD", SpiSendCsd, ANY),
        10 => (0,  Spi, c"SEND_CID", SpiSendCid, ANY),
        12 => (0,  Spi, c"STOP_TRANSMISSION", StopTransmission,
               StateSet::of(&[SendingData, ReceivingData])),
        13 => (0,  Spi, c"SEND_STATUS", SendStatus, DATA),
        16 => (2,  Spi, c"SET_BLOCKLEN", SetBlockLen, TRAN),
        17 => (2,  Spi, c"READ_SINGLE_BLOCK", ReadSingleBlock, TRAN),
        18 => (2,  Spi, c"READ_MULTIPLE_BLOCK", ReadMultipleBlock, TRAN),
        24 => (4,  Spi, c"WRITE_SINGLE_BLOCK", WriteSingleBlock, TRAN),
        25 => (4,  Spi, c"WRITE_MULTIPLE_BLOCK", WriteMultipleBlock, TRAN),
        27 => (4,  Spi, c"PROGRAM_CSD", ProgramCsd, TRAN),
        28 => (6,  Spi, c"SET_WRITE_PROT", SetWriteProt, TRAN),
        29 => (6,  Spi, c"CLR_WRITE_PROT", ClrWriteProt, TRAN),
        30 => (6,  Spi, c"SEND_WRITE_PROT", SendWriteProt, TRAN),
        32 => (5,  Spi, c"ERASE_WR_BLK_START", EraseStart, TRAN),
        33 => (5,  Spi, c"ERASE_WR_BLK_END", EraseEnd, TRAN),
        34 => (10, Spi, c"READ_SEC_CMD", Optional, ANY),
        35 => (10, Spi, c"WRITE_SEC_CMD", Optional, ANY),
        36 => (10, Spi, c"SEND_PSI", Optional, ANY),
        37 => (10, Spi, c"CONTROL_ASSD_SYSTEM", Optional, ANY),
        38 => (5,  Spi, c"ERASE", Erase, TRAN),
        42 => (7,  Spi, c"LOCK_UNLOCK", LockUnlock, TRAN),
        50 => (10, Spi, c"DIRECT_SECURE_READ", Optional, ANY),
        52 => (9,  Spi, c"IO_RW_DIRECT", Optional, ANY),
        53 => (9,  Spi, c"IO_RW_EXTENDED", Optional, ANY),
        55 => (8,  Spi, c"APP_CMD", AppCmd, APP),
        56 => (8,  Spi, c"GEN_CMD", GenCmd, TRAN),
        57 => (10, Spi, c"DIRECT_SECURE_WRITE", Optional, ANY),
        58 => (0,  Spi, c"READ_OCR", SpiReadOcr, ANY),
        59 => (0,  Spi, c"CRC_ON_OFF", SpiCrcOnOff, ANY),
    },
    acmd: proto_table! {
        13 => (8, Spi, c"SD_STATUS", AcmdSdStatus, TRAN),
        22 => (8, Spi, c"SEND_NUM_WR_BLOCKS", AcmdSendNumWrBlocks, TRAN),
        23 => (8, Spi, c"SET_WR_BLK_ERASE_COUNT", AcmdSetWrBlkEraseCount, TRAN),
        41 => (8, Spi, c"SEND_OP_COND", SendOpCond, StateSet::of(&[Idle])),
        42 => (8, Spi, c"SET_CLR_CARD_DETECT", AcmdSetClrCardDetect, TRAN),
        51 => (8, Spi, c"SEND_SCR", AcmdSendScr, TRAN),
    },
};

pub static SD: Proto = Proto {
    name: c"SD",
    cmd: proto_table! {
        0  => (0,  Bc,   c"GO_IDLE_STATE", GoIdle, ANY),
        2  => (0,  Bcr,  c"ALL_SEND_CID", AllSendCid, StateSet::of(&[Ready])),
        3  => (0,  Bcr,  c"SEND_RELATIVE_ADDR", SendRelativeAddr,
               StateSet::of(&[Identification, Standby])),
        4  => (0,  Bc,   c"SEND_DSR", Unimplemented, ANY),
        5  => (9,  Bc,   c"IO_SEND_OP_COND", Optional, ANY),
        6  => (10, Adtc, c"SWITCH_FUNCTION", SwitchFunction, TRAN),
        7  => (0,  Ac,   c"(DE)SELECT_CARD", DeSelectCard, SELECT),
        8  => (0,  Bcr,  c"SEND_IF_COND", SendIfCond, StateSet::of(&[Idle])),
        9  => (0,  Ac,   c"SEND_CSD", SendCsd, StateSet::of(&[Standby])),
        10 => (0,  Ac,   c"SEND_CID", SendCid, StateSet::of(&[Standby])),
        11 => (0,  Ac,   c"VOLTAGE_SWITCH", Optional, ANY),
        12 => (0,  Ac,   c"STOP_TRANSMISSION", StopTransmission,
               StateSet::of(&[SendingData, ReceivingData])),
        13 => (0,  Ac,   c"SEND_STATUS", SendStatus, DATA),
        15 => (0,  Ac,   c"GO_INACTIVE_STATE", GoInactive, DATA),
        16 => (2,  Ac,   c"SET_BLOCKLEN", SetBlockLen, TRAN),
        17 => (2,  Adtc, c"READ_SINGLE_BLOCK", ReadSingleBlock, TRAN),
        18 => (2,  Adtc, c"READ_MULTIPLE_BLOCK", ReadMultipleBlock, TRAN),
        19 => (2,  Adtc, c"SEND_TUNING_BLOCK", SendTuningBlock, TRAN),
        20 => (2,  Ac,   c"SPEED_CLASS_CONTROL", Optional, ANY),
        23 => (2,  Ac,   c"SET_BLOCK_COUNT", SetBlockCount, TRAN),
        24 => (4,  Adtc, c"WRITE_SINGLE_BLOCK", WriteSingleBlock, TRAN),
        25 => (4,  Adtc, c"WRITE_MULTIPLE_BLOCK", WriteMultipleBlock, TRAN),
        27 => (4,  Adtc, c"PROGRAM_CSD", ProgramCsd, TRAN),
        28 => (6,  Ac,   c"SET_WRITE_PROT", SetWriteProt, TRAN),
        29 => (6,  Ac,   c"CLR_WRITE_PROT", ClrWriteProt, TRAN),
        30 => (6,  Adtc, c"SEND_WRITE_PROT", SendWriteProt, TRAN),
        32 => (5,  Ac,   c"ERASE_WR_BLK_START", EraseStart, TRAN),
        33 => (5,  Ac,   c"ERASE_WR_BLK_END", EraseEnd, TRAN),
        34 => (10, Adtc, c"READ_SEC_CMD", Optional, ANY),
        35 => (10, Adtc, c"WRITE_SEC_CMD", Optional, ANY),
        36 => (10, Adtc, c"SEND_PSI", Optional, ANY),
        37 => (10, Ac,   c"CONTROL_ASSD_SYSTEM", Optional, ANY),
        38 => (5,  Ac,   c"ERASE", Erase, TRAN),
        42 => (7,  Adtc, c"LOCK_UNLOCK", LockUnlock, TRAN),
        43 => (1,  Ac,   c"Q_MANAGEMENT", Optional, ANY),
        44 => (1,  Ac,   c"Q_TASK_INFO_A", Optional, ANY),
        45 => (1,  Ac,   c"Q_TASK_INFO_B", Optional, ANY),
        46 => (1,  Adtc, c"Q_RD_TASK", Optional, ANY),
        47 => (1,  Adtc, c"Q_WR_TASK", Optional, ANY),
        48 => (1,  Adtc, c"READ_EXTR_SINGLE", Optional, ANY),
        49 => (1,  Adtc, c"WRITE_EXTR_SINGLE", Optional, ANY),
        50 => (10, Adtc, c"DIRECT_SECURE_READ", Optional, ANY),
        52 => (9,  Bc,   c"IO_RW_DIRECT", Optional, ANY),
        53 => (9,  Bc,   c"IO_RW_EXTENDED", Optional, ANY),
        55 => (8,  Ac,   c"APP_CMD", AppCmd, APP),
        56 => (8,  Adtc, c"GEN_CMD", GenCmd, TRAN),
        57 => (10, Adtc, c"DIRECT_SECURE_WRITE", Optional, ANY),
        58 => (11, Adtc, c"READ_EXTR_MULTI", Optional, ANY),
        59 => (11, Adtc, c"WRITE_EXTR_MULTI", Optional, ANY),
    },
    acmd: proto_table! {
        6  => (8, Ac,   c"SET_BUS_WIDTH", AcmdSetBusWidth, TRAN),
        13 => (8, Adtc, c"SD_STATUS", AcmdSdStatus, TRAN),
        22 => (8, Adtc, c"SEND_NUM_WR_BLOCKS", AcmdSendNumWrBlocks, TRAN),
        23 => (8, Ac,   c"SET_WR_BLK_ERASE_COUNT", AcmdSetWrBlkEraseCount, TRAN),
        41 => (8, Bcr,  c"SEND_OP_COND", SendOpCond, StateSet::of(&[Idle])),
        42 => (8, Ac,   c"SET_CLR_CARD_DETECT", AcmdSetClrCardDetect, TRAN),
        51 => (8, Adtc, c"SEND_SCR", AcmdSendScr, TRAN),
    },
};

/// eMMC v4.3.
pub static EMMC: Proto = Proto {
    name: c"eMMC",
    cmd: proto_table! {
        0  => (0,  Bc,   c"GO_IDLE_STATE", GoIdle, ANY),
        1  => (0,  Bcr,  c"SEND_OP_COND", SendOpCond, StateSet::of(&[Idle])),
        2  => (0,  Bcr,  c"ALL_SEND_CID", AllSendCid, StateSet::of(&[Ready])),
        3  => (0,  Ac,   c"SET_RELATIVE_ADDR", EmmcSetRelativeAddr,
               StateSet::of(&[Identification, Standby])),
        4  => (0,  Bc,   c"SEND_DSR", Unimplemented, ANY),
        5  => (0,  Ac,   c"SLEEP/AWAKE", EmmcSleepAwake, StateSet::of(&[Sleep, Standby])),
        6  => (10, Adtc, c"SWITCH", EmmcSwitch, TRAN),
        7  => (0,  Ac,   c"(DE)SELECT_CARD", DeSelectCard, SELECT),
        8  => (0,  Adtc, c"SEND_EXT_CSD", EmmcSendExtCsd, TRAN),
        9  => (0,  Ac,   c"SEND_CSD", SendCsd, StateSet::of(&[Standby])),
        10 => (0,  Ac,   c"SEND_CID", SendCid, StateSet::of(&[Standby])),
        11 => (1,  Adtc, c"READ_DAT_UNTIL_STOP", Unimplemented, ANY),
        12 => (0,  Ac,   c"STOP_TRANSMISSION", StopTransmission,
               StateSet::of(&[SendingData, ReceivingData])),
        13 => (0,  Ac,   c"SEND_STATUS", SendStatus, DATA),
        14 => (0,  Adtc, c"BUSTEST_R", Unimplemented, ANY),
        15 => (0,  Ac,   c"GO_INACTIVE_STATE", GoInactive, DATA),
        16 => (2,  Ac,   c"SET_BLOCKLEN", SetBlockLen, TRAN),
        17 => (2,  Adtc, c"READ_SINGLE_BLOCK", ReadSingleBlock, TRAN),
        18 => (2,  Adtc, c"READ_MULTIPLE_BLOCK", ReadMultipleBlock, TRAN),
        19 => (0,  Adtc, c"BUSTEST_W", Unimplemented, ANY),
        20 => (3,  Adtc, c"WRITE_DAT_UNTIL_STOP", Unimplemented, ANY),
        23 => (2,  Ac,   c"SET_BLOCK_COUNT", SetBlockCount, TRAN),
        24 => (4,  Adtc, c"WRITE_SINGLE_BLOCK", WriteSingleBlock, TRAN),
        25 => (4,  Adtc, c"WRITE_MULTIPLE_BLOCK", WriteMultipleBlock, TRAN),
        26 => (4,  Adtc, c"PROGRAM_CID", EmmcProgramCid, TRAN),
        27 => (4,  Adtc, c"PROGRAM_CSD", ProgramCsd, TRAN),
        28 => (6,  Ac,   c"SET_WRITE_PROT", SetWriteProt, TRAN),
        29 => (6,  Ac,   c"CLR_WRITE_PROT", ClrWriteProt, TRAN),
        30 => (6,  Adtc, c"SEND_WRITE_PROT", SendWriteProt, TRAN),
        31 => (6,  Adtc, c"SEND_WRITE_PROT_TYPE", Unimplemented, ANY),
        35 => (5,  Ac,   c"ERASE_WR_BLK_START", EraseStart, TRAN),
        36 => (5,  Ac,   c"ERASE_WR_BLK_END", EraseEnd, TRAN),
        38 => (5,  Ac,   c"ERASE", Erase, TRAN),
        39 => (9,  Ac,   c"FAST_IO", Unimplemented, ANY),
        40 => (9,  Bcr,  c"GO_IRQ_STATE", Unimplemented, ANY),
        42 => (7,  Adtc, c"LOCK_UNLOCK", LockUnlock, TRAN),
        49 => (0,  Adtc, c"SET_TIME", Unimplemented, ANY),
        55 => (8,  Ac,   c"APP_CMD", AppCmd, APP),
        56 => (8,  Adtc, c"GEN_CMD", GenCmd, TRAN),
    },
    acmd: [CmdSpec::EMPTY; 64],
};

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn unknown_slots_are_empty() {
        for p in [&SD, &SPI, &EMMC] {
            for spec in p.cmd.iter().chain(p.acmd.iter()) {
                if !spec.exists() {
                    assert_eq!(spec.allowed, StateSet::NONE);
                }
            }
        }
    }

    #[test]
    fn multi_block_commands_are_in_every_table() {
        for p in [&SD, &SPI, &EMMC] {
            assert_eq!(p.cmd[18].op, Op::ReadMultipleBlock);
            assert_eq!(p.cmd[25].op, Op::WriteMultipleBlock);
        }
    }
}
