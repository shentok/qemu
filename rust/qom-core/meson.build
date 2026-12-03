_qom_core_rs = cargo_ws.package('qom-core').library()
cargo_ws.package('qom-core').override_dependency(
  declare_dependency(link_with: _qom_core_rs))

qom_core_rs = declare_dependency(link_with: [_qom_core_rs])

if rust_qom
  subdir('capi')
  # Every binary links qemuutil, and those that use QOM need its core.
  qemuutil = declare_dependency(dependencies: [qemuutil, qom_core])
endif

# The tests use the crate itself; qemuutil provides the visitors and
# Error, and the C helpers of QOM which use the exported core.
rust.test('rust-qom-core-tests', _qom_core_rs,
          dependencies: [qemuutil],
          suite: ['unit', 'rust'])
