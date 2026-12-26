/*
 * NVIDIA nForce2 SPP north bridge
 *
 * There is no public data sheet. The north bridge consists of the host bridge,
 * five memory controller functions and the AGP bridge. Their registers are
 * only storage so far.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/i386/apic.h"
#include "hw/i386/pc.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_host.h"
#include "hw/pci-host/nforce2.h"
#include "hw/pci-host/pam.h"
#include "migration/vmstate.h"
#include "qom/object.h"

#define TYPE_NFORCE2_HOST_FUNCTION  "nforce2-host-function"
#define TYPE_NFORCE2_HOST           "nforce2-host"
#define TYPE_NFORCE2_AGP_BRIDGE     "nforce2-agp-bridge"

#define NFORCE2_REVISION            0xc1

/* memory controller function 1 */
#define NFORCE2_MEM1_MRS            0xa0    /* DRAM mode register values */
#define NFORCE2_MEM1_MRS_END        0xc0
#define NFORCE2_MEM1_MRS_BUSY       0x80    /* in the top byte of each */
#define NFORCE2_MEM1_REFRESH_CMD    0xc4
#define NFORCE2_MEM1_CMD            0xc8
#define NFORCE2_MEM1_CMD_BUSY       0x01
/* memory controller function at 00:00.2, inferred from the BIOS */
#define NFORCE2_MEM4_CMD            0xb4
#define NFORCE2_MEM4_CMD_BUSY       0x03
#define NFORCE2_PCI_HOLE64_SIZE     (2 * GiB)

/* 16 KiB segments from 0xc0000 to 0xeffff, plus the BIOS segment */
#define NFORCE2_NUM_PAM             13


OBJECT_DECLARE_SIMPLE_TYPE(NForce2HostState, NFORCE2_PCI_HOST_BRIDGE)

struct NForce2HostState {
    PCIHostState parent_obj;

    PCIBus pci_bus;
    AddressSpace ram_as;
    AddressSpace pci_as;
    PAMMemoryRegion pam_regions[NFORCE2_NUM_PAM];
    MemoryRegion vga_window;
    MemoryRegion *system_memory;
    MemoryRegion *io_memory;
    MemoryRegion *pci_address_space;
    MemoryRegion *ram_memory;
    uint64_t below_4g_mem_size;
    uint64_t above_4g_mem_size;
    uint64_t pci_hole64_size;
};

static void nforce2_function_reset_hold(Object *obj, ResetType type)
{
    PCIDevice *d = PCI_DEVICE(obj);

    memset(d->config + PCI_CONFIG_HEADER_SIZE, 0,
           PCI_CONFIG_SPACE_SIZE - PCI_CONFIG_HEADER_SIZE);
}

/* Common part of the functions of device 0 */
static void nforce2_function_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_NVIDIA;
    k->revision = NFORCE2_REVISION;
    k->class_id = PCI_CLASS_MEMORY_RAM;
    rc->phases.hold = nforce2_function_reset_hold;
    dc->vmsd = &vmstate_pci_device;
    /* Reason: part of the chipset */
    dc->user_creatable = false;
    dc->hotpluggable = false;
}

static void nforce2_host_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->device_id = 0x01e0;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    dc->desc = "nForce2 host bridge";
}

static void nforce2_memctl_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->device_id = (uintptr_t)data;
    dc->desc = "nForce2 memory controller";
}

static void nforce2_memctl4_config_write(PCIDevice *d, uint32_t address,
                                         uint32_t val, int len)
{
    pci_default_write_config(d, address, val, len);

    /* commands complete immediately here, too */
    d->config[NFORCE2_MEM4_CMD] &= ~NFORCE2_MEM4_CMD_BUSY;
}

static void nforce2_memctl4_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    nforce2_memctl_class_init(klass, data);
    k->config_write = nforce2_memctl4_config_write;
}

static void nforce2_memctl1_config_write(PCIDevice *d, uint32_t address,
                                         uint32_t val, int len)
{
    int i;

    pci_default_write_config(d, address, val, len);

    /*
     * The BIOS sets these bits to send commands to the DRAM and waits for
     * them to clear. Commands complete immediately here.
     */
    d->config[NFORCE2_MEM1_REFRESH_CMD] &= ~NFORCE2_MEM1_CMD_BUSY;
    d->config[NFORCE2_MEM1_CMD] &= ~NFORCE2_MEM1_CMD_BUSY;
    for (i = NFORCE2_MEM1_MRS; i < NFORCE2_MEM1_MRS_END; i += 4) {
        d->config[i + 3] &= ~NFORCE2_MEM1_MRS_BUSY;
    }
}

