/*
 * Virtio GPU PCI Device
 *
 * Copyright Red Hat, Inc. 2013-2014
 *
 * Authors:
 *     Dave Airlie <airlied@redhat.com>
 *     Gerd Hoffmann <kraxel@redhat.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_VIRTIO_GPU_PCI_H
#define HW_VIRTIO_GPU_PCI_H

#include "hw/virtio/virtio-pci.h"
#include "hw/virtio/virtio-gpu.h"
#include "hw/pci/pci.h"
#include "qemu/error-report.h"
#include "qom/object.h"


/*
 * virtio-gpu-pci-base: This extends VirtioPCIProxy.
 */
#define TYPE_VIRTIO_GPU_PCI_BASE "virtio-gpu-pci-base"
OBJECT_DECLARE_SIMPLE_TYPE(VirtIOGPUPCIBase, VIRTIO_GPU_PCI_BASE)

struct VirtIOGPUPCIBase {
    VirtIOPCIProxy parent_obj;
    VirtIOGPUBase *vgpu;
    /* Shared memory region of a Rust backend; unused for the C device. */
    MemoryRegion hostmem;
};

/*
 * Set up BAR 4 for a Rust virtio-gpu backend and hand the region to it.
 *
 * Returns the size of the shared memory, or zero when the backend has no
 * hostmem property or it is disabled.
 */
static inline uint64_t virtio_gpu_pci_hostmem(VirtIOPCIProxy *vpci_dev,
                                              DeviceState *vdev,
                                              MemoryRegion *mr)
{
    uint64_t hostmem;

    if (!object_property_find(OBJECT(vdev), "hostmem")) {
        return 0;
    }
    hostmem = object_property_get_uint(OBJECT(vdev), "hostmem", NULL);
    if (!hostmem) {
        return 0;
    }

    memory_region_init(mr, OBJECT(vpci_dev), "virtio-gpu-hostmem", hostmem);
    pci_register_bar(&vpci_dev->pci_dev, 4,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_PREFETCH |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, mr);
    virtio_pci_add_shm_cap(vpci_dev, 4, 0, hostmem,
                           VIRTIO_GPU_SHM_ID_HOST_VISIBLE);
    object_property_set_uint(OBJECT(vdev), "hostmem-mr", (uintptr_t)mr,
                             &error_abort);
    return hostmem;
}

/* to share between PCI and VGA */
#define DEFINE_VIRTIO_GPU_PCI_PROPERTIES(_state)                \
    DEFINE_PROP_BIT("ioeventfd", _state, flags,                 \
                    VIRTIO_PCI_FLAG_USE_IOEVENTFD_BIT, false),  \
        DEFINE_PROP_UINT32("vectors", _state, nvectors, 3)

#endif /* HW_VIRTIO_GPU_PCI_H */
