/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "qemu/osdep.h"
#include "hw/virtio/virtio-gpu.h"
#include "system/memory.h"
#include "qemu/mmap-alloc.h"
#include "qemu/units.h"

struct virtio_gpu_rust_hostmem {
    MemoryRegion *mr;
    uint64_t size;
    void *map;
    MemoryRegion background;
};

/*
 * Map the BAR memory and expose it as the background of the shared memory
 * region, like virtio_gpu_gl_device_realize() does for the C device.
 *
 * The region is never torn down, matching the C device: virtio-gpu is not
 * hotpluggable and memory regions may outlive the device.
 */
void *virtio_gpu_rust_hostmem_init(void *mr, uint64_t size)
{
    struct virtio_gpu_rust_hostmem *hm;

    hm = g_new0(struct virtio_gpu_rust_hostmem, 1);

    hm->mr = mr;
    hm->size = size;

#if !defined(CONFIG_WIN32)
    hm->map = qemu_ram_mmap(-1, size, qemu_real_host_page_size(), 0, 0);
    if (hm->map == MAP_FAILED) {
        g_free(hm);
        return NULL;
    }

    memory_region_init_ram_ptr(&hm->background, NULL, "hostmem-background",
                               size, hm->map);
    memory_region_add_subregion(hm->mr, 0, &hm->background);
#endif

    return hm;
}
