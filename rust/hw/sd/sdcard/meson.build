_libsdcard_bindings_inc_rs = rust.bindgen(
  args: bindgen_args_common + [
    '--allowlist-file', meson.project_source_root() / 'include/hw/sd/sd.h',
    '--allowlist-function', 'qcrypto_hmac_(new|bytes|free|supports)',
    '--allowlist-var', 'QCRYPTO_HASH_ALGO_SHA256',
    '--blocklist-type',
      '(Object|ObjectClass|DeviceState|DeviceClass|BusState|BusClass|Error|BlockBackend|Property|PropertyInfo|VMStateDescription|ResettableClass|ResettablePhases|ResetType|Clock|.*QemuMutex.*|QemuOpts.*|QTAILQ.*|QLIST.*|QSLIST.*|TypeImpl|Type)',
  ],
  kwargs: bindgen_kwargs,
)

_libsdcard_rs = cargo_ws.package('sdcard').library(
  structured_sources(
    [
      'src/lib.rs',
      'src/bindings.rs',
      'src/device.rs',
      'src/migration.rs',
      'src/qom.rs',
      'src/sys.rs',
    ],
    {'.' : _libsdcard_bindings_inc_rs},
  ),
)

rust_devices_ss.add(when: 'CONFIG_X_SD_RUST', if_true: [declare_dependency(
  link_whole: [_libsdcard_rs],
  variables: {'crate': 'sdcard'},
)])
