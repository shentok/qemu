/*
 * QEMU PowerPC E500 embedded processors pci controller emulation
 *
 * Copyright (C) 2009 Freescale Semiconductor, Inc. All rights reserved.
 *
 * Author: Yu Liu,     <yu.liu@freescale.com>
 *
 * This file is derived from ppc4xx_pci.c,
 * the copyright for that material belongs to the original owners.
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of  the GNU General  Public License as published by
 * the Free Software Foundation;  either version 2 of the  License, or
 * (at your option) any later version.
 */

/*
 * The parallel PCI controllers of the PQ3 SoCs present a host bridge
 * function on their bus.  The PCIe controllers of the PQ3 and QorIQ SoCs
 * present themselves as a PCIe root port in root complex mode, with the
 * link partner on its secondary bus.  Both translate CPU accesses to the
 * bus and bus master accesses to memory through their address translation
 * and mapping unit (ATMU) windows, and map the CCSR into PCI memory space
 * through BAR0 of their own function (PCICSRBAR/PEXCSRBAR), where bus
 * masters reach the message registers of the interrupt controller.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-dt-interface.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pcie_port.h"
#include "hw/pci/pci_host.h"
#include "hw/pci-host/ppce500.h"
#include "qom/object.h"
#include "trace.h"

#include <libfdt.h>

#define PCIE500_CFGADDR       0x0
#define PCIE500_CFGDATA       0x4
#define PCIE500_CTRL_BASE     0x8
#define PCIE500_REG_BASE      0xC00
#define PCIE500_ALL_SIZE      0x1000
#define PCIE500_CTRL_SIZE     (PCIE500_REG_BASE - PCIE500_CTRL_BASE)
#define PCIE500_REG_SIZE      (PCIE500_ALL_SIZE - PCIE500_REG_BASE)

#define PCIE500_PCI_IOLEN     0x10000ULL

/* Controller registers, relative to the start of the block */
#define PCIE500_BLOCK_REV1              0xbf8
#define PCIE500_BLOCK_REV2              0xbfc
#define PCIE500_PEX_CSR0                0xf14

/* ATMU windows, relative to PCIE500_REG_BASE */
#define PPCE500_PCI_OW_END              (0xCA0 - PCIE500_REG_BASE)
#define PPCE500_PCI_IMSIW               (0xD00 - PCIE500_REG_BASE)
#define PPCE500_PCI_IW0                 (0xD80 - PCIE500_REG_BASE)
#define PPCE500_PCI_IW_END              (0xE00 - PCIE500_REG_BASE)
#define PPCE500_PCI_WIN_SIZE            0x20

#define PPCE500_PCI_GASKET_TIMR         (0xE20 - PCIE500_REG_BASE)

#define PCI_POTAR               0x0
#define PCI_POTEAR              0x4
#define PCI_POWBAR              0x8
#define PCI_POWAR               0x10

#define PCI_PITAR               0x0
#define PCI_PIWBAR              0x8
#define PCI_PIWBEAR             0xC
#define PCI_PIWAR               0x10

/*
 * Outbound window 0 is the default window, which translates what misses
 * the other windows.  Inbound windows are numbered as Linux does: window
 * 0 is at the lowest address.
 */
#define PPCE500_PCI_NR_POBS     5
#define PPCE500_PCI_NR_PIBS     4

#define PIWAR_EN                0x80000000      /* Enable */
#define PIWAR_PF                0x20000000      /* prefetch */
#define PIWAR_TGI_LOCAL         0x00f00000      /* target - local memory */
#define PIWAR_READ_SNOOP        0x00050000
#define PIWAR_WRITE_SNOOP       0x00005000
#define PIWAR_SZ_MASK           0x0000003f

/* Read transaction type of an outbound window: I/O or memory */
#define POWAR_RTT_MASK          0x000f0000
#define POWAR_RTT_IO            0x00080000

#define TYPE_PPC_E500_PCI_BRIDGE "e500-host-bridge"

struct  pci_outbound {
    uint32_t potar;
    uint32_t potear;
    uint32_t powbar;
    uint32_t powar;
    MemoryRegion mem;
};

struct pci_inbound {
    uint32_t pitar;
    uint32_t piwbar;
    uint32_t piwbear;
    uint32_t piwar;
    MemoryRegion mem;
};

#define TYPE_PPC_E500_PCI_HOST_BASE "e500-pci-host-base"
OBJECT_DECLARE_TYPE(PPCE500PCIState, PPCE500PCIClass, PPC_E500_PCI_HOST_BASE)

#define TYPE_PPC_E500_PCI_HOST_BRIDGE "e500-pcihost"
#define TYPE_PPC_E500_PCIE_HOST "e500-pciehost"
#define TYPE_PPC_E500_PCIE_ROOT "e500-pcie-root"
#define TYPE_PPC_E500_PCIE_ROOT_V3 "e500-pcie-root-v3"

