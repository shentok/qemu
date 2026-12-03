_bindgen_block_rs = rust.bindgen(
  args: bindgen_args_common + bindgen_args_data['block-sys'].split(),
  kwargs: bindgen_kwargs)
_block_sys_rs = cargo_ws.package('block-sys').library(
  structured_sources(['lib.rs', _bindgen_block_rs]))
cargo_ws.package('block-sys').override_dependency(declare_dependency(link_with: _block_sys_rs))

block_sys_rs = declare_dependency(link_with: [_block_sys_rs])
