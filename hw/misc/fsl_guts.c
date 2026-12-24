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
 *
 * The QorIQ chassis 2 SoCs call the block device configuration (DCFG).
 * Firmware learns from it which SoC it runs on, which cores exist and how
 * the board strapped the SoC (the reset configuration word), and releases
 * the secondary cores through its boot release register.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "system/runstate.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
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
 * Boards commonly run the SoCs from a 66.67 MHz system clock, giving the
 * 400 MHz platform clock firmware reports.
 */
#define MPC8544_GUTS_E500_RATIO       6
#define MPC8544_GUTS_DDR_RATIO        12
#define MPC8544_GUTS_PLAT_RATIO       6
#define MPC8544_GUTS_SYSCLK_HZ        66666666

/* QorIQ chassis 2 */
#define DCFG_ADDR_PORSR1              0x000
#define DCFG_ADDR_BRRL                0x0e4
#define DCFG_ADDR_TP_ITYP0            0x740
#define DCFG_ADDR_TP_CLUSTER0         0x840
#define DCFG_NUM_CLUSTERS             16
#define DCFG_TP_END    (DCFG_ADDR_TP_CLUSTER0 + 8 * DCFG_NUM_CLUSTERS)

/* Topology initiator type: available PowerPC core */
#define TP_ITYP_AV_PPC      0x3
#define TP_ITYP_AV_ARM      0x1
#define TP_CLUSTER_EOC      0x80000000u
/* Initiator slot pointing at a type register that reports no initiator */
#define TP_INIT_NONE        0x3f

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

    /* QorIQ chassis 2 */
    uint32_t regs[GUTS_MMIO_SIZE / 4];
};

struct GutsClass {
    SysBusDeviceClass parent_class;

    /* Access to the registers of the flavour */
    uint32_t (*read)(GutsState *s, hwaddr addr);
    void (*write)(GutsState *s, hwaddr addr, uint32_t value);
    void (*reset)(GutsState *s);