struct PPCE500PCIState {
    PCIHostState parent_obj;

    /* The function of the controller itself: host bridge or root port */
    PCIDevice *function;
    MemoryRegion *ccsr;
    MemoryRegion csrbar;
    struct pci_outbound pob[PPCE500_PCI_NR_POBS];
    struct pci_inbound pib[PPCE500_PCI_NR_PIBS];
    struct pci_inbound pmit;
    uint32_t gasket_time;
    uint32_t ctrl[PCIE500_CTRL_SIZE / 4];
    qemu_irq irq[PCI_NUM_PINS];
    uint32_t irq_num[PCI_NUM_PINS];
    uint32_t first_slot;
    uint32_t first_pin_irq;
    AddressSpace bm_as;
    MemoryRegion bm;
    /* mmio maps */
    MemoryRegion container;
    MemoryRegion ctrlmem;
    MemoryRegion iomem;
    MemoryRegion pio;
    MemoryRegion busmem;
};

struct PPCE500PCIClass {
    PCIHostBridgeClass parent_class;

    /* Creates the function of the controller on the root bus */
    PCIDevice *(*create_function)(PPCE500PCIState *s, PCIBus *bus,
                                  Error **errp);
    const char *bus_type;
    /* IP block revision registers, 0 where unknown */
    uint32_t block_rev1;
    uint32_t block_rev2;
    /*
     * PEX control/status register 0, whose LTSSM field software checks for
     * the link of controllers of block revision 3.0 and later
     */
    uint32_t pex_csr0;
    /* The type of the root port of PCIe controllers */
    const char *root_type;
};

/* Controller registers, besides configuration access and the ATMU */

static uint64_t e500_pci_ctrl_read(void *opaque, hwaddr addr, unsigned size)
{
    PPCE500PCIState *s = opaque;
    PPCE500PCIClass *k = PPC_E500_PCI_HOST_BASE_GET_CLASS(s);
    hwaddr reg = addr + PCIE500_CTRL_BASE;
    uint32_t value;

    switch (reg) {
    case PCIE500_BLOCK_REV1:
        value = k->block_rev1;
        break;
    case PCIE500_BLOCK_REV2:
        value = k->block_rev2;
        break;
    default:
        value = s->ctrl[addr / 4];
        break;
    }

    trace_e500_pci_reg_read(reg, value);
    return value;
}

static void e500_pci_ctrl_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size)
{
    PPCE500PCIState *s = opaque;
    hwaddr reg = addr + PCIE500_CTRL_BASE;

    trace_e500_pci_reg_write(reg, value);

    if (reg != PCIE500_BLOCK_REV1 && reg != PCIE500_BLOCK_REV2) {
        s->ctrl[addr / 4] = value;
    }
}

