// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! virtio-gpu guest memory mapping helpers.
//!
//! The device maps guest memory for resources and keeps the resulting
//! `iovec` array until the resource is destroyed.  This crate owns the
//! mapping logic: it validates the guest-supplied entry count, reads the
//! entries from the virtqueue, maps guest memory, and unmaps everything
//! again on every failure path.

pub mod mapping;
pub mod sys;
