/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Local experiment, not for upstream submission.
 *
 * C implementation of the virtio-gpu guest memory mapping helpers.
 *
 * Used when QEMU is built without the Rust QOM core.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/iov.h"
#include "qemu/log.h"
#include "standard-headers/linux/virtio_gpu.h"
#include "system/dma.h"
#include "virtio-gpu-mapping.h"

int virtio_gpu_mapping_from_virtqueue(const char *caller,
                                      AddressSpace *dma_as,
                                      const struct iovec *out_sg,
                                      unsigned int out_num,
                                      size_t offset, uint32_t nr_entries,
                                      uint64_t **addr, struct iovec **iov,
                                      uint32_t *niov)
{
    struct virtio_gpu_mem_entry *ents;
    size_t esize, s;
    int e, v;

    if (nr_entries > 16384) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: nr_entries is too big (%d > 16384)\n",
                      caller, nr_entries);
        return -1;
    }

    esize = sizeof(*ents) * nr_entries;
    ents = g_try_malloc(esize);
    if (!ents && esize) {
        return -1;
    }

    s = iov_to_buf(out_sg, out_num, offset, ents, esize);
    if (s != esize) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: command data size incorrect %zu vs %zu\n",
                      caller, s, esize);
        g_free(ents);
        return -1;
    }

    *iov = NULL;
    if (addr) {
        *addr = NULL;
    }

    for (e = 0, v = 0; e < nr_entries; e++) {
        uint64_t a = le64_to_cpu(ents[e].addr);
        uint32_t l = le32_to_cpu(ents[e].length);

        do {
            hwaddr len = l;
            void *map;

            map = dma_memory_map(dma_as, a, &len,
                                 DMA_DIRECTION_TO_DEVICE,
                                 MEMTXATTRS_UNSPECIFIED);
            if (!map) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "%s: failed to map MMIO memory for element %d\n",
                              caller, e);
                goto err;
            }

            if (!(v % 16)) {
                struct iovec *new_iov = g_try_renew(struct iovec, *iov,
                                                     v + 16);

                if (!new_iov) {
                    dma_memory_unmap(dma_as, map, len,
                                     DMA_DIRECTION_TO_DEVICE, len);
                    goto err;
                }
                *iov = new_iov;

                if (addr) {
                    uint64_t *new_addr =
                        g_try_renew(uint64_t, *addr, v + 16);

                    if (!new_addr) {
                        dma_memory_unmap(dma_as, map, len,
                                         DMA_DIRECTION_TO_DEVICE, len);
                        goto err;
                    }
                    *addr = new_addr;
                }
            }

            (*iov)[v].iov_base = map;
            (*iov)[v].iov_len = len;
            if (addr) {
                (*addr)[v] = a;
            }

            a += len;
            l -= len;
            v += 1;
        } while (l > 0);
    }

    *niov = v;
    g_free(ents);
    return 0;

err:
    virtio_gpu_mapping_iov_cleanup(dma_as, *iov, v);
    *iov = NULL;
    if (addr) {
        g_clear_pointer(addr, g_free);
    }
    g_free(ents);
    return -1;
}

void virtio_gpu_mapping_iov_cleanup(AddressSpace *dma_as,
                                    struct iovec *iov, uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        dma_memory_unmap(dma_as, iov[i].iov_base, iov[i].iov_len,
                         DMA_DIRECTION_TO_DEVICE, iov[i].iov_len);
    }
    g_free(iov);
}

void virtio_gpu_mapping_resource_cleanup(AddressSpace *dma_as,
                                         struct iovec *iov, uint32_t count,
                                         uint64_t *addrs)
{
    virtio_gpu_mapping_iov_cleanup(dma_as, iov, count);
    g_free(addrs);
}

bool virtio_gpu_mapping_restore(AddressSpace *dma_as, const uint64_t *addrs,
                                struct iovec *iov, uint32_t *count)
{
    uint32_t i;

    for (i = 0; i < *count; i++) {
        hwaddr len = iov[i].iov_len;

        iov[i].iov_base = dma_memory_map(dma_as, addrs[i], &len,
                                         DMA_DIRECTION_TO_DEVICE,
                                         MEMTXATTRS_UNSPECIFIED);
        if (!iov[i].iov_base || len != iov[i].iov_len) {
            if (iov[i].iov_base) {
                dma_memory_unmap(dma_as, iov[i].iov_base, len,
                                 DMA_DIRECTION_TO_DEVICE, 0);
            }
            *count = i;
            return false;
        }
    }
    return true;
}
