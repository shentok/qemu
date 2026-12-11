_virtio_gpu_device_bindings_inc_rs = rust.bindgen(
  args: bindgen_args_common + [
    '--allowlist-file',
      meson.project_source_root() / 'include/hw/display/edid.h',
    # edid_region_io() takes blocklisted memory-region types.
    '--blocklist-function', 'qemu_edid_region_io',
    '--allowlist-file',
      meson.project_source_root() / 'include/standard-headers/linux/virtio_gpu.h',
    '--blocklist-file',
      meson.project_source_root() /
      'include/(block\|chardev/|exec/|hw/core/|qemu/|qom/|system/).*',
  ],
  kwargs: bindgen_kwargs,
)

_virtio_gpu_device_sources = [
  'src/lib.rs',
  'src/bindings.rs',
  'src/device.rs',
  'src/udmabuf.rs',
  'src/ui.rs',
]
_virtio_gpu_device_rust_args = []
if virgl.found() and opengl.found()
  _virtio_gpu_device_sources += ['src/hostmem.rs', 'src/virgl.rs']
  _virtio_gpu_device_rust_args += ['--cfg', 'VIRGL']
endif

_libvirtio_gpu_device_rs = cargo_ws.package('virtio-gpu-device').library(
  structured_sources(
    _virtio_gpu_device_sources,
    {'.' : _virtio_gpu_device_bindings_inc_rs},
  ),
  rust_args: _virtio_gpu_device_rust_args,
)

rust_devices_ss.add(when: 'CONFIG_X_VIRTIO_GPU_RUST', if_true: [declare_dependency(
  link_whole: [_libvirtio_gpu_device_rs],
  variables: {'crate': 'virtio_gpu_device'},
)])
