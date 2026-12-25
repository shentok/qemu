/*
 * QEMU PowerPC MPC8544 global util pseudo-device
 *
 * Copyright (C) 2011 Freescale Semiconductor, Inc. All rights reserved.
 *
 * Author: Alexander Graf, <alex@csgraf.de>
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of  the GNU General  Public License as published by
 * the Free Software Foundation;  either version 2 of the  License, or
 * (at your option) any later version.
 *
 * *****************************************************************
 *
 * The documentation for this device is noted in the MPC8544 documentation,
 * file name "MPC8544ERM.pdf". You can easily find it on the web.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "system/runstate.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "hw/misc/qoriq.h"
#include "qom/object.h"
#include "trace.h"

#define GUTS_MMIO_SIZE                0x1000

/* Registers common to all flavours */
#define GUTS_ADDR_PVR                 0xA0
#define GUTS_ADDR_SVR                 0xA4
#define GUTS_ADDR_RSTCR               0xB0
#define GUTS_RSTCR_RESET              0x02
#define GUTS_ADDR_RCWSR               0x100
#define GUTS_NUM_RCWSR                16
#define GUTS_RCWSR_END                (GUTS_ADDR_RCWSR + GUTS_NUM_RCWSR * 4)

/* PowerQUICC III */
#define MPC8544_GUTS_ADDR_PORPLLSR    0x00
REG32(GUTS_PORPLLSR, 0x00)
    FIELD(GUTS_PORPLLSR, E500_1_RATIO, 24, 6)
    FIELD(GUTS_PORPLLSR, E500_0_RATIO, 16, 6)
    FIELD(GUTS_PORPLLSR, DDR_RATIO, 9, 5)
    FIELD(GUTS_PORPLLSR, PLAT_RATIO, 1, 5)

#define MPC8544_GUTS_ADDR_PORBMSR     0x04
#define MPC8544_GUTS_ADDR_PORIMPSCR   0x08
#define MPC8544_GUTS_ADDR_PORDEVSR    0x0C
#define MPC8544_GUTS_ADDR_PORDBGMSR   0x10
#define MPC8544_GUTS_ADDR_PORDEVSR2   0x14
#define MPC8544_GUTS_ADDR_GPPORCR     0x20
#define MPC8544_GUTS_ADDR_GPIOCR      0x30
#define MPC8544_GUTS_ADDR_GPOUTDR     0x40
#define MPC8544_GUTS_ADDR_GPINDR      0x50
#define MPC8544_GUTS_ADDR_PMUXCR      0x60
#define MPC8544_GUTS_ADDR_PMUXCR2     0x64
#define MPC8544_GUTS_ADDR_DEVDISR     0x70
/* Time base 0/1 disable bits: holding them freezes the time base of core 0/1 */
#define MPC8544_GUTS_DEVDISR_TB0      (1u << 14)
#define MPC8544_GUTS_DEVDISR_TB1      (1u << 12)
#define MPC8544_GUTS_ADDR_REG800      0x800
#define MPC8544_GUTS_ADDR_POWMGTCSR   0x80
#define MPC8544_GUTS_ADDR_MCPSUMR     0x90
#define MPC8544_GUTS_ADDR_RSTRSCR     0x94
#define MPC8544_GUTS_ADDR_IOVSELSR    0xC0
#define MPC8544_GUTS_ADDR_DDRCSR      0xB20
#define MPC8544_GUTS_ADDR_DDRCDR      0xB24
#define MPC8544_GUTS_ADDR_DDRCLKDR    0xB28
#define MPC8544_GUTS_ADDR_CLKOCR      0xE00
#define MPC8544_GUTS_ADDR_SRDS1CR1    0xF04
#define MPC8544_GUTS_ADDR_SRDS2CR1    0xF10
#define MPC8544_GUTS_ADDR_SRDS2CR3    0xF18

/*
 * The clock ratios reported in PORPLLSR, as multiples of the system clock.
 */
#define MPC8544_GUTS_E500_RATIO       6
#define MPC8544_GUTS_DDR_RATIO        12
#define MPC8544_GUTS_PLAT_RATIO       6

#define TYPE_FSL_GUTS "fsl-guts"
OBJECT_DECLARE_TYPE(GutsState, GutsClass, FSL_GUTS)

#define TYPE_MPC8544_GUTS "mpc8544-guts"

struct GutsState {
    /*< private >*/
    SysBusDevice parent_obj;
    /*< public >*/

    MemoryRegion iomem;

    uint32_t svr;
    uint32_t rcwsr[GUTS_NUM_RCWSR];

    /* PowerQUICC III */
    uint32_t pordevsr;
    uint32_t pordevsr2;
    uint32_t srds1cr1;
    uint32_t srds2cr1;
    uint32_t srds2cr3;
    uint32_t pmuxcr;
    uint32_t pmuxcr2;
    uint32_t devdisr;
    uint32_t reg800;
};

struct GutsClass {
    SysBusDeviceClass parent_class;

    /* Access to the registers of the flavour */
    uint32_t (*read)(GutsState *s, hwaddr addr);
    void (*write)(GutsState *s, hwaddr addr, uint32_t value);
    void (*reset)(GutsState *s);

