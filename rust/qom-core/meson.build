_qom_core_rs = cargo_ws.package('qom-core').library()
cargo_ws.package('qom-core').override_dependency(
  declare_dependency(link_with: _qom_core_rs))

qom_core_rs = declare_dependency(link_with: [_qom_core_rs])

# The tests use the core alone; qemuutil provides the visitors and Error.
rust.test('rust-qom-core-tests', _qom_core_rs,
          dependencies: [qemuutil],
          suite: ['unit', 'rust'])