static const MemoryRegionOps e500_pci_ctrl_ops = {
    .read = e500_pci_ctrl_read,
    .write = e500_pci_ctrl_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* ATMU */

static struct pci_inbound *e500_pci_inbound(PPCE500PCIState *pci, hwaddr win,
                                            int *idx)
{
    if (win == PPCE500_PCI_IMSIW) {
        *idx = -1;
        return &pci->pmit;
    }
    if (win >= PPCE500_PCI_IW0 && win < PPCE500_PCI_IW_END) {
        *idx = (win - PPCE500_PCI_IW0) / PPCE500_PCI_WIN_SIZE;
        return &pci->pib[*idx];
    }
    return NULL;
}

static uint64_t pci_reg_read4(void *opaque, hwaddr addr,
                              unsigned size)
{
    PPCE500PCIState *pci = opaque;
    PPCE500PCIClass *k = PPC_E500_PCI_HOST_BASE_GET_CLASS(pci);
    hwaddr win = addr & ~(hwaddr)(PPCE500_PCI_WIN_SIZE - 1);
    int idx;
    struct pci_inbound *pib = e500_pci_inbound(pci, win, &idx);
    uint32_t value = 0;

    if (win < PPCE500_PCI_OW_END) {
        idx = win / PPCE500_PCI_WIN_SIZE;
        switch (addr & 0x1F) {
        case PCI_POTAR:
            value = pci->pob[idx].potar;
            break;
        case PCI_POTEAR:
            value = pci->pob[idx].potear;
            break;
        case PCI_POWBAR:
            value = pci->pob[idx].powbar;
            break;
        case PCI_POWAR:
            value = pci->pob[idx].powar;
            break;
        default:
            break;
        }
    } else if (pib) {
        switch (addr & 0x1F) {
        case PCI_PITAR:
            value = pib->pitar;
            break;
        case PCI_PIWBAR:
            value = pib->piwbar;
            break;
        case PCI_PIWBEAR:
            value = pib->piwbear;
            break;
        case PCI_PIWAR:
            value = pib->piwar;
            break;
        default:
            break;
        }
    } else if (addr == PPCE500_PCI_GASKET_TIMR) {
        value = pci->gasket_time;
    } else if (addr + PCIE500_REG_BASE == PCIE500_PEX_CSR0) {
        value = k->pex_csr0;
    }

    trace_e500_pci_reg_read(addr + PCIE500_REG_BASE, value);
    return value;
}

/* DMA mapping */
static void e500_update_piw(PPCE500PCIState *pci, int idx)
{
    uint64_t tar = ((uint64_t)pci->pib[idx].pitar) << 12;
    uint64_t wbar = deposit64((uint64_t)pci->pib[idx].piwbar << 12, 44, 20,
                              pci->pib[idx].piwbear);
    uint64_t war = pci->pib[idx].piwar;
    uint64_t size = 2ULL << (war & PIWAR_SZ_MASK);
    MemoryRegion *address_space_mem = get_system_memory();
    MemoryRegion *mem = &pci->pib[idx].mem;
    MemoryRegion *bm = &pci->bm;
    char *name;

    if (memory_region_is_mapped(mem)) {
        /* Before we modify anything, unmap and destroy the region */
        memory_region_del_subregion(bm, mem);
        object_unparent(OBJECT(mem));
    }

    if (!(war & PIWAR_EN)) {
        /* Not enabled, nothing to do */
        return;
    }

    name = g_strdup_printf("PCI Inbound Window %d", idx);
    memory_region_init_alias(mem, OBJECT(pci), name, address_space_mem, tar,
                             size);
    memory_region_add_subregion_overlap(bm, wbar, mem, -1);
    g_free(name);

    trace_e500_pci_inbound_window(idx, wbar, tar, size);
}

/*
 * BAR mapping.  The read transaction type of a window tells whether it
 * reaches the I/O or the memory space of the bus.  The default window,
 * window 0, translates what misses all others and has no base address, so
 * it is not mapped.
 */
static void e500_update_pow(PPCE500PCIState *pci, int idx)
{
    uint64_t tar = deposit64((uint64_t)pci->pob[idx].potar << 12, 44, 20,
                             pci->pob[idx].potear);
    uint64_t wbar = ((uint64_t)pci->pob[idx].powbar) << 12;
    uint64_t war = pci->pob[idx].powar;
    uint64_t size = 2ULL << (war & PIWAR_SZ_MASK);
    bool io = (war & POWAR_RTT_MASK) == POWAR_RTT_IO;
    MemoryRegion *mem = &pci->pob[idx].mem;
    MemoryRegion *address_space_mem = get_system_memory();
    char *name;

    if (memory_region_is_mapped(mem)) {
        /* Before we modify anything, unmap and destroy the region */
        memory_region_del_subregion(address_space_mem, mem);
        object_unparent(OBJECT(mem));
    }

    if (idx == 0 || !(war & PIWAR_EN)) {
        /* Not enabled, nothing to do */
        return;
    }

    name = g_strdup_printf("PCI Outbound Window %d", idx);
    memory_region_init_alias(mem, OBJECT(pci), name,
                             io ? &pci->pio : &pci->busmem, tar, size);
    memory_region_add_subregion(address_space_mem, wbar, mem);
    g_free(name);

    trace_e500_pci_outbound_window(idx, wbar, tar, size, io);
}

static void pci_reg_write4(void *opaque, hwaddr addr,
                           uint64_t value, unsigned size)
{
    PPCE500PCIState *pci = opaque;
    hwaddr win = addr & ~(hwaddr)(PPCE500_PCI_WIN_SIZE - 1);
    int idx;
    struct pci_inbound *pib = e500_pci_inbound(pci, win, &idx);

    trace_e500_pci_reg_write(addr + PCIE500_REG_BASE, value);

    if (win < PPCE500_PCI_OW_END) {
        idx = win / PPCE500_PCI_WIN_SIZE;
        switch (addr & 0x1F) {
        case PCI_POTAR:
            pci->pob[idx].potar = value;
            break;
        case PCI_POTEAR:
            pci->pob[idx].potear = value;
            break;
        case PCI_POWBAR:
            pci->pob[idx].powbar = value;
            break;
        case PCI_POWAR:
            pci->pob[idx].powar = value;
            break;
        default:
            return;
        }
        e500_update_pow(pci, idx);
    } else if (pib) {
        switch (addr & 0x1F) {
        case PCI_PITAR:
            pib->pitar = value;
            break;
        case PCI_PIWBAR:
            pib->piwbar = value;
            break;
        case PCI_PIWBEAR:
            pib->piwbear = value;
            break;
        case PCI_PIWAR:
            pib->piwar = value;
            break;
        default:
            return;
        }
        /* The inbound MSI window is kept as plain storage */
        if (idx >= 0) {
            e500_update_piw(pci, idx);
        }
    } else if (addr == PPCE500_PCI_GASKET_TIMR) {
        pci->gasket_time = value;
    }
}

static const MemoryRegionOps e500_pci_reg_ops = {
    .read = pci_reg_read4,
    .write = pci_reg_write4,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* INTx */

static int mpc85xx_pci_map_irq(PCIDevice *pci_dev, int pin)
{
    return ppce500_pci_map_irq_slot(PCI_SLOT(pci_dev->devfn), pin);
}

static void mpc85xx_pci_set_irq(void *opaque, int pin, int level)
{
    PPCE500PCIState *s = opaque;

    trace_e500_pci_set_irq(pin, level);
    qemu_set_irq(s->irq[pin], level);
}

static PCIINTxRoute e500_route_intx_pin_to_irq(void *opaque, int pin)
{
    PCIINTxRoute route;
    PPCE500PCIState *s = opaque;

    route.mode = PCI_INTX_ENABLED;
    route.irq = s->irq_num[pin];

    return route;
}

static const VMStateDescription vmstate_pci_outbound = {
    .name = "pci_outbound",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(potar, struct pci_outbound),
        VMSTATE_UINT32(potear, struct pci_outbound),
        VMSTATE_UINT32(powbar, struct pci_outbound),
        VMSTATE_UINT32(powar, struct pci_outbound),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_pci_inbound = {
    .name = "pci_inbound",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(pitar, struct pci_inbound),
        VMSTATE_UINT32(piwbar, struct pci_inbound),
        VMSTATE_UINT32(piwbear, struct pci_inbound),
        VMSTATE_UINT32(piwar, struct pci_inbound),
        VMSTATE_END_OF_LIST()
    }
};

static int e500_pci_post_load(void *opaque, int version_id)
{
    PPCE500PCIState *s = opaque;

    for (int i = 0; i < PPCE500_PCI_NR_POBS; i++) {
        e500_update_pow(s, i);
    }
    for (int i = 0; i < PPCE500_PCI_NR_PIBS; i++) {
        e500_update_piw(s, i);
    }
    return 0;
}

static const VMStateDescription vmstate_ppce500_pci = {
    .name = "ppce500_pci",
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = e500_pci_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(pob, PPCE500PCIState, PPCE500_PCI_NR_POBS, 1,
                             vmstate_pci_outbound, struct pci_outbound),
        VMSTATE_STRUCT_ARRAY(pib, PPCE500PCIState, PPCE500_PCI_NR_PIBS, 1,
                             vmstate_pci_inbound, struct pci_inbound),
        VMSTATE_STRUCT(pmit, PPCE500PCIState, 1, vmstate_pci_inbound,
                       struct pci_inbound),
        VMSTATE_UINT32(gasket_time, PPCE500PCIState),
        VMSTATE_UINT32_ARRAY(ctrl, PPCE500PCIState, PCIE500_CTRL_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * BAR0 of the controller's own function maps the CCSR into PCI memory
 * space (PCICSRBAR, or PEXCSRBAR on the PCIe controllers), where bus
 * masters reach e.g. the message registers of the interrupt controller.
 * It is a 32 bit memory BAR, which software places right below 4 GiB.
 * QEMU's PCI core refuses to map 32 bit BARs that reach the top of the
 * address space, so map the window here whenever the BAR or the memory
 * enable of the function change.
 */
static void e500_pcihost_init_csrbar(PPCE500PCIState *s)
{
    uint64_t size = memory_region_size(s->ccsr);

    memory_region_init_alias(&s->csrbar, OBJECT(s), "e500-pci-csrbar",
                             s->ccsr, 0, size);
    pci_set_long(s->function->wmask + PCI_BASE_ADDRESS_0, ~(size - 1));
    pci_set_long(s->function->config + PCI_BASE_ADDRESS_0, 0);
}

static void e500_pcihost_update_csrbar(PPCE500PCIState *s)
{
    PCIDevice *d = s->function;
    uint32_t bar;
    bool enabled;

    if (!d || !s->ccsr) {
        return;
    }

    bar = pci_get_long(d->config + PCI_BASE_ADDRESS_0) &
          PCI_BASE_ADDRESS_MEM_MASK;
    enabled = (pci_get_word(d->config + PCI_COMMAND) & PCI_COMMAND_MEMORY) &&
              bar;

    if (memory_region_is_mapped(&s->csrbar)) {
        if (enabled && s->csrbar.addr == bar) {
            return;
        }
        memory_region_del_subregion(&s->busmem, &s->csrbar);
    }
    if (enabled) {
        memory_region_add_subregion_overlap(&s->busmem, bar, &s->csrbar, 1);
    }
}

/* Config space writes to the function of the controller */
static void e500_pci_function_config_write(PCIDevice *d, uint32_t addr,
                                           uint32_t val, int len)
{
    PPCE500PCIState *s = PPC_E500_PCI_HOST_BASE(pci_get_bus(d)->qbus.parent);

    if (ranges_overlap(addr, len, PCI_COMMAND, 2) ||
        ranges_overlap(addr, len, PCI_BASE_ADDRESS_0, 4)) {
        e500_pcihost_update_csrbar(s);
    }
}

static void e500_pcihost_reset_hold(Object *obj, ResetType type)
{
    /* The function, a child, has been reset already */
    e500_pcihost_update_csrbar(PPC_E500_PCI_HOST_BASE(obj));
}

static void e500_pcihost_handle_device_tree_node_pre(DeviceState *dev, int node,
                                                     QDevFdtContext *context)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    int num_ranges = qemu_fdt_get_num_ranges(context->fdt, node);

    /* The windows the node describes are those of the ATMU */
    for (int i = 0; i < num_ranges; i++) {
        sysbus_init_mmio(sbd, NULL);
    }
}

/* The controller sits in the CCSR, which it maps through BAR0 */
static void e500_pcihost_handle_device_tree_node_post(DeviceState *dev, int node,
                                                      QDevFdtContext *context)
{
    PPCE500PCIState *s = PPC_E500_PCI_HOST_BASE(dev);

    s->ccsr = s->container.container;
    e500_pcihost_init_csrbar(s);
}

/*
 * Device trees route INTA to INTD through the interrupt-map of the node
 * below the controller.  The controller's own interrupt, which "interrupts"
 * describes, reports its errors, which are not modelled.  Wire the lines
 * once all devices exist, since the interrupt controller may be created
 * after the controller.
 */
static bool e500_pcihost_wire_interrupts(DeviceState *dev, int node,
                                         QDevFdtContext *context)
{
    PPCE500PCIState *s = PPC_E500_PCI_HOST_BASE(dev);
    const void *fdt = context->fdt;
    const fdt32_t *map;
    int root, len, entry, pic_node, pic_cells;
    DeviceState *pic;

    fdt_for_each_subnode(root, fdt, node) {
        if (fdt_getprop(fdt, root, "interrupt-map", NULL)) {
            break;
        }
    }
    if (root < 0) {
        qemu_log_mask(LOG_UNIMP, "%s: no interrupt-map, INTx not wired\n",
                      fdt_get_name(fdt, node, NULL));
        return true;
    }

    map = fdt_getprop(fdt, root, "interrupt-map", &len);
    len /= sizeof(fdt32_t);
    for (int i = 0; i + 5 <= len; i += entry) {
        uint32_t pin = fdt32_to_cpu(map[i + 3]);
        uint32_t irq;

        pic_node = fdt_node_offset_by_phandle(fdt, fdt32_to_cpu(map[i + 4]));
        pic_cells = qdev_fdt_get_cells(fdt, pic_node, "#interrupt-cells");
        if (pic_cells < 1) {
            break;
        }
        entry = 5 + pic_cells;
        if (i + entry > len) {
            break;
        }

        pic = qdev_fdt_find_device(context, pic_node);
        irq = fdt32_to_cpu(map[i + 5]);
        if (pic && pin >= 1 && pin <= PCI_NUM_PINS) {
            sysbus_connect_irq(SYS_BUS_DEVICE(s), pin - 1,
                               qdev_get_gpio_in(pic, irq));
            s->irq_num[pin - 1] = irq;
        }
    }

    return true;
}

static AddressSpace *e500_pcihost_set_iommu(PCIBus *bus, void *opaque,
                                            int devfn)
{
    PPCE500PCIState *s = opaque;

    return &s->bm_as;
}

static const PCIIOMMUOps ppce500_iommu_ops = {
    .get_address_space = e500_pcihost_set_iommu,
};

/*
 * The PCIe controllers extend CFG_ADDR by the upper register bits 11:8 in
 * bits 27:24, through which software reaches the extended configuration
 * space, e.g. the controller's own PCIe registers in the configuration
 * space of the root complex.
 */
#define PCIE500_CFG_ENABLE      (1U << 31)
#define PCIE500_CFG_EXT_REG     0x0f000000

static PCIDevice *e500_pci_config_device(PCIHostState *h, uint32_t config_reg,
                                         uint32_t *offset)
{
    *offset = (config_reg & PCIE500_CFG_EXT_REG) >> 16 | (config_reg & 0xfc);

    if (!(config_reg & PCIE500_CFG_ENABLE)) {
        return NULL;
    }

    return pci_find_device(h->bus, extract32(config_reg, 16, 8),
                           extract32(config_reg, 8, 8));
}

static uint64_t e500_pci_data_read(void *opaque, hwaddr addr, unsigned len)
{
    PCIHostState *h = opaque;
    uint32_t offset;
    PCIDevice *d = e500_pci_config_device(h, h->config_reg, &offset);

    if (!d) {
        return ~0ULL;
    }

    return pci_host_config_read_common(d, offset | (addr & 3),
                                       pci_config_size(d), len);
}

static void e500_pci_data_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned len)
{
    PCIHostState *h = opaque;
    uint32_t offset;
    PCIDevice *d = e500_pci_config_device(h, h->config_reg, &offset);

    if (d) {
        pci_host_config_write_common(d, offset | (addr & 3),
                                     pci_config_size(d), value, len);
    }
}

static const MemoryRegionOps e500_pci_data_ops = {
    .read = e500_pci_data_read,
    .write = e500_pci_data_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void e500_pcihost_realize(DeviceState *dev, Error **errp)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    PCIHostState *h = PCI_HOST_BRIDGE(dev);
    PPCE500PCIState *s = PPC_E500_PCI_HOST_BASE(dev);
    PPCE500PCIClass *k = PPC_E500_PCI_HOST_BASE_GET_CLASS(dev);
    PCIBus *b;
    int i;

    for (i = 0; i < ARRAY_SIZE(s->irq); i++) {
        sysbus_init_irq(sbd, &s->irq[i]);
    }

    for (i = 0; i < PCI_NUM_PINS; i++) {
        s->irq_num[i] = s->first_pin_irq + i;
    }

    memory_region_init(&s->pio, OBJECT(s), "pci-pio", PCIE500_PCI_IOLEN);
    memory_region_init(&s->busmem, OBJECT(s), "pci bus memory", UINT64_MAX);

    b = pci_register_root_bus(dev, NULL, mpc85xx_pci_set_irq,
                              mpc85xx_pci_map_irq, s, &s->busmem, &s->pio,
                              PCI_DEVFN(s->first_slot, 0), 4, k->bus_type);
    h->bus = b;

    /* Set up PCI view of memory */
    memory_region_init(&s->bm, OBJECT(s), "bm-e500", UINT64_MAX);
    memory_region_add_subregion(&s->bm, 0x0, &s->busmem);
    address_space_init(&s->bm_as, &s->bm, "pci-bm");
    pci_setup_iommu(b, &ppce500_iommu_ops, s);

    s->function = k->create_function(s, b, errp);
    if (!s->function) {
        return;
    }

    /* Without a device tree, the machine tells where the CCSR is */
    if (s->ccsr) {
        e500_pcihost_init_csrbar(s);
    }

    memory_region_init(&s->container, OBJECT(h), "pci-container", PCIE500_ALL_SIZE);
    memory_region_init_io(&h->conf_mem, OBJECT(h), &pci_host_conf_be_ops, h,
                          "pci-conf-idx", 4);
    memory_region_init_io(&h->data_mem, OBJECT(h), &e500_pci_data_ops, h,
                          "pci-conf-data", 4);
    memory_region_init_io(&s->ctrlmem, OBJECT(s), &e500_pci_ctrl_ops, s,
                          "pci.ctrl", PCIE500_CTRL_SIZE);
    memory_region_init_io(&s->iomem, OBJECT(s), &e500_pci_reg_ops, s,
                          "pci.reg", PCIE500_REG_SIZE);
    memory_region_add_subregion(&s->container, PCIE500_CFGADDR, &h->conf_mem);
    memory_region_add_subregion(&s->container, PCIE500_CFGDATA, &h->data_mem);
    memory_region_add_subregion(&s->container, PCIE500_CTRL_BASE, &s->ctrlmem);
    memory_region_add_subregion(&s->container, PCIE500_REG_BASE, &s->iomem);
    sysbus_init_mmio(sbd, &s->container);
    pci_bus_set_route_irq_fn(b, e500_route_intx_pin_to_irq);
}

static void e500_pcihost_base_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    DeviceDeviceTreeIfClass *dt = DEVICE_DT_IF_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = e500_pcihost_reset_hold;
    dt->handle_device_tree_node_pre = e500_pcihost_handle_device_tree_node_pre;
    dt->handle_device_tree_node_post = e500_pcihost_handle_device_tree_node_post;
    dt->wire_interrupts = e500_pcihost_wire_interrupts;
    dc->realize = e500_pcihost_realize;
    dc->vmsd = &vmstate_ppce500_pci;
}

/* Parallel PCI: the host bridge function */

static void e500_host_bridge_config_write(PCIDevice *d, uint32_t addr,
                                          uint32_t val, int len)
{
    pci_default_write_config(d, addr, val, len);
    e500_pci_function_config_write(d, addr, val, len);
}

static void e500_host_bridge_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_FREESCALE;
    k->device_id = PCI_DEVICE_ID_MPC8533E;
    k->class_id = PCI_CLASS_PROCESSOR_POWERPC;
    k->config_write = e500_host_bridge_config_write;
    dc->desc = "Host bridge";
    /*
     * PCI-facing part of the host bridge, not usable without the
     * host-facing part, which can't be device_add'ed, yet.
     */
    dc->user_creatable = false;
}

