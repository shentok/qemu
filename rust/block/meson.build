_block_rs = cargo_ws.package('block').library()
cargo_ws.package('block').override_dependency(declare_dependency(link_with: _block_rs))

block_rs = declare_dependency(link_with: [_block_rs], dependencies: [qemuutil])
