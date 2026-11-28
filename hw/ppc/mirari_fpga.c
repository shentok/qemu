/*
 * A-EON Mirari board FPGA
 *
 * The Mirari is a T1042 board whose FPGA sits on IFC chip select 3, where
 * the T1040D4RDB has its CPLD.  MorphOS reads the FPGA version, finds out
 * from the status register which PCIe slots are populated and only uses
 * the PCIe controllers of populated slots, and drives the CPU fan through
 * the FPGA.  Only these registers are known; the others are kept as plain
 * storage.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "system/memory.h"
#include "trace.h"

#define TYPE_MIRARI_FPGA "mirari-fpga"
OBJECT_DECLARE_SIMPLE_TYPE(MirariFpgaState, MIRARI_FPGA)

#define FPGA_SIZE           0x300

#define FPGA_VERSION        0x000   /* major in bits 15:8, minor in 7:0 */
#define FPGA_STATUS         0x002
#define  STATUS_PCIE_SLOT0  0x0001
#define  STATUS_PCIE_SLOT1  0x0002

struct MirariFpgaState {
    SysBusDevice parent;

    MemoryRegion ops;
    uint8_t regs[FPGA_SIZE];

    uint16_t version;
    uint16_t status;
};

static uint64_t mirari_fpga_read(void *opaque, hwaddr addr, unsigned len)
{
    MirariFpgaState *s = opaque;
    uint64_t value = ldn_be_p(&s->regs[addr], len);

    trace_mirari_fpga_read(addr, len, value);

    return value;
}

static void mirari_fpga_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned len)
{
    MirariFpgaState *s = opaque;

    trace_mirari_fpga_write(addr, len, value);

    /* Version and status are read only */
    if (addr < FPGA_STATUS + 2) {
        return;
    }
    stn_be_p(&s->regs[addr], len, value);
}

static const MemoryRegionOps mirari_fpga_ops = {
    .read = mirari_fpga_read,
    .write = mirari_fpga_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void mirari_fpga_init(Object *obj)
{
    MirariFpgaState *s = MIRARI_FPGA(obj);

    memory_region_init_io(&s->ops, obj, &mirari_fpga_ops, s, "mirari-fpga",
                          FPGA_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->ops);
}

static void mirari_fpga_reset_hold(Object *obj, ResetType type)
{
    MirariFpgaState *s = MIRARI_FPGA(obj);

    memset(s->regs, 0, sizeof(s->regs));
    stw_be_p(&s->regs[FPGA_VERSION], s->version);
    stw_be_p(&s->regs[FPGA_STATUS], s->status);
}

static const Property mirari_fpga_properties[] = {
    DEFINE_PROP_UINT16("version", MirariFpgaState, version, 0),
    DEFINE_PROP_UINT16("status", MirariFpgaState, status,
                       STATUS_PCIE_SLOT0 | STATUS_PCIE_SLOT1),
};

static void mirari_fpga_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "A-EON Mirari board FPGA";
    device_class_set_props(dc, mirari_fpga_properties);
    rc->phases.hold = mirari_fpga_reset_hold;
}

static const TypeInfo types[] = {
    {
        .name          = TYPE_MIRARI_FPGA,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MirariFpgaState),
        .instance_init = mirari_fpga_init,
        .class_init    = mirari_fpga_class_init,
    },
    {
        /*
         * The T1040D4RDB device tree describes its CPLD at the place of the
         * Mirari FPGA, which lets that tree describe a Mirari as well.
         */
        .name          = "fsl,t1040d4rdb-cpld",
        .parent        = TYPE_MIRARI_FPGA,
    },
};

DEFINE_TYPES(types)
