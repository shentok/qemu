_sdcard_core_rs = cargo_ws.package('sdcard-core').library()
cargo_ws.package('sdcard-core').override_dependency(
  declare_dependency(link_with: _sdcard_core_rs))

rust.test('rust-sdcard-core-tests', _sdcard_core_rs,
          suite: ['unit', 'rust'])