static void nforce2_memctl1_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    nforce2_memctl_class_init(klass, data);
    k->config_write = nforce2_memctl1_config_write;
}

static void nforce2_agp_realize(PCIDevice *d, Error **errp)
{
    pci_bridge_map_irq(PCI_BRIDGE(d), "agp", pci_swizzle_map_irq_fn);
    pci_bridge_initfn(d, TYPE_PCI_BUS);
}

static void nforce2_agp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = nforce2_agp_realize;
    k->exit = pci_bridge_exitfn;
    k->config_write = pci_bridge_write_config;
    k->vendor_id = PCI_VENDOR_ID_NVIDIA;
    k->device_id = 0x01e8;
    k->revision = NFORCE2_REVISION;
    device_class_set_legacy_reset(dc, pci_bridge_reset);
    dc->vmsd = &vmstate_pci_device;
    dc->desc = "nForce2 AGP bridge";
    dc->user_creatable = false;
    dc->hotpluggable = false;
}

static void nforce2_pcihost_realize(DeviceState *dev, Error **errp)
{
    static const char *const memctls[] = {
        "nforce2-memctl1", "nforce2-memctl4", "nforce2-memctl3",
        "nforce2-memctl2", "nforce2-memctl5",
    };
    NForce2HostState *s = NFORCE2_PCI_HOST_BRIDGE(dev);
    PCIHostState *phb = PCI_HOST_BRIDGE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    PCIDevice *d;
    int i;

    memory_region_add_subregion(s->io_memory, 0xcf8, &phb->conf_mem);
    sysbus_init_ioports(sbd, 0xcf8, 4);
    memory_region_add_subregion(s->io_memory, 0xcfc, &phb->data_mem);
    sysbus_init_ioports(sbd, 0xcfc, 4);
    memory_region_set_flush_coalesced(&phb->data_mem);
    memory_region_add_coalescing(&phb->conf_mem, 0, 4);

    pc_pci_as_mapping_init(s->system_memory, s->pci_address_space);

    pci_root_bus_init(&s->pci_bus, sizeof(s->pci_bus), dev, NULL,
                      s->pci_address_space, s->io_memory, 0, TYPE_PCI_BUS);
    phb->bus = &s->pci_bus;

    d = pci_new_multifunction(PCI_DEVFN(0, 0), TYPE_NFORCE2_HOST);
    pci_realize_and_unref(d, phb->bus, &error_abort);
    for (i = 0; i < ARRAY_SIZE(memctls); i++) {
        pci_create_simple(phb->bus, PCI_DEVFN(0, i + 1), memctls[i]);
    }
    pci_create_simple(phb->bus, PCI_DEVFN(0x1e, 0), TYPE_NFORCE2_AGP_BRIDGE);

    /*
     * The legacy video window is forwarded to PCI. It is also where SMM
     * code usually lives, but the register controlling that is unknown.
     */
    memory_region_init_alias(&s->vga_window, OBJECT(dev), "nforce2-vga-window",
                             s->pci_address_space, 0xa0000, 0x20000);
    memory_region_add_subregion_overlap(s->system_memory, 0xa0000,
                                        &s->vga_window, 1);

    address_space_init(&s->ram_as, s->ram_memory, "ram");
    address_space_init(&s->pci_as, s->pci_address_space, "pci");

    /* what the fixed-range MTRRs of the CPU select between */
    object_property_add_const_link(qdev_get_machine(), "x86-dram",
                                   OBJECT(s->ram_memory));
    object_property_add_const_link(qdev_get_machine(), "x86-mmio",
                                   OBJECT(s->pci_address_space));

    /* All segments decode to PCI, which holds the flash, after reset */
    for (i = 0; i < NFORCE2_NUM_PAM - 1; i++) {
        init_pam(&s->pam_regions[i], OBJECT(dev), &s->ram_as, s->system_memory,
                 &s->pci_as, PAM_EXPAN_BASE + i * PAM_EXPAN_SIZE,
                 PAM_EXPAN_SIZE);
    }
    init_pam(&s->pam_regions[i], OBJECT(dev), &s->ram_as, s->system_memory,
             &s->pci_as, PAM_BIOS_BASE, PAM_BIOS_SIZE);
    for (i = 0; i < NFORCE2_NUM_PAM; i++) {
        pam_update(&s->pam_regions[i], 0);
    }
}

