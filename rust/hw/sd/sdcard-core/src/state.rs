// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The card state.
//!
//! The protocol state is a single enum whose data-transfer variants carry
//! everything that is only meaningful during that transfer, so a "sending
//! data" state without a source, or a block offset that outlives its
//! transfer, cannot be represented.

use core::{ffi::CStr, num::NonZeroU32};

/// Numeric state identifier, as encoded in the CURRENT_STATE field of
/// the card status and in the migration stream (`SDState.state`).
#[repr(i8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StateId {
    WaitIrq = -2, // eMMC
    Inactive = -1,
    Idle = 0,
    Ready = 1,
    Identification = 2,
    Standby = 3,
    Transfer = 4,
    SendingData = 5,
    ReceivingData = 6,
    Programming = 7,
    Disconnect = 8,
    BusTest = 9, // eMMC
    Sleep = 10,  // eMMC
}

impl StateId {
    pub const ALL: [StateId; 13] = [
        StateId::WaitIrq,
        StateId::Inactive,
        StateId::Idle,
        StateId::Ready,
        StateId::Identification,
        StateId::Standby,
        StateId::Transfer,
        StateId::SendingData,
        StateId::ReceivingData,
        StateId::Programming,
        StateId::Disconnect,
        StateId::BusTest,
        StateId::Sleep,
    ];

    /// Bit position in a [`StateSet`].
    #[inline]
    pub const fn bit(self) -> u16 {
        match self {
            StateId::WaitIrq => 1 << 14,
            StateId::Inactive => 1 << 15,
            s => 1 << (s as i8 as u16),
        }
    }

    pub const fn from_i32(v: i32) -> Option<StateId> {
        Some(match v {
            -2 => StateId::WaitIrq,
            -1 => StateId::Inactive,
            0 => StateId::Idle,
            1 => StateId::Ready,
            2 => StateId::Identification,
            3 => StateId::Standby,
            4 => StateId::Transfer,
            5 => StateId::SendingData,
            6 => StateId::ReceivingData,
            7 => StateId::Programming,
            8 => StateId::Disconnect,
            9 => StateId::BusTest,
            10 => StateId::Sleep,
            _ => return None,
        })
    }

    pub const fn name(self) -> &'static CStr {
        match self {
            StateId::WaitIrq => c"wait-irq",
            StateId::Inactive => c"inactive",
            StateId::Idle => c"idle",
            StateId::Ready => c"ready",
            StateId::Identification => c"identification",
            StateId::Standby => c"standby",
            StateId::Transfer => c"transfer",
            StateId::SendingData => c"sendingdata",
            StateId::ReceivingData => c"receivingdata",
            StateId::Programming => c"programming",
            StateId::Disconnect => c"disconnect",
            StateId::BusTest => c"bus-test",
            StateId::Sleep => c"sleep",
        }
    }

    /// Operating mode.
    pub const fn mode(self) -> Mode {
        match self {
            StateId::Inactive => Mode::Inactive,
            StateId::Idle | StateId::Ready | StateId::Identification => Mode::CardIdentification,
            StateId::Standby
            | StateId::Transfer
            | StateId::SendingData
            | StateId::ReceivingData
            | StateId::Programming
            | StateId::Disconnect => Mode::DataTransfer,
            StateId::WaitIrq | StateId::BusTest | StateId::Sleep => Mode::Other,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Mode {
    Inactive,
    CardIdentification,
    DataTransfer,
    /// eMMC states outside the SD mode model (sleep, bus test, wait-irq).
    Other,
}

impl Mode {
    pub const fn name(self) -> &'static CStr {
        match self {
            Mode::Inactive => c"inactive",
            Mode::CardIdentification => c"identification",
            Mode::DataTransfer => c"transfer",
            Mode::Other => c"other",
        }
    }
}

/// A set of states, one bit per [`StateId`].  Command legality is a
/// single AND of the current state's bit against the command's set.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct StateSet(pub u16);

impl StateSet {
    pub const NONE: StateSet = StateSet(0);
    pub const ALL: StateSet = StateSet(u16::MAX);

    #[inline]
    pub const fn contains(self, s: StateId) -> bool {
        self.0 & s.bit() != 0
    }

    pub const fn of(states: &[StateId]) -> StateSet {
        let mut bits = 0;
        let mut i = 0;
        while i < states.len() {
            bits |= states[i].bit();
            i += 1;
        }
        StateSet(bits)
    }

    pub const fn without(self, states: &[StateId]) -> StateSet {
        StateSet(self.0 & !StateSet::of(states).0)
    }
}

/// A byte address in the selected partition of the card.
///
/// Only produced from a command argument by `Card::req_address` (or the
/// erase range decoding), which applies the card's addressing mode, so a
/// raw argument cannot be used where an address is meant.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct ByteAddr(u64);

impl ByteAddr {
    #[inline]
    pub(crate) const fn new(addr: u64) -> ByteAddr {
        ByteAddr(addr)
    }

    #[inline]
    pub const fn get(self) -> u64 {
        self.0
    }

    /// Write protect group of the address.
    #[inline]
    pub const fn wpnum(self) -> u64 {
        crate::regs::addr_to_wpnum(self.0)
    }

    #[inline]
    #[must_use]
    pub const fn add(self, len: u64) -> ByteAddr {
        ByteAddr(self.0 + len)
    }
}

/// Position in a multiple block transfer (CMD18, CMD25).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BlockRun {
    /// Address of the current block.
    pub addr: ByteAddr,
    pub blk_len: u32,
    /// Blocks left before the card stops by itself (set by CMD23);
    /// `None` is open-ended, terminated by CMD12.
    pub left: Option<NonZeroU32>,
}

