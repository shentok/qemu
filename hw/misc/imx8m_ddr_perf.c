/*
 * i.MX 8M DDR Performance Monitor
 *
 * Copyright (c) 2025 Bernhard Beschow <shentey@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/misc/imx8m_ddr_perf.h"
#include "hw/core/registerfields.h"
#include "migration/vmstate.h"

REG32(DDRC_PERF_MRR0_DAT, 0x40)

static uint64_t fsl_imx8m_ddr_perf_read(void *opaque, hwaddr offset,
                                        unsigned size)
{
    FslImx8mDdrPerfState *s = opaque;
    uint64_t val;

    switch (offset) {
    case A_DDRC_PERF_MRR0_DAT:
        val = s->regs[offset / sizeof(uint32_t)] | BIT(3);
        break;

    default:
        val = s->regs[offset / sizeof(uint32_t)];
        break;
    }

    return val;
}

static void fsl_imx8m_ddr_perf_write(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size)
{
    FslImx8mDdrPerfState *s = opaque;

    s->regs[offset / sizeof(uint32_t)] = value;
}

static const struct MemoryRegionOps imx8m_ddr_perf_ops = {
    .read = fsl_imx8m_ddr_perf_read,
    .write = fsl_imx8m_ddr_perf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
        .unaligned = false,
    },
};

static void imx8m_ddr_perf_reset(DeviceState *dev)
{
    FslImx8mDdrPerfState *s = IMX8M_DDR_PERF(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static void imx8m_ddr_perf_realize(DeviceState *dev, Error **errp)
{
    FslImx8mDdrPerfState *s = IMX8M_DDR_PERF(dev);

    memory_region_init_io(&s->io, OBJECT(dev), &imx8m_ddr_perf_ops, s,
                          TYPE_IMX8M_DDR_PERF,
                          sizeof_field(FslImx8mDdrPerfState, regs));
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->io);
}

static const VMStateDescription vmstate_imx8m_ddr_perf = {
    .name = TYPE_IMX8M_DDR_PERF,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, FslImx8mDdrPerfState, IMX8M_DDR_PERF_NUM_REGS),
        VMSTATE_END_OF_LIST()
    },
};

static void imx8m_ddr_perf_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, imx8m_ddr_perf_reset);
    dc->realize = imx8m_ddr_perf_realize;
    dc->vmsd = &vmstate_imx8m_ddr_perf;
    dc->desc = "i.MX 8M DDR Performance Monitor";
}

static const TypeInfo imx8m_ddr_perf_types[] = {
    {
        .name          = TYPE_IMX8M_DDR_PERF,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(FslImx8mDdrPerfState),
        .class_init    = imx8m_ddr_perf_class_init,
    },
};

DEFINE_TYPES(imx8m_ddr_perf_types)
