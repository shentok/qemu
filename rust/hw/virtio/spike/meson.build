_libvirtio_spike_rs = cargo_ws.package('virtio-spike').library()

rust_devices_ss.add(when: 'CONFIG_X_VIRTIO_SPIKE_RUST', if_true: [declare_dependency(
  link_whole: [_libvirtio_spike_rs],
  variables: {'crate': 'virtio_spike'},
)])
