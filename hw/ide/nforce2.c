/*
 * NVIDIA nForce2 IDE controller
 *
 * Only the legacy mode is implemented, where it behaves like a PIIX. The
 * vendor specific registers starting at 0x50 are storage without function.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/ide/nforce2.h"
#include "hw/ide/pci.h"
#include "hw/ide/piix.h"
#include "hw/pci/pci.h"

static void (*nforce2_ide_parent_realize)(PCIDevice *dev, Error **errp);

static void nforce2_ide_realize(PCIDevice *dev, Error **errp)
{
    ERRP_GUARD();

    nforce2_ide_parent_realize(dev, errp);
    if (*errp) {
        return;
    }

    /* legacy mode, bus master capable */
    pci_config_set_prog_interface(dev->config, 0x8a);
}

static void nforce2_ide_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    nforce2_ide_parent_realize = k->realize;
    k->realize = nforce2_ide_realize;
    k->vendor_id = PCI_VENDOR_ID_NVIDIA;
    k->device_id = 0x0065;
    k->revision = 0xa2;
    dc->desc = "nForce2 IDE controller";
    /* Reason: part of the southbridge, uses hardcoded I/O ports and IRQs */
    dc->user_creatable = false;
}

static const TypeInfo nforce2_ide_types[] = {
    {
        .name          = TYPE_NFORCE2_IDE,
        .parent        = TYPE_PIIX3_IDE,
        .class_init    = nforce2_ide_class_init,
    },
};

DEFINE_TYPES(nforce2_ide_types)
