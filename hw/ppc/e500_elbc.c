/*
 * QEMU PowerQUICC III Enhanced Local Bus Controller code
 *
 * Copyright (C) 2022 Bernhard Beschow <shentey@gmail.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

/*
 * The local bus controllers of the e500 SoCs connect flash and other
 * devices through chip selects.  The chip select windows are laid out as
 * the device tree describes them.  Firmware programs the same layout into
 * the chip select registers, so the registers are kept as plain storage.
 * After reset the core fetches from a boot window below 4 GiB, which the
 * controller serves from chip select 0.
 *
 * The PQ3 SoCs have the enhanced local bus controller (eLBC), which serves
 * all of chip select 0 as boot window.  The QorIQ SoCs have the integrated
 * flash controller (IFC), which serves the top 8 MiB of chip select 0 until
 * firmware moves the chip select to its final address.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "hw/core/qdev-dt-interface.h"
#include "hw/core/registerfields.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "system/memory.h"
#include "trace.h"

#define TYPE_E500_LBC "e500-lbc"
OBJECT_DECLARE_TYPE(PPCE500LbcState, PPCE500LbcClass, E500_LBC)

#define E500_LBC_NUM_CS     8
#define E500_LBC_MAX_IRQS   2
#define IFC_REGS_SIZE       0x2000

struct PPCE500LbcState {
    SysBusDevice parent;

    MemoryRegion chip_selects[E500_LBC_NUM_CS];
    MemoryRegion boot;
    MemoryRegion ops;
    qemu_irq irqs[E500_LBC_MAX_IRQS];

    /* eLBC */
    uint32_t br[E500_LBC_NUM_CS];
    uint32_t or[E500_LBC_NUM_CS];
    uint32_t mxmr[3];

    /* IFC */
    uint32_t ifc_regs[IFC_REGS_SIZE / 4];
};

struct PPCE500LbcClass {
    SysBusDeviceClass parent_class;

    const MemoryRegionOps *ops;
    const char *name;
    uint64_t regs_size;
    int num_irqs;
    /* Size of the boot window at the top of chip select 0, 0 for all of it */
    uint64_t boot_size;
    int boot_priority;
    void (*reset)(PPCE500LbcState *s);
};

/* eLBC flavour */

#define ELBC_SIZE   0x1000ULL

#define ELBC_BR0 0x0
#define ELBC_BR1 0x8
#define ELBC_BR2 0x10
#define ELBC_BR3 0x18
#define ELBC_BR4 0x20
#define ELBC_BR5 0x28
#define ELBC_BR6 0x30
#define ELBC_BR7 0x38
REG32(ELBC_BR, 0x00)
    FIELD(ELBC_BR, BA, 15, 17)
    FIELD(ELBC_BR, PS, 11, 2)
    FIELD(ELBC_BR, MSEL, 5, 3)
    FIELD(ELBC_BR, V, 0, 1)

#define ELBC_OR0 0x4
#define ELBC_OR1 0xc
#define ELBC_OR2 0x14
#define ELBC_OR3 0x1c
#define ELBC_OR4 0x24
#define ELBC_OR5 0x2c
#define ELBC_OR6 0x34
#define ELBC_OR7 0x3c
REG32(ELBC_OR, 0x00)
    FIELD(ELBC_OR, AM, 15, 17)

#define ELBC_MAMR 0x70
#define ELBC_MBMR 0x74
#define ELBC_MCMR 0x78

#define ELBC_LBCR 0xd0

static const char *elbc_port_size[] = {
    "0 (reserved)",
    "8",
    "16",
    "32"
};

static const char *elbc_target_interface[] = {
    "GPCM",
    "FCM",
    "2 (reserved)",
    "3 (reserved)",
    "UPMA",
    "UPMB",
    "UPMC",
    "7 (reserved)",
};

static uint64_t ppce500_elbc_read(void *opaque, hwaddr addr, unsigned len)
{
    PPCE500LbcState *s = opaque;
    uint64_t value = 0;
    size_t index;

    switch (addr) {
    case ELBC_LBCR:
        trace_ppce500_elbc_lbcr_read(0);
        break;

    case ELBC_BR0:
    case ELBC_BR1:
    case ELBC_BR2:
    case ELBC_BR3:
    case ELBC_BR4:
    case ELBC_BR5:
    case ELBC_BR6:
    case ELBC_BR7:
        index = (addr - ELBC_BR0) / (ELBC_BR1 - ELBC_BR0);
        value = s->br[index];
        trace_ppce500_elbc_br_read(
                    index, value,
                    FIELD_EX32(value, ELBC_BR, BA) << 15,
                    elbc_port_size[FIELD_EX32(value, ELBC_BR, PS)],
                    elbc_target_interface[FIELD_EX32(value, ELBC_BR, MSEL)]);
        break;

    case ELBC_OR0:
    case ELBC_OR1:
    case ELBC_OR2:
    case ELBC_OR3:
    case ELBC_OR4:
    case ELBC_OR5:
    case ELBC_OR6:
    case ELBC_OR7:
        index = (addr - ELBC_OR0) / (ELBC_OR1 - ELBC_OR0);
        value = s->or[index];
        trace_ppce500_elbc_or_read(index, value,
                                   FIELD_EX32(value, ELBC_OR, AM) << 15);
        break;

    case ELBC_MAMR:
    case ELBC_MBMR:
    case ELBC_MCMR:
        index = (addr - ELBC_MAMR) / (ELBC_MBMR - ELBC_MAMR);
        value = s->mxmr[index]++;
        trace_ppce500_elbc_read(addr, value, len);
        break;

    default:
        trace_ppce500_elbc_read(addr, value, len);
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented "
                      "[0x%" HWADDR_PRIx "] -> 0\n",
                      __func__, addr);
        break;
    }

    return value;
}

