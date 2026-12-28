/*
 * AGP bridge of a north bridge
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/resettable.h"
#include "hw/pci-bridge/agp_bridge.h"
#include "hw/pci/pci_bus.h"
#include "migration/vmstate.h"

#define AGP_VBE_PORTS_BASE  0x1ce
#define AGP_VBE_PORTS_SIZE  4

static void agp_bridge_update_vbe_ports(AGPBridgeState *s)
{
    PCIDevice *d = PCI_DEVICE(s);
    uint16_t cmd = pci_get_word(d->config + PCI_COMMAND);
    uint16_t ctl = pci_get_word(d->config + PCI_BRIDGE_CONTROL);

    memory_region_set_enabled(&s->vbe_ports, (cmd & PCI_COMMAND_IO) &&
                                             (ctl & PCI_BRIDGE_CTL_VGA));
}

static void agp_bridge_config_write(PCIDevice *d, uint32_t addr, uint32_t val,
                                    int len)
{
    pci_bridge_write_config(d, addr, val, len);
    agp_bridge_update_vbe_ports(AGP_BRIDGE(d));
}

static void agp_bridge_reset_hold(Object *obj, ResetType type)
{
    pci_bridge_reset(DEVICE(obj));
    agp_bridge_update_vbe_ports(AGP_BRIDGE(obj));
}

static int agp_bridge_post_load(void *opaque, int version_id)
{
    agp_bridge_update_vbe_ports(opaque);

    return 0;
}

static const VMStateDescription vmstate_agp_bridge = {
    .name = "agp-bridge",
    .version_id = 1,
    .minimum_version_id = 1,
    .priority = MIG_PRI_PCI_BUS,
    .post_load = agp_bridge_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj.parent_obj, AGPBridgeState),
        VMSTATE_END_OF_LIST()
    }
};

static void agp_bridge_realize(PCIDevice *d, Error **errp)
{
    AGPBridgeState *s = AGP_BRIDGE(d);
    PCIBridge *br = PCI_BRIDGE(d);

    pci_bridge_map_irq(br, "agp", pci_swizzle_map_irq_fn);
    pci_bridge_initfn(d, TYPE_PCI_BUS);

    memory_region_init_alias(&s->vbe_ports, OBJECT(d), "agp-vbe-ports",
                             &br->address_space_io, AGP_VBE_PORTS_BASE,
                             AGP_VBE_PORTS_SIZE);
    memory_region_set_enabled(&s->vbe_ports, false);
    memory_region_add_subregion_overlap(pci_address_space_io(d),
                                        AGP_VBE_PORTS_BASE, &s->vbe_ports, 1);
}

static void agp_bridge_exit(PCIDevice *d)
{
    memory_region_del_subregion(pci_address_space_io(d),
                                &AGP_BRIDGE(d)->vbe_ports);
    pci_bridge_exitfn(d);
}

static void agp_bridge_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    k->realize = agp_bridge_realize;
    k->exit = agp_bridge_exit;
    k->config_write = agp_bridge_config_write;
    rc->phases.hold = agp_bridge_reset_hold;
    dc->vmsd = &vmstate_agp_bridge;
    /* Reason: built into the north bridge */
    dc->user_creatable = false;
    dc->hotpluggable = false;
}

static const TypeInfo agp_bridge_types[] = {
    {
        .name          = TYPE_AGP_BRIDGE,
        .parent        = TYPE_PCI_BRIDGE,
        .instance_size = sizeof(AGPBridgeState),
        .class_init    = agp_bridge_class_init,
        .abstract      = true,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(agp_bridge_types)
