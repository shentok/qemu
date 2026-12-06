/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Local experiment, not for upstream submission.
 *
 * Internal interface between virtio-gpu and the guest memory mapping
 * helpers, which are implemented in Rust when built with Rust support.
 */

#ifndef HW_DISPLAY_VIRTIO_GPU_MAPPING_H
#define HW_DISPLAY_VIRTIO_GPU_MAPPING_H

#include "system/memory.h"
#include "qemu/iov.h"

int virtio_gpu_mapping_from_virtqueue(const char *caller,
                                      AddressSpace *dma_as,
                                      const struct iovec *out_sg,
                                      unsigned int out_num,
                                      size_t offset, uint32_t nr_entries,
                                      uint64_t **addr, struct iovec **iov,
                                      uint32_t *niov);

void virtio_gpu_mapping_iov_cleanup(AddressSpace *dma_as,
                                    struct iovec *iov, uint32_t count);

void virtio_gpu_mapping_resource_cleanup(AddressSpace *dma_as,
                                         struct iovec *iov, uint32_t count,
                                         uint64_t *addrs);

bool virtio_gpu_mapping_restore(AddressSpace *dma_as, const uint64_t *addrs,
                                struct iovec *iov, uint32_t *count);

#endif