    /* SVR of the SoC, used unless the svr property is set; 0 for none */
    uint32_t soc_svr;
    /* Divider of the time base from the platform clock; 0 to keep it */
    uint32_t tb_divider;
    /* QorIQ chassis 2: cores that share a cluster, reset configuration */
    unsigned int cores_per_cluster;
    uint32_t core_itype;
    uint32_t porsr1;
    const uint32_t *rcw;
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

static void guts_realize(DeviceState *dev, Error **errp)
{
    GutsClass *k = FSL_GUTS_GET_CLASS(dev);

    /*
     * The cores' time base runs at a fraction of the platform clock, which
     * is what firmware and operating systems derive from the clock
     * configuration.  Let the emulated time base tick at that rate, so that
     * their delays and clocks are right.
     */
    if (k->tb_divider) {
        qoriq_platform_set_timer_freq((uint64_t)MPC8544_GUTS_SYSCLK_HZ *
                            MPC8544_GUTS_PLAT_RATIO / k->tb_divider);
    }
}

/*
 * The pre-boot loader latches the reset configuration word that it reads
 * from the boot medium, which then shows in RCWSR.
 */
void qoriq_guts_load_rcw(unsigned int word, uint32_t value)
{
    Object *obj = object_resolve_type_unambiguous(TYPE_FSL_GUTS, NULL);

    if (obj && word < GUTS_NUM_RCWSR) {
        FSL_GUTS(obj)->rcwsr[word] = value;
    }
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
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = guts_realize;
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

/*
 * The SoCs created from a device tree run their time base at an eighth of
 * the platform clock.
 */
static void mpc8544_guts_soc_class_init(ObjectClass *klass, const void *data)
{
    GutsClass *k = FSL_GUTS_CLASS(klass);

    k->soc_svr = (uintptr_t)data;
    k->tb_divider = 8;
}

/* QorIQ chassis 2 */

static uint32_t dcfg_topology(GutsState *s, hwaddr addr)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    unsigned int ncores = ms->smp.cpus / ms->smp.threads;
    unsigned int per_cluster = FSL_GUTS_GET_CLASS(s)->cores_per_cluster;
    unsigned int nclusters = DIV_ROUND_UP(ncores, per_cluster);
    uint32_t value;
    unsigned int n;

    if (addr < DCFG_ADDR_TP_CLUSTER0) {
        /* Initiators 0 to ncores - 1 are the cores */
        n = (addr - DCFG_ADDR_TP_ITYP0) / 4;
        return n < ncores ? FSL_GUTS_GET_CLASS(s)->core_itype : 0;
    }

    /*
     * The cores fill the clusters in turn, each cluster listing its
     * initiators from the least significant byte on; only the lower word
     * is used.
     */
    if ((addr - DCFG_ADDR_TP_CLUSTER0) % 8 != 4) {
        return 0;
    }
    n = (addr - DCFG_ADDR_TP_CLUSTER0) / 8;
    if (n >= nclusters) {
        return 0;
    }
    value = n == nclusters - 1 ? TP_CLUSTER_EOC : 0;
    for (unsigned int i = 0; i < 4; i++) {
        unsigned int core = n * per_cluster + i;

        value |= (i < per_cluster && core < ncores ? core : TP_INIT_NONE)
                 << (i * 8);
    }
    return value;
}

static void dcfg_write_brr(GutsState *s, uint32_t value)
{
    unsigned int per_cluster = FSL_GUTS_GET_CLASS(s)->cores_per_cluster;
    unsigned int threads = MACHINE(qdev_get_machine())->smp.threads;
    uint32_t released = value & ~s->regs[DCFG_ADDR_BRRL / 4];
    CPUState *cs;

    s->regs[DCFG_ADDR_BRRL / 4] |= value;

    /*
     * Releasing a core starts its first thread.  Starting the others is up
     * to the software running on it.
     */
    CPU_FOREACH(cs) {
        unsigned int n = cs->cpu_index / threads;

        if (cs->cpu_index % threads == 0 && n && n < 32 &&
            (released & BIT(n))) {
            unsigned int cluster = n / per_cluster;
            unsigned int core = n % per_cluster;

            /*
             * The power-on PIR encodes the topology (see dcfg_topology()),
             * which firmware decodes and then renumbers: clusters count in
             * steps of 0x20, the cores within a cluster in steps of 0x08.
             */
            trace_fsl_guts_release_core(cs->cpu_index);
            qoriq_platform_release_core(cs, cluster << 5 | core << 3);
        }
    }
}

static uint32_t dcfg_read(GutsState *s, hwaddr addr)
{
    switch (addr) {
    case DCFG_ADDR_TP_ITYP0 ... DCFG_TP_END - 1:
        return dcfg_topology(s, addr);
    default:
        return s->regs[addr / 4];
    }
}

static void dcfg_write(GutsState *s, hwaddr addr, uint32_t value)
{
    switch (addr) {
    case DCFG_ADDR_BRRL:
        /* Cores stay released until the next reset */
        dcfg_write_brr(s, value);
        break;
    case DCFG_ADDR_PORSR1:
    case DCFG_ADDR_TP_ITYP0 ... DCFG_TP_END - 1:
        /* Read-only */
        break;
    default:
        s->regs[addr / 4] = value;
        break;
    }
}

static void dcfg_reset(GutsState *s)
{
    /* The boot core is released by the reset configuration */
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[DCFG_ADDR_BRRL / 4] = 1;
    s->regs[DCFG_ADDR_PORSR1 / 4] = FSL_GUTS_GET_CLASS(s)->porsr1;
}

/* The SoC of a chassis 2 flavour, and the reset configuration of its board */
typedef struct DcfgSoc {
    uint32_t svr;
    unsigned int cores_per_cluster;
    /* The initiator type of the cores in the topology registers */
    uint32_t core_itype;
    /* The power-on reset status, with the source of the RCW */
    uint32_t porsr1;
    uint32_t rcw[GUTS_NUM_RCWSR];
} DcfgSoc;

/* T1040 revision 1.1 on the T1040D4RDB (SerDes protocol 0x66) */
static const DcfgSoc t1040_dcfg = {
    .svr = 0x85200011,
    .cores_per_cluster = 1,
    .core_itype = TP_ITYP_AV_PPC,
    .rcw = {
        0x0c18000e, 0x0e000000, 0x00000000, 0x00000000,
        0x66000002, 0x40000002, 0x6c027000, 0x01000000,
        0x00000000, 0x00000000, 0x00000000, 0x00030810,
        0x00000000, 0x0342580f, 0x00000000, 0x00000000,
    },
};

/*
 * T2080 revision 1.1 on the T2080RDB (SerDes protocols 0x66 and 0x15), as
 * U-Boot's board/nxp/t208xrdb/t2080_spi_rcw.cfg has it.  The boot source
 * differs from the NOR boot, which firmware does not look at.
 */
static const DcfgSoc t2080_dcfg = {
    .svr = 0x85300011,
    .cores_per_cluster = 4,
    .core_itype = TP_ITYP_AV_PPC,
    .rcw = {
        0x1207001b, 0x15000000, 0x00000000, 0x00000000,
        0x66150002, 0x00000000, 0x58104000, 0xc1000000,
        0x00800000, 0x00000000, 0x00000000, 0x000307fc,
        0x00000000, 0x00000000, 0x00000000, 0x00000004,
    },
};

/*
 * LS1043A revision 1.1 on the LS1043ARDB, as U-Boot's
 * board/nxp/ls1043ardb/ls1043ardb_rcw_sd.cfg has it, booting from its
 * 16-bit IFC NOR flash (RCW_SRC 0x025).  It is the variant without the
 * security engine (SVR bit 8 set), which QEMU doesn't model, so that
 * firmware leaves the engine alone.
 */
static const DcfgSoc ls1043a_dcfg = {
    .svr = 0x87920111,
    .cores_per_cluster = 4,
    .core_itype = TP_ITYP_AV_ARM,
    .porsr1 = 0x025 << 23,
    .rcw = {
        0x08100010, 0x0a000000, 0x00000000, 0x00000000,
        0x14550002, 0x80004012, 0x60040000, 0xc1002000,
        0x00000000, 0x00000000, 0x00000000, 0x00038800,
        0x00000000, 0x00001100, 0x00000096, 0x00000001,
    },
};

static const Property dcfg_properties[] = {
    DEFINE_PROP_UINT32("svr", GutsState, svr, 0),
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
};

/* The reset configuration of the board, unless properties override it */
static void dcfg_init(Object *obj)
{
    GutsState *s = FSL_GUTS(obj);

    memcpy(s->rcwsr, FSL_GUTS_GET_CLASS(obj)->rcw, sizeof(s->rcwsr));
}

static void dcfg_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    GutsClass *k = FSL_GUTS_CLASS(klass);
    const DcfgSoc *soc = data;

    k->read = dcfg_read;
    k->write = dcfg_write;
    k->reset = dcfg_reset;
    k->soc_svr = soc->svr;
    k->cores_per_cluster = soc->cores_per_cluster;
    k->core_itype = soc->core_itype;
    k->porsr1 = soc->porsr1;
    k->rcw = soc->rcw;
    device_class_set_props(dc, dcfg_properties);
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
    {
        .name          = "fsl,t1040-device-config",
        .parent        = TYPE_FSL_GUTS,
        .instance_init = dcfg_init,
        .class_init    = dcfg_class_init,
        .class_data    = &t1040_dcfg,
    },
    {
        .name          = "fsl,t2080-device-config",
        .parent        = TYPE_FSL_GUTS,
        .instance_init = dcfg_init,
        .class_init    = dcfg_class_init,
        .class_data    = &t2080_dcfg,
    },
    {
        .name          = "fsl,ls1043a-dcfg",
        .parent        = TYPE_FSL_GUTS,
        .instance_init = dcfg_init,
        .class_init    = dcfg_class_init,
        .class_data    = &ls1043a_dcfg,
    },
};

DEFINE_TYPES(guts_types)
