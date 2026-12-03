// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.
#![allow(
    dead_code,
    improper_ctypes_definitions,
    improper_ctypes,
    non_camel_case_types,
    non_snake_case,
    non_upper_case_globals,
    unnecessary_transmutes,
    unsafe_op_in_unsafe_fn,
    clippy::complexity,
    clippy::pedantic,
    clippy::restriction,
    clippy::style,
    clippy::missing_const_for_fn,
    clippy::ptr_offset_with_cast,
    clippy::useless_transmute,
    clippy::missing_safety_doc,
    clippy::too_many_arguments
)]

#[allow(unused_imports)]
use common::Zeroable;
#[allow(unused_imports)]
use glib_sys::{gboolean, gpointer, GSList};
#[allow(unused_imports)]
use qom_sys::{Object, ObjectClass};
#[allow(unused_imports)]
use util_sys::{AioContext, Error, QDict, QEMUClockType, QEMUTimer, QEMUTimerCB};

#[cfg(MESON)]
include!("bindings.inc.rs");

#[cfg(not(MESON))]
include!(concat!(env!("OUT_DIR"), "/bindings.inc.rs"));