impl BlockRun {
    /// Move past the current block.  Returns whether that was the last.
    #[inline]
    #[must_use]
    pub fn advance(&mut self) -> bool {
        self.addr = self.addr.add(u64::from(self.blk_len));
        match self.left {
            None => false,
            Some(n) => {
                self.left = NonZeroU32::new(n.get() - 1);
                self.left.is_none()
            }
        }
    }

    /// The block count as kept in the migration stream (0: open-ended).
    #[inline]
    pub fn left_count(&self) -> u32 {
        self.left.map_or(0, NonZeroU32::get)
    }
}

/// Source of the bytes clocked out on the DAT lines.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TxSrc {
    /// The response was prepared in the card buffer at command time
    /// (registers, status blocks, CMD17 single block).
    Buf { len: u32 },
    /// CMD18: blocks are fetched lazily at each block boundary.
    Blocks(BlockRun),
    /// CMD18 ran out of the card: dummy bytes until CMD12.
    Failed(BlockRun),
}

/// An outgoing data transfer.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Tx {
    /// Command that started the transfer (for tracing and migration).
    pub cmd: u8,
    /// Byte offset into the buffer / current block.
    pub off: u32,
    pub src: TxSrc,
}

/// Destination of the bytes received on the DAT lines.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RxDst {
    /// CMD24 single block write; a write protected block is received but
    /// not written.
    Block {
        addr: ByteAddr,
        blk_len: u32,
        write_protected: bool,
    },
    /// CMD25 multiple block write.
    Blocks(BlockRun),
    /// CMD25 hit an invalid or write protected block: the data is
    /// swallowed until CMD12.
    Discard(BlockRun),
    /// CMD26 PROGRAM_CID.
    Cid,
    /// CMD27 PROGRAM_CSD.
    Csd,
    /// CMD42 LOCK_UNLOCK data block.
    Lock { len: u32 },
    /// CMD56 GEN_CMD write (ignored).
    GenCmd { len: u32 },
}

impl RxDst {
    pub const fn len(&self) -> u32 {
        match *self {
            RxDst::Block { blk_len, .. } => blk_len,
            RxDst::Blocks(run) | RxDst::Discard(run) => run.blk_len,
            RxDst::Cid | RxDst::Csd => 16,
            RxDst::Lock { len } | RxDst::GenCmd { len } => len,
        }
    }
}

/// An incoming data transfer.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Rx {
    pub cmd: u8,
    pub off: u32,
    pub dst: RxDst,
}

/// The card state.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CardState {
    WaitIrq,
    Inactive,
    Idle,
    Ready,
    Identification,
    Standby,
    /// `pending` is the block count from CMD23, consumed by an immediately
    /// following CMD18/CMD25 and cancelled by any other command.
    Transfer {
        pending: Option<NonZeroU32>,
    },
    Sending(Tx),
    Receiving(Rx),
    Programming,
    Disconnect,
    BusTest,
    Sleep,
}

impl CardState {
    /// Transfer state without a pending block count.
    pub const TRANSFER: CardState = CardState::Transfer { pending: None };

    #[inline]
    pub const fn id(&self) -> StateId {
        match self {
            CardState::WaitIrq => StateId::WaitIrq,
            CardState::Inactive => StateId::Inactive,
            CardState::Idle => StateId::Idle,
            CardState::Ready => StateId::Ready,
            CardState::Identification => StateId::Identification,
            CardState::Standby => StateId::Standby,
            CardState::Transfer { .. } => StateId::Transfer,
            CardState::Sending(_) => StateId::SendingData,
            CardState::Receiving(_) => StateId::ReceivingData,
            CardState::Programming => StateId::Programming,
            CardState::Disconnect => StateId::Disconnect,
            CardState::BusTest => StateId::BusTest,
            CardState::Sleep => StateId::Sleep,
        }
    }

    /// The data-less state for an id; `None` for the data-transfer states,
    /// which cannot be built without their transfer descriptor.
    pub const fn simple(id: StateId) -> Option<CardState> {
        Some(match id {
            StateId::WaitIrq => CardState::WaitIrq,
            StateId::Inactive => CardState::Inactive,
            StateId::Idle => CardState::Idle,
            StateId::Ready => CardState::Ready,
            StateId::Identification => CardState::Identification,
            StateId::Standby => CardState::Standby,
            StateId::Transfer => CardState::TRANSFER,
            StateId::Programming => CardState::Programming,
            StateId::Disconnect => CardState::Disconnect,
            StateId::BusTest => CardState::BusTest,
            StateId::Sleep => CardState::Sleep,
            StateId::SendingData | StateId::ReceivingData => return None,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn state_bits_are_distinct() {
        let mut seen = 0u16;
        for s in StateId::ALL {
            assert_eq!(seen & s.bit(), 0, "{s:?}");
            seen |= s.bit();
            assert_eq!(StateId::from_i32(s as i8 as i32), Some(s));
        }
    }

    #[test]
    fn mode_is_total() {
        for s in StateId::ALL {
            let _ = s.mode().name();
        }
    }
}