    /* SVR of the SoC, used unless the svr property is set; 0 for none */
    uint32_t soc_svr;
};

static uint32_t guts_svr(GutsState *s)
{
    return s->svr ? s->svr : FSL_GUTS_GET_CLASS(s)->soc_svr;
}

static uint64_t guts_read(void *opaque, hwaddr addr, unsigned size)
{
    GutsState *s = opaque;
    GutsClass *k = FSL_GUTS_GET_CLASS(s);
    uint32_t value;

    switch (addr) {
    case GUTS_ADDR_PVR:
        value = qoriq_platform_get_pvr();
        break;
    case GUTS_ADDR_SVR:
        value = guts_svr(s) ?: qoriq_platform_get_svr();
        break;
    case GUTS_ADDR_RCWSR ... GUTS_RCWSR_END - 1:
        value = s->rcwsr[(addr - GUTS_ADDR_RCWSR) / 4];
        break;
    default:
        value = k->read(s, addr);
        break;
    }

    trace_fsl_guts_read(addr, value);

    return value;
}

static void guts_write(void *opaque, hwaddr addr, uint64_t value,
                       unsigned size)
{
    GutsState *s = opaque;
    GutsClass *k = FSL_GUTS_GET_CLASS(s);

    trace_fsl_guts_write(addr, value);

    switch (addr) {
    case GUTS_ADDR_RSTCR:
        if (value & GUTS_RSTCR_RESET) {
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        }
        break;
    case GUTS_ADDR_PVR:
    case GUTS_ADDR_SVR:
    case GUTS_ADDR_RCWSR ... GUTS_RCWSR_END - 1:
        /* Read-only */
        break;
    default:
        k->write(s, addr, value);
        break;
    }
}

static const MemoryRegionOps guts_ops = {
    .read = guts_read,
    .write = guts_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void guts_initfn(Object *obj)
{
    SysBusDevice *d = SYS_BUS_DEVICE(obj);
    GutsState *s = FSL_GUTS(obj);

    memory_region_init_io(&s->iomem, OBJECT(s), &guts_ops, s,
                          "mpc8544.guts", GUTS_MMIO_SIZE);
    sysbus_init_mmio(d, &s->iomem);
}

static void guts_reset_hold(Object *obj, ResetType type)
{
    GutsState *s = FSL_GUTS(obj);
    GutsClass *k = FSL_GUTS_GET_CLASS(s);
    uint32_t svr = guts_svr(s);

    if (k->reset) {
        k->reset(s);
    }

    /* The SVR identifies the SoC, which the core models do not know */
    if (svr) {
        qoriq_platform_set_svr(svr);
    }
}

static void guts_class_init(ObjectClass *klass, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = guts_reset_hold;
}

/* PowerQUICC III */

static uint32_t mpc8544_guts_read(GutsState *s, hwaddr addr)
{
    uint32_t value = 0;

    addr &= GUTS_MMIO_SIZE - 1;

    switch (addr) {
    case MPC8544_GUTS_ADDR_PORPLLSR:
        value = FIELD_DP32(value, GUTS_PORPLLSR, E500_1_RATIO,
                           MPC8544_GUTS_E500_RATIO);
        value = FIELD_DP32(value, GUTS_PORPLLSR, E500_0_RATIO,
                           MPC8544_GUTS_E500_RATIO);
        value = FIELD_DP32(value, GUTS_PORPLLSR, DDR_RATIO,
                           MPC8544_GUTS_DDR_RATIO);
        value = FIELD_DP32(value, GUTS_PORPLLSR, PLAT_RATIO,
                           MPC8544_GUTS_PLAT_RATIO);
        break;
    case MPC8544_GUTS_ADDR_PORDEVSR:
        value = s->pordevsr;
        break;
    case MPC8544_GUTS_ADDR_PORDEVSR2:
        value = s->pordevsr2;
        break;
    case MPC8544_GUTS_ADDR_PMUXCR:
        value = s->pmuxcr;
        break;
    case MPC8544_GUTS_ADDR_PMUXCR2:
        value = s->pmuxcr2;
        break;
    case MPC8544_GUTS_ADDR_DEVDISR:
        value = s->devdisr;
        break;
    case MPC8544_GUTS_ADDR_REG800:
        value = s->reg800;
        break;
    case MPC8544_GUTS_ADDR_SRDS1CR1:
        value = s->srds1cr1;
        break;
    case MPC8544_GUTS_ADDR_SRDS2CR1:
        value = s->srds2cr1;
        break;
    case MPC8544_GUTS_ADDR_SRDS2CR3:
        value = s->srds2cr3;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: Unknown register 0x%" HWADDR_PRIx "\n",
                      __func__, addr);
        break;
    }

    return value;
}

