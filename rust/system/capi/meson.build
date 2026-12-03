# SPDX-License-Identifier: GPL-2.0-or-later
# The C API of parts of the system emulator in Rust, as one object that
# exports only that API.  It uses the memory API, so only system emulators
# link it.
if not rust_qom
  subdir_done()
endif

_system_capi = static_library('system_capi', 'lib.rs',
                              rust_abi: 'c',
                              rust_args: have_hmp ? ['--cfg', 'CONFIG_HMP'] : [],
                              dependencies: [hwcore_sys_rs, qom_rs, qom_sys_rs, system_sys_rs,
                                             util_sys_rs, dependency('glib-sys-0.21-rs')])

_system_capi_obj = custom_target('system-capi.o',
  input: _system_capi,
  output: 'system-capi.o',
  command: [find_program('../../../scripts/rust/localize-staticlib.sh'),
            find_program('objcopy'), '@OUTPUT@', '@INPUT@',
            'sysbus_*', 'foreach_dynamic_sysbus_device', 'qemu_machine_*',
            'current_machine',
            '--'] + meson.get_compiler('c').cmd_array())

# Linked as an object, as it registers its types from a constructor.
sysbus_core_objs = [_system_capi_obj]
