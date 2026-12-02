// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The card status register.
//!
//! Its bits are cleared on different conditions (see [`csr`]).  The
//! clear-on-read ones go away when a response is built, so responses are
//! encoded from the [`StatusSnapshot`] that clearing returns, never from
//! the register itself.

use crate::{regs::csr, state::StateId};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CardStatus(u32);

/// The status as it was when a response took it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[must_use]
pub struct StatusSnapshot(u32);

impl StatusSnapshot {
    #[inline]
    pub const fn raw(self) -> u32 {
        self.0
    }

    /// 1 if any of the bits in `mask` is set, else 0.
    #[inline]
    pub const fn bit(self, mask: u32) -> u8 {
        csr::bit(self.0, mask)
    }
}

impl CardStatus {
    /// The status after a reset.
    pub const RESET: CardStatus = CardStatus(csr::READY_FOR_DATA);

    #[inline]
    pub const fn from_raw(raw: u32) -> CardStatus {
        CardStatus(raw)
    }

    #[inline]
    pub const fn raw(self) -> u32 {
        self.0
    }

    #[inline]
    pub const fn any(self, mask: u32) -> bool {
        self.0 & mask != 0
    }

    #[inline]
    pub fn set(&mut self, mask: u32) {
        self.0 |= mask;
    }

    #[inline]
    pub fn clear(&mut self, mask: u32) {
        self.0 &= !mask;
    }

    #[inline]
    pub const fn locked(self) -> bool {
        self.any(csr::CARD_IS_LOCKED)
    }

    #[inline]
    pub fn set_locked(&mut self, locked: bool) {
        if locked {
            self.set(csr::CARD_IS_LOCKED);
        } else {
            self.clear(csr::CARD_IS_LOCKED);
        }
    }

    /// Record the state the card was in before a valid command.
    #[inline]
    pub fn set_current_state(&mut self, state: StateId) {
        let field = ((state as i8 as u32) << csr::CURRENT_STATE_SHIFT) & csr::CURRENT_STATE;
        self.0 = (self.0 & !csr::CURRENT_STATE) | field;
    }

    /// Clear the bits that describe the previous command, once a valid
    /// command has been answered.
    #[inline]
    pub fn clear_valid_command(&mut self) {
        self.clear(csr::CLASS_B);
    }

    /// Take the status for a response: returns it and clears the
    /// clear-on-read bits.
    #[inline]
    pub fn take(&mut self) -> StatusSnapshot {
        let snap = StatusSnapshot(self.0);
        self.clear(csr::CLASS_C);
        snap
    }

    /// Take the status for an R6 response, which only reports (and
    /// therefore only clears) some of the clear-on-read bits.
    #[inline]
    pub fn take_r6(&mut self) -> StatusSnapshot {
        let snap = StatusSnapshot(self.0);
        self.clear(csr::CLASS_C & 0x00c8_1fff);
        snap
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn take_clears_only_class_c() {
        let mut st = CardStatus::from_raw(
            csr::LOCK_UNLOCK_FAILED | csr::CARD_IS_LOCKED | csr::ILLEGAL_COMMAND,
        );
        let snap = st.take();
        assert_eq!(snap.bit(csr::LOCK_UNLOCK_FAILED), 1);
        assert!(!st.any(csr::LOCK_UNLOCK_FAILED));
        assert!(st.locked());
        assert!(st.any(csr::ILLEGAL_COMMAND));
    }

    #[test]
    fn current_state_field() {
        let mut st = CardStatus::RESET;
        st.set_current_state(StateId::SendingData);
        assert_eq!(
            (st.raw() & csr::CURRENT_STATE) >> csr::CURRENT_STATE_SHIFT,
            5
        );
        st.set_current_state(StateId::Inactive);
        assert_eq!(
            (st.raw() & csr::CURRENT_STATE) >> csr::CURRENT_STATE_SHIFT,
            0xf
        );
    }
}