static void nforce2_pcihost_init(Object *obj)
{
    NForce2HostState *s = NFORCE2_PCI_HOST_BRIDGE(obj);
    PCIHostState *phb = PCI_HOST_BRIDGE(obj);

    memory_region_init_io(&phb->conf_mem, obj, &pci_host_conf_le_ops, phb,
                          "pci-conf-idx", 4);
    memory_region_init_io(&phb->data_mem, obj, &pci_host_data_le_ops, phb,
                          "pci-conf-data", 4);

    object_property_add_link(obj, PCI_HOST_PROP_RAM_MEM, TYPE_MEMORY_REGION,
                             (Object **)&s->ram_memory,
                             qdev_prop_allow_set_link_before_realize, 0);
    object_property_add_link(obj, PCI_HOST_PROP_PCI_MEM, TYPE_MEMORY_REGION,
                             (Object **)&s->pci_address_space,
                             qdev_prop_allow_set_link_before_realize, 0);
    object_property_add_link(obj, PCI_HOST_PROP_SYSTEM_MEM, TYPE_MEMORY_REGION,
                             (Object **)&s->system_memory,
                             qdev_prop_allow_set_link_before_realize, 0);
    object_property_add_link(obj, PCI_HOST_PROP_IO_MEM, TYPE_MEMORY_REGION,
                             (Object **)&s->io_memory,
                             qdev_prop_allow_set_link_before_realize, 0);
}

static const char *nforce2_pcihost_root_bus_path(PCIHostState *host_bridge,
                                                 PCIBus *rootbus)
{
    return "0000:00";
}

static const Property nforce2_pcihost_props[] = {
    DEFINE_PROP_SIZE(PCI_HOST_PROP_PCI_HOLE64_SIZE, NForce2HostState,
                     pci_hole64_size, NFORCE2_PCI_HOLE64_SIZE),
    DEFINE_PROP_SIZE(PCI_HOST_BELOW_4G_MEM_SIZE, NForce2HostState,
                     below_4g_mem_size, 0),
    DEFINE_PROP_SIZE(PCI_HOST_ABOVE_4G_MEM_SIZE, NForce2HostState,
                     above_4g_mem_size, 0),
};

static void nforce2_pcihost_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIHostBridgeClass *hc = PCI_HOST_BRIDGE_CLASS(klass);

    hc->root_bus_path = nforce2_pcihost_root_bus_path;
    dc->realize = nforce2_pcihost_realize;
    dc->fw_name = "pci";
    device_class_set_props(dc, nforce2_pcihost_props);
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    /* Reason: needs to be wired up by the PC board */
    dc->user_creatable = false;
}

#define NFORCE2_MEMCTL(name_, id_)                  \
    {                                               \
        .name          = name_,                     \
        .parent        = TYPE_NFORCE2_HOST_FUNCTION,\
        .class_init    = nforce2_memctl_class_init, \
        .class_data    = (void *)(uintptr_t)(id_),  \
    }

static const TypeInfo nforce2_pci_host_types[] = {
    {
        .name          = TYPE_NFORCE2_PCI_HOST_BRIDGE,
        .parent        = TYPE_PCI_HOST_BRIDGE,
        .instance_size = sizeof(NForce2HostState),
        .instance_init = nforce2_pcihost_init,
        .class_init    = nforce2_pcihost_class_init,
    }, {
        .name          = TYPE_NFORCE2_HOST_FUNCTION,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(PCIDevice),
        .class_init    = nforce2_function_class_init,
        .abstract      = true,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    }, {
        .name          = TYPE_NFORCE2_HOST,
        .parent        = TYPE_NFORCE2_HOST_FUNCTION,
        .class_init    = nforce2_host_class_init,
    },
    {
        .name          = "nforce2-memctl1",
        .parent        = TYPE_NFORCE2_HOST_FUNCTION,
        .class_init    = nforce2_memctl1_class_init,
        .class_data    = (void *)0x01eb,
    },
    {
        .name          = "nforce2-memctl4",
        .parent        = TYPE_NFORCE2_HOST_FUNCTION,
        .class_init    = nforce2_memctl4_class_init,
        .class_data    = (void *)0x01ee,
    },
    NFORCE2_MEMCTL("nforce2-memctl3", 0x01ed),
    NFORCE2_MEMCTL("nforce2-memctl2", 0x01ec),
    NFORCE2_MEMCTL("nforce2-memctl5", 0x01ef),
    {
        .name          = TYPE_NFORCE2_AGP_BRIDGE,
        .parent        = TYPE_PCI_BRIDGE,
        .class_init    = nforce2_agp_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(nforce2_pci_host_types)
