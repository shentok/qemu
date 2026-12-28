/*
 * AGP bridge of a north bridge
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_PCI_BRIDGE_AGP_BRIDGE_H
#define HW_PCI_BRIDGE_AGP_BRIDGE_H

#include "hw/pci/pci_bridge.h"
#include "qom/object.h"

/*
 * Abstract PCI-to-PCI bridge whose secondary bus is called "agp". In addition
 * to the VGA ports, it forwards the ports of the Bochs VBE interface. Real
 * hardware doesn't do this, but the VGA BIOSes of QEMU rely on these ports.
 */
#define TYPE_AGP_BRIDGE "agp-bridge"
OBJECT_DECLARE_SIMPLE_TYPE(AGPBridgeState, AGP_BRIDGE)

struct AGPBridgeState {
    PCIBridge parent_obj;

    MemoryRegion vbe_ports;
};

#endif