static PCIDevice *e500_pci_create_function(PPCE500PCIState *s, PCIBus *bus,
                                           Error **errp)
{
    PCIDevice *d = pci_new(PCI_DEVFN(0, 0), TYPE_PPC_E500_PCI_BRIDGE);

    return pci_realize_and_unref(d, bus, errp) ? d : NULL;
}

static const Property e500_pci_properties[] = {
    DEFINE_PROP_UINT32("first_slot", PPCE500PCIState, first_slot, 0x11),
    DEFINE_PROP_UINT32("first_pin_irq", PPCE500PCIState, first_pin_irq, 0x1),
    DEFINE_PROP_LINK("ccsr", PPCE500PCIState, ccsr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void e500_pcihost_class_init(ObjectClass *klass, const void *data)
{
    PPCE500PCIClass *k = PPC_E500_PCI_HOST_BASE_CLASS(klass);

    k->create_function = e500_pci_create_function;
    k->bus_type = TYPE_PCI_BUS;
    device_class_set_props(DEVICE_CLASS(klass), e500_pci_properties);
}

/* PCIe: the root port */

/*
 * The LTSSM state register of the controller, in the configuration space
 * of the root complex.  Software considers the link of controllers before
 * block revision 3.0 down unless it reports L0.
 */
#define E500_PCIE_ROOT_EXP_OFFSET   0x4c
#define E500_PCIE_ROOT_V3_EXP_OFFSET 0x70
#define E500_PCIE_ROOT_AER_OFFSET   0x100
#define E500_PCIE_ROOT_LTSSM        0x404
#define E500_PCIE_ROOT_LTSSM_L0     0x16

static void e500_pcie_root_realize(DeviceState *dev, Error **errp)
{
    PCIERootPortClass *rpc = PCIE_ROOT_PORT_GET_CLASS(dev);
    PCIDevice *d = PCI_DEVICE(dev);
    Error *local_err = NULL;

    rpc->parent_realize(dev, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        return;
    }

    pci_set_long(d->config + E500_PCIE_ROOT_LTSSM, E500_PCIE_ROOT_LTSSM_L0);
}

static void (*e500_pcie_root_parent_config_write)(PCIDevice *d, uint32_t addr,
                                                  uint32_t val, int len);

static void e500_pcie_root_config_write(PCIDevice *d, uint32_t addr,
                                        uint32_t val, int len)
{
    e500_pcie_root_parent_config_write(d, addr, val, len);
    e500_pci_function_config_write(d, addr, val, len);
}

static void e500_pcie_root_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    PCIERootPortClass *rpc = PCIE_ROOT_PORT_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_FREESCALE;
    k->device_id = PCI_DEVICE_ID_MPC8533E;
    k->revision = 0;
    e500_pcie_root_parent_config_write = k->config_write;
    k->config_write = e500_pcie_root_config_write;
    device_class_set_parent_realize(dc, e500_pcie_root_realize,
                                    &rpc->parent_realize);
    rpc->exp_offset = E500_PCIE_ROOT_EXP_OFFSET;
    rpc->aer_offset = E500_PCIE_ROOT_AER_OFFSET;
    dc->desc = "Freescale PCIe root complex";
    dc->user_creatable = false;
}

/* Controllers of block revision 3.0 moved the PCIe capability */
static void e500_pcie_root_v3_class_init(ObjectClass *klass, const void *data)
{
    PCIERootPortClass *rpc = PCIE_ROOT_PORT_CLASS(klass);

    rpc->exp_offset = E500_PCIE_ROOT_V3_EXP_OFFSET;
}

/*
 * The root port sits alone on the root bus.  Devices plug into its
 * secondary bus, named after the controller, e.g. pcie.ffe240000.1.  Each
 * root port takes a slot of its own in the PCIe chassis; none is a hotplug
 * controller.
 */
static PCIDevice *e500_pcie_create_function(PPCE500PCIState *s, PCIBus *bus,
                                            Error **errp)
{
    static uint16_t next_slot;
    DeviceState *dev = DEVICE(s);
    PPCE500PCIClass *k = PPC_E500_PCI_HOST_BASE_GET_CLASS(s);
    PCIDevice *root = pci_new(PCI_DEVFN(0, 0),
                              k->root_type ?: TYPE_PPC_E500_PCIE_ROOT);

    PCI_BRIDGE(root)->bus_name =
        g_strdup_printf("%s.1", dev->id ? dev->id : "pcie");
    qdev_prop_set_uint16(DEVICE(root), "slot", next_slot++);
    qdev_prop_set_bit(DEVICE(root), "hotplug", false);
    if (!pci_realize_and_unref(root, bus, errp)) {
        return NULL;
    }

    qbus_mark_full(BUS(bus));
    return root;
}

static void e500_pciehost_class_init(ObjectClass *klass, const void *data)
{
    PPCE500PCIClass *k = PPC_E500_PCI_HOST_BASE_CLASS(klass);

    k->create_function = e500_pcie_create_function;
    k->bus_type = TYPE_PCIE_BUS;
}

/* The QorIQ PCIe controllers of IP block revision 2.4 */
static void e500_qoriq_pcie_v24_class_init(ObjectClass *klass,
                                           const void *data)
{
    PPCE500PCIClass *k = PPC_E500_PCI_HOST_BASE_CLASS(klass);

    k->block_rev1 = 0x02080204;
}

/*
 * Those of IP block revision 3.0, which report the state of the link in
 * PEX_CSR0 rather than in the configuration space of the root complex,
 * and whose root complex has its PCIe capability at a different offset.
 * The link is always up, in state L0.
 */
#define E500_PCIE_V30_PEX_CSR0_LTSSM_L0 (0x11 << 2)

static void e500_qoriq_pcie_v30_class_init(ObjectClass *klass,
                                           const void *data)
{
    PPCE500PCIClass *k = PPC_E500_PCI_HOST_BASE_CLASS(klass);

    k->block_rev1 = 0x02080300;
    k->pex_csr0 = E500_PCIE_V30_PEX_CSR0_LTSSM_L0;
    k->root_type = TYPE_PPC_E500_PCIE_ROOT_V3;
}

static const TypeInfo e500_pci_types[] = {
    {
        .name          = TYPE_PPC_E500_PCIE_ROOT,
        .parent        = TYPE_PCIE_ROOT_PORT,
        .class_init    = e500_pcie_root_class_init,
    },
    {
        .name          = TYPE_PPC_E500_PCIE_ROOT_V3,
        .parent        = TYPE_PPC_E500_PCIE_ROOT,
        .class_init    = e500_pcie_root_v3_class_init,
    },
    {
        .name          = TYPE_PPC_E500_PCI_BRIDGE,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(PCIDevice),
        .class_init    = e500_host_bridge_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
    {
        .name          = TYPE_PPC_E500_PCI_HOST_BASE,
        .parent        = TYPE_PCI_HOST_BRIDGE,
        .instance_size = sizeof(PPCE500PCIState),
        .class_size    = sizeof(PPCE500PCIClass),
        .class_init    = e500_pcihost_base_class_init,
        .abstract      = true,
        .interfaces    = (InterfaceInfo[]) {
            { TYPE_DEVICE_DT_IF },
            { },
        },
    },
    {
        .name          = TYPE_PPC_E500_PCI_HOST_BRIDGE,
        .parent        = TYPE_PPC_E500_PCI_HOST_BASE,
        .class_init    = e500_pcihost_class_init,
    },
    {
        .name          = TYPE_PPC_E500_PCIE_HOST,
        .parent        = TYPE_PPC_E500_PCI_HOST_BASE,
        .class_init    = e500_pciehost_class_init,
    },
    {
        .name          = "fsl,mpc8540-pci",
        .parent        = TYPE_PPC_E500_PCI_HOST_BRIDGE,
    },
    {
        .name          = "fsl,mpc8548-pcie",
        .parent        = TYPE_PPC_E500_PCIE_HOST,
    },
    {
        /*
         * The QorIQ PCIe controllers keep the configuration access and
         * ATMU registers of the PQ3 controllers.
         */
        .name          = "fsl,qoriq-pcie-v2.4",
        .parent        = TYPE_PPC_E500_PCIE_HOST,
        .class_init    = e500_qoriq_pcie_v24_class_init,
    },
    {
        .name          = "fsl,qoriq-pcie-v3.0",
        .parent        = TYPE_PPC_E500_PCIE_HOST,
        .class_init    = e500_qoriq_pcie_v30_class_init,
    },
};

DEFINE_TYPES(e500_pci_types)