static void ppce500_elbc_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned len)
{
    PPCE500LbcState *s = opaque;
    size_t index;

    switch (addr) {
    case ELBC_LBCR:
        trace_ppce500_elbc_lbcr_write(value);
        break;

    case ELBC_BR0:
    case ELBC_BR1:
    case ELBC_BR2:
    case ELBC_BR3:
    case ELBC_BR4:
    case ELBC_BR5:
    case ELBC_BR6:
    case ELBC_BR7:
        index = (addr - ELBC_BR0) / (ELBC_BR1 - ELBC_BR0);
        s->br[index] = value;
        trace_ppce500_elbc_br_write(
                    index, value,
                    FIELD_EX32(value, ELBC_BR, BA) << 15,
                    elbc_port_size[FIELD_EX32(value, ELBC_BR, PS)],
                    elbc_target_interface[FIELD_EX32(value, ELBC_BR, MSEL)]);
        break;

    case ELBC_OR0:
    case ELBC_OR1:
    case ELBC_OR2:
    case ELBC_OR3:
    case ELBC_OR4:
    case ELBC_OR5:
    case ELBC_OR6:
    case ELBC_OR7:
        index = (addr - ELBC_OR0) / (ELBC_OR1 - ELBC_OR0);
        s->or[index] = value;
        trace_ppce500_elbc_or_write(index, value,
                                    FIELD_EX32(value, ELBC_OR, AM) << 15);
        break;

    case ELBC_MAMR:
    case ELBC_MBMR:
    case ELBC_MCMR:
        index = (addr - ELBC_MAMR) / (ELBC_MBMR - ELBC_MAMR);
        s->mxmr[index] = value;
        trace_ppce500_elbc_write(addr, value, len);
        break;

    default:
        trace_ppce500_elbc_write(addr, value, len);
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented "
                      "[0x%" HWADDR_PRIx "] <- 0x%" PRIx32 "\n",
                      __func__, addr, (uint32_t)value);
        break;
    }
}

static const MemoryRegionOps ppce500_elbc_ops = {
    .read = ppce500_elbc_read,
    .write = ppce500_elbc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ppce500_elbc_reset(PPCE500LbcState *s)
{
    for (size_t i = 0; i < E500_LBC_NUM_CS; i++) {
        s->br[i] = (i != 0) ? 0 : 1 << R_ELBC_BR_PS_SHIFT |
                                  0 << R_ELBC_BR_MSEL_SHIFT |
                                  1 << R_ELBC_BR_V_SHIFT;
        s->or[i] = (i != 0) ? 0 : 0xff7;
    }
}

/* IFC flavour */

#define IFC_REV             0x000
#define IFC_REV_VALUE       0x01010000
#define IFC_CSPR_EXT0       0x00c

static uint64_t ppce500_ifc_read(void *opaque, hwaddr addr, unsigned len)
{
    PPCE500LbcState *s = opaque;
    uint32_t value;

    switch (addr) {
    case IFC_REV:
        value = IFC_REV_VALUE;
        break;
    default:
        value = s->ifc_regs[addr / 4];
        break;
    }

    trace_ppce500_ifc_read(addr, value);

    return value;
}

static void ppce500_ifc_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned len)
{
    PPCE500LbcState *s = opaque;

    trace_ppce500_ifc_write(addr, value);

    if (addr != IFC_REV) {
        s->ifc_regs[addr / 4] = value;
    }

    /*
     * Chip select 0 answers in the boot window until firmware moves it to
     * its final, 36 bit address.
     */
    if (addr == IFC_CSPR_EXT0 && memory_region_is_mapped(&s->boot)) {
        memory_region_set_enabled(&s->boot, value == 0);
    }
}

