/*
 * Virtio GPU udmabuf support for the Rust device
 *
 * The Rust device model owns the resources and the guest mappings, but the
 * udmabuf setup needs QEMU's RAM block bookkeeping, so it stays in C.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/virtio/virtio-gpu.h"

struct virtio_gpu_rust_udmabuf {
    struct virtio_gpu_simple_resource res;
};

bool virtio_gpu_rust_have_udmabuf(void)
{
    return virtio_gpu_have_udmabuf();
}

struct virtio_gpu_rust_udmabuf *
virtio_gpu_rust_udmabuf_map(struct iovec *iov, unsigned int iov_cnt,
                            uint64_t blob_size)
{
    struct virtio_gpu_rust_udmabuf *udmabuf;

    udmabuf = g_new0(struct virtio_gpu_rust_udmabuf, 1);
    udmabuf->res.iov = iov;
    udmabuf->res.iov_cnt = iov_cnt;
    udmabuf->res.blob_size = blob_size;
    udmabuf->res.dmabuf_fd = -1;

    if (!virtio_gpu_init_udmabuf(&udmabuf->res)) {
        g_free(udmabuf);
        return NULL;
    }

    return udmabuf;
}

void *virtio_gpu_rust_udmabuf_ptr(struct virtio_gpu_rust_udmabuf *udmabuf)
{
    return udmabuf->res.blob;
}

void virtio_gpu_rust_udmabuf_unmap(struct virtio_gpu_rust_udmabuf *udmabuf)
{
    virtio_gpu_fini_udmabuf(&udmabuf->res);
    g_free(udmabuf);
}
