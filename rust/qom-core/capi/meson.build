# SPDX-License-Identifier: GPL-2.0-or-later
# The C API of the QOM core, as one object that exports only that API.
_qom_core_capi = static_library('qom_core_capi', 'lib.rs',
                                rust_abi: 'c',
                                dependencies: [qom_core_rs])

_qom_core_obj = custom_target('qom-core.o',
  input: _qom_core_capi,
  output: 'qom-core.o',
  command: [find_program('../../../scripts/rust/localize-staticlib.sh'),
            find_program('objcopy'), '@OUTPUT@', '@INPUT@',
            'object_*', 'type_register_static*', 'module_object_class_by_name',
            'qom_root_destroy',
            '--'] + meson.get_compiler('c').cmd_array())

_qom_core_lib = static_library('qom-core', objects: _qom_core_obj)

# The libraries that the Rust standard library needs.
qom_core = declare_dependency(link_with: _qom_core_lib,
  link_args: ['-lgcc_s', '-lutil', '-lrt', '-lpthread', '-lm', '-ldl'])