static void mpc8544_guts_write(GutsState *s, hwaddr addr, uint32_t value)
{
    addr &= GUTS_MMIO_SIZE - 1;

    switch (addr) {
    case MPC8544_GUTS_ADDR_PORDEVSR:
        s->pordevsr = value;
        break;
    case MPC8544_GUTS_ADDR_PORDEVSR2:
        s->pordevsr2 = value;
        break;
    case MPC8544_GUTS_ADDR_PMUXCR:
        s->pmuxcr = value;
        break;
    case MPC8544_GUTS_ADDR_PMUXCR2:
        s->pmuxcr2 = value;
        break;
    case MPC8544_GUTS_ADDR_DEVDISR:
        s->devdisr = value;
        qoriq_platform_hold_timers(
            (value & MPC8544_GUTS_DEVDISR_TB0 ? BIT(0) : 0) |
            (value & MPC8544_GUTS_DEVDISR_TB1 ? BIT(1) : 0));
        break;
    case MPC8544_GUTS_ADDR_REG800:
        s->reg800 = value;
        break;
    case MPC8544_GUTS_ADDR_SRDS1CR1:
        s->srds1cr1 = value;
        break;
    case MPC8544_GUTS_ADDR_SRDS2CR1:
        s->srds2cr1 = value;
        break;
    case MPC8544_GUTS_ADDR_SRDS2CR3:
        s->srds2cr3 = value;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: Unknown register 0x%" HWADDR_PRIx
                       " = 0x%" PRIx32 "\n", __func__, addr, value);
        break;
    }
}

static const Property mpc8544_guts_properties[] = {
    DEFINE_PROP_UINT32("svr", GutsState, svr, 0),
    DEFINE_PROP_UINT32("pordevsr", GutsState, pordevsr, 0),
    DEFINE_PROP_UINT32("pordevsr2", GutsState, pordevsr2, 0),
    DEFINE_PROP_UINT32("rcwsr1", GutsState, rcwsr[0], 0),
    DEFINE_PROP_UINT32("rcwsr2", GutsState, rcwsr[1], 0),
    DEFINE_PROP_UINT32("rcwsr3", GutsState, rcwsr[2], 0),
    DEFINE_PROP_UINT32("rcwsr4", GutsState, rcwsr[3], 0),
    DEFINE_PROP_UINT32("rcwsr5", GutsState, rcwsr[4], 0),
    DEFINE_PROP_UINT32("rcwsr6", GutsState, rcwsr[5], 0),
    DEFINE_PROP_UINT32("rcwsr7", GutsState, rcwsr[6], 0),
    DEFINE_PROP_UINT32("rcwsr8", GutsState, rcwsr[7], 0),
    DEFINE_PROP_UINT32("rcwsr9", GutsState, rcwsr[8], 0),
    DEFINE_PROP_UINT32("rcwsr10", GutsState, rcwsr[9], 0),
    DEFINE_PROP_UINT32("rcwsr11", GutsState, rcwsr[10], 0),
    DEFINE_PROP_UINT32("rcwsr12", GutsState, rcwsr[11], 0),
    DEFINE_PROP_UINT32("rcwsr13", GutsState, rcwsr[12], 0),
    DEFINE_PROP_UINT32("rcwsr14", GutsState, rcwsr[13], 0),
    DEFINE_PROP_UINT32("rcwsr15", GutsState, rcwsr[14], 0),
    DEFINE_PROP_UINT32("rcwsr16", GutsState, rcwsr[15], 0),
    DEFINE_PROP_UINT32("srds1cr1", GutsState, srds1cr1, 0),
    DEFINE_PROP_UINT32("srds2cr1", GutsState, srds2cr1, 0),
    DEFINE_PROP_UINT32("srds2cr3", GutsState, srds2cr3, 0),
};

static void mpc8544_guts_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    GutsClass *k = FSL_GUTS_CLASS(klass);

    k->read = mpc8544_guts_read;
    k->write = mpc8544_guts_write;
    device_class_set_props(dc, mpc8544_guts_properties);
}

static void mpc8544_guts_soc_class_init(ObjectClass *klass, const void *data)
{
    GutsClass *k = FSL_GUTS_CLASS(klass);

    k->soc_svr = (uintptr_t)data;
}

static const TypeInfo guts_types[] = {
    {
        .name          = TYPE_FSL_GUTS,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(GutsState),
        .instance_init = guts_initfn,
        .class_size    = sizeof(GutsClass),
        .class_init    = guts_class_init,
        .abstract      = true,
    },
    {
        .name          = TYPE_MPC8544_GUTS,
        .parent        = TYPE_FSL_GUTS,
        .class_init    = mpc8544_guts_class_init,
    },
    {
        .name          = "fsl,p1020-guts",
        .parent        = TYPE_MPC8544_GUTS,
        .class_init    = mpc8544_guts_soc_class_init,
    },
    {
        .name          = "fsl,p1022-guts",
        .parent        = TYPE_MPC8544_GUTS,
        .class_init    = mpc8544_guts_soc_class_init,
        /* P1022 revision 1.1 */
        .class_data    = (void *)(uintptr_t)0x80E60011,
    },
    {
        .name          = "fsl,mpc8544-guts",
        .parent        = TYPE_MPC8544_GUTS,
        .class_init    = mpc8544_guts_soc_class_init,
    },
};

DEFINE_TYPES(guts_types)