static const MemoryRegionOps ppce500_ifc_ops = {
    .read = ppce500_ifc_read,
    .write = ppce500_ifc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ppce500_ifc_reset(PPCE500LbcState *s)
{
    memset(s->ifc_regs, 0, sizeof(s->ifc_regs));
}

/* Common */

static void e500_lbc_init(Object *obj)
{
    PPCE500LbcState *s = E500_LBC(obj);
    PPCE500LbcClass *k = E500_LBC_GET_CLASS(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(s);

    for (int i = 0; i < E500_LBC_NUM_CS; i++) {
        memory_region_init(&s->chip_selects[i], obj, "lbc-cs", 0);
    }

    memory_region_init_io(&s->ops, obj, k->ops, s, k->name, k->regs_size);

    qdev_init_gpio_out(DEVICE(s), s->irqs, k->num_irqs);
    for (int i = 0; i < k->num_irqs; i++) {
        sysbus_init_irq(sbd, &s->irqs[i]);
    }
}

static void e500_lbc_handle_device_tree_node_pre(DeviceState *dev, int node,
                                                 QDevFdtContext *context)
{
    PPCE500LbcState *s = E500_LBC(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(s);
    int num_ranges = qemu_fdt_get_num_ranges(context->fdt, node);

    for (int i = 0; i < MIN(num_ranges, E500_LBC_NUM_CS); i++) {
        sysbus_init_mmio(sbd, &s->chip_selects[i]);
    }

    sysbus_init_mmio(sbd, &s->ops);
}

static void e500_lbc_handle_device_tree_node_post(DeviceState *dev, int node,
                                                  QDevFdtContext *context)
{
    PPCE500LbcState *s = E500_LBC(dev);
    PPCE500LbcClass *k = E500_LBC_GET_CLASS(dev);
    MemoryRegion *mr = &s->chip_selects[0];
    uint64_t size;

    if (!mr->container || !memory_region_present(mr, 0)) {
        return;
    }

    /* The boot window ends at 4 GiB and is served by the top of CS0 */
    size = memory_region_size(mr);
    if (k->boot_size) {
        size = MIN(size, k->boot_size);
    }
    memory_region_init_alias(&s->boot, OBJECT(dev), "lbc-boot", mr,
                             memory_region_size(mr) - size, size);
    memory_region_add_subregion_overlap(mr->container, 4 * GiB - size,
                                        &s->boot, k->boot_priority);
}

static void e500_lbc_reset_hold(Object *obj, ResetType type)
{
    PPCE500LbcState *s = E500_LBC(obj);
    PPCE500LbcClass *k = E500_LBC_GET_CLASS(obj);

    k->reset(s);
    if (memory_region_is_mapped(&s->boot)) {
        memory_region_set_enabled(&s->boot, true);
    }
}

static void e500_lbc_class_init(ObjectClass *klass, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    DeviceDeviceTreeIfClass *dt = DEVICE_DT_IF_CLASS(klass);

    dt->handle_device_tree_node_pre = e500_lbc_handle_device_tree_node_pre;
    dt->handle_device_tree_node_post = e500_lbc_handle_device_tree_node_post;
    rc->phases.hold = e500_lbc_reset_hold;
}

static void ppce500_elbc_class_init(ObjectClass *klass, const void *data)
{
    PPCE500LbcClass *k = E500_LBC_CLASS(klass);

    k->ops = &ppce500_elbc_ops;
    k->name = "e500 eLBC control registers";
    k->regs_size = ELBC_SIZE;
    k->num_irqs = 2;
    k->boot_size = 0;
    k->boot_priority = -1;
    k->reset = ppce500_elbc_reset;
}

static void ppce500_ifc_class_init(ObjectClass *klass, const void *data)
{
    PPCE500LbcClass *k = E500_LBC_CLASS(klass);

    k->ops = &ppce500_ifc_ops;
    k->name = "e500 IFC control registers";
    k->regs_size = IFC_REGS_SIZE;
    k->num_irqs = 1;
    k->boot_size = 8 * MiB;
    k->boot_priority = 0;
    k->reset = ppce500_ifc_reset;
}

static const TypeInfo types[] = {
    {
        .name          = TYPE_E500_LBC,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(PPCE500LbcState),
        .instance_init = e500_lbc_init,
        .class_size    = sizeof(PPCE500LbcClass),
        .class_init    = e500_lbc_class_init,
        .abstract      = true,
        .interfaces    = (InterfaceInfo[]) {
            { TYPE_DEVICE_DT_IF },
            { },
        },
    },
    {
        .name          = "e500-elbc",
        .parent        = TYPE_E500_LBC,
        .class_init    = ppce500_elbc_class_init,
    },
    {
        .name = "fsl,p1020-elbc",
        .parent = "e500-elbc",
    },
    {
        .name = "fsl,p1022-elbc",
        .parent = "e500-elbc",
    },
    {
        .name = "fsl,mpc8544-lbc",
        .parent = "e500-elbc",
    },
    {
        .name          = "fsl,ifc",
        .parent        = TYPE_E500_LBC,
        .class_init    = ppce500_ifc_class_init,
    },
};

DEFINE_TYPES(types)
