// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! SD / SPI-SD / eMMC card model, independent of QEMU.
//!
//! * [`state`]: the card state, a data-carrying enum (one source of truth
//!   for the protocol state and any transfer in flight).
//! * [`proto`]: `const` command tables with per-command state guards.
//! * [`card`]: dispatch, command handlers and the DAT-line data path.
//! * [`status`]: the card status register.
//! * [`host`]: the environment (storage, clock, tracing) as a trait.
//! * [`migrate`]: mapping to the `sd-card` migration stream.

pub mod card;
pub mod host;
pub mod migrate;
pub mod proto;
pub mod regs;
pub mod state;
pub mod status;

pub use card::{Card, Config, Rsp};
pub use host::{Host, Log, Trace};
pub use proto::Kind;
pub use state::{CardState, StateId};

#[cfg(test)]
mod tests;
