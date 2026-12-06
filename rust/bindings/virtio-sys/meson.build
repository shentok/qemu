_bindgen_virtio_rs = rust.bindgen(
  args: bindgen_args_common + bindgen_args_data['virtio-sys'].split(),
  kwargs: bindgen_kwargs)

_virtio_sys_rs = cargo_ws.package('virtio-sys').library(
  structured_sources(['lib.rs', _bindgen_virtio_rs]))
cargo_ws.package('virtio-sys').override_dependency(declare_dependency(link_with: _virtio_sys_rs))

virtio_sys_rs = declare_dependency(link_with: [_virtio_sys_rs])
