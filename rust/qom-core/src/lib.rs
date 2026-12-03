// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The QEMU Object Model, implemented in Rust.
//!
//! This crate keeps the type registry, initializes classes, creates and
//! finalizes objects and manages their properties, with the semantics of
//! `qom/object.c`.  The C structures (`Object`, `ObjectClass`,
//! `ObjectProperty`, `TypeInfo`) keep their layout, since C code reads
//! their fields and embeds them by value; what used to be private to
//! object.c (`TypeImpl`, the property tables) is Rust.
//!
//! Memory is managed through the reference count in the object header,
//! which C code shares through `object_ref()` and `object_unref()`.  Rust
//! code holds objects through [`Ref`] and embeds children with [`Child`].
//!
//! The functions mirror the C API with raw pointers, as C code calls them;
//! the C entry points themselves are exported separately.

#![allow(clippy::missing_safety_doc)]

pub mod cast;
pub mod object;
pub mod path;
pub mod property;
pub mod refs;
pub mod sys;
pub mod types;

pub use refs::{Child, IsObject, Ref};
pub use types::TypeDesc;

#[cfg(test)]
mod tests;
