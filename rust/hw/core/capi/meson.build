# SPDX-License-Identifier: GPL-2.0-or-later
# The C API of qdev (bus.c and qdev.c) in Rust, as one object that exports
# only that API.  It refers to the rest of qdev, so it goes with hwcore.
if not rust_qom
  subdir_done()
endif

_hwcore_capi = static_library('hwcore_capi', 'lib.rs',
                              rust_abi: 'c',
                              dependencies: [hwcore_sys_rs, migration_sys_rs, qom_sys_rs, util_sys_rs,
                                            dependency('glib-sys-0.21-rs')])

_hwcore_capi_obj = custom_target('hwcore-capi.o',
  input: _hwcore_capi,
  output: 'hwcore-capi.o',
  command: [find_program('../../../../scripts/rust/localize-staticlib.sh'),
            find_program('objcopy'), '@OUTPUT@', '@INPUT@',
            'qbus_*', 'bus_cold_reset', 'bus_is_in_reset',
            'qdev_*', 'device_*', 'machine_get_container', 'phase_check',
            'phase_advance',
            '--'] + meson.get_compiler('c').cmd_array())

# Linked whole, as it registers its types from a constructor.
_hwcore_capi_lib = static_library('hwcore-capi', objects: _hwcore_capi_obj)
qdev_core = declare_dependency(link_whole: _hwcore_capi_lib)
hwcore = declare_dependency(dependencies: [hwcore, qdev_core])
