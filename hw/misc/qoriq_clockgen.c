/*
 * QorIQ chassis 2 clocking
 *
 * Firmware derives all clock rates from the reset configuration word and
 * the PLL status registers of the clocking block.  The block reports the
 * clock configuration of the board, and accepts writes to the clock select
 * registers, which QEMU does not act on.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "hw/misc/qoriq.h"
#include "qom/object.h"
#include "system/memory.h"
#include "trace.h"

#define TYPE_QORIQ_CLOCKGEN "qoriq-clockgen"
OBJECT_DECLARE_SIMPLE_TYPE(QorIQClockgenState, QORIQ_CLOCKGEN)

#define CLOCKGEN_SIZE       0x1000
#define A_CLKCNCSR0         0x000
#define A_PLLCNGSR0         0x800
#define A_PLLPGSR           0xc00
#define A_PLLDGSR           0xc20
#define CLOCKGEN_NUM        12

struct QorIQClockgenState {
    SysBusDevice parent;

    MemoryRegion mmio;

    uint32_t sysclk;
    /* Divider of the counter of Arm cores from the system clock, or 0 */
    uint32_t timer_sysclk_divider;
    uint32_t cc_pll_ratio[2];
    uint32_t platform_pll_ratio;
    uint32_t ddr_pll_ratio;
    uint32_t regs[CLOCKGEN_SIZE / 4];
};

static uint64_t qoriq_clockgen_read(void *opaque, hwaddr addr, unsigned len)
{
    QorIQClockgenState *s = opaque;
    uint32_t value;
    unsigned int n;

    switch (addr) {
    case A_PLLCNGSR0 ... A_PLLCNGSR0 + 0x20 * CLOCKGEN_NUM - 1:
        n = (addr - A_PLLCNGSR0) / 0x20;
        /* The PLL ratio is reported in bits 1 to 6 */
        value = (addr % 0x20 == 0 && n < ARRAY_SIZE(s->cc_pll_ratio)) ?
                s->cc_pll_ratio[n] << 1 : 0;
        break;
    case A_PLLPGSR:
        value = s->platform_pll_ratio << 1;
        break;
    case A_PLLDGSR:
        value = s->ddr_pll_ratio << 1;
        break;
    default:
        /* Clock selects reset to PLL 1 / 1 */
        value = s->regs[addr / 4];
        break;
    }

    trace_qoriq_clockgen_read(addr, value);

    return value;
}

static void qoriq_clockgen_write(void *opaque, hwaddr addr, uint64_t value,
                                 unsigned len)
{
    QorIQClockgenState *s = opaque;

    trace_qoriq_clockgen_write(addr, value);

    if (addr < A_PLLCNGSR0) {
        s->regs[addr / 4] = value;
    }
}

static const MemoryRegionOps qoriq_clockgen_ops = {
    .read = qoriq_clockgen_read,
    .write = qoriq_clockgen_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void qoriq_clockgen_init(Object *obj)
{
    QorIQClockgenState *s = QORIQ_CLOCKGEN(obj);

    memory_region_init_io(&s->mmio, obj, &qoriq_clockgen_ops, s,
                          "qoriq-clockgen", CLOCKGEN_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

/*
 * The timebase of e500 cores runs at a sixteenth of the platform clock,
 * while the counter of the Arm cores of the Layerscape SoCs runs at a
 * fraction of the system clock.  That is what firmware and operating
 * systems derive from the clock configuration, so let the emulated
 * counters tick at that rate, so that their delays and clocks are right.
 */
static void qoriq_clockgen_realize(DeviceState *dev, Error **errp)
{
    QorIQClockgenState *s = QORIQ_CLOCKGEN(dev);

    if (s->timer_sysclk_divider) {
        qoriq_platform_set_timer_freq(s->sysclk / s->timer_sysclk_divider);
    } else {
        qoriq_platform_set_timer_freq((uint64_t)s->sysclk *
                                      s->platform_pll_ratio / 16);
    }
}

static void qoriq_clockgen_reset_hold(Object *obj, ResetType type)
{
    QorIQClockgenState *s = QORIQ_CLOCKGEN(obj);

    memset(s->regs, 0, sizeof(s->regs));
}

/* The clocks of the T1040D4RDB: multiples of its 100 MHz system clock */
static const Property qoriq_clockgen_properties[] = {
    DEFINE_PROP_UINT32("sysclk", QorIQClockgenState, sysclk,
                       100 * 1000 * 1000),
    DEFINE_PROP_UINT32("cc-pll1-ratio", QorIQClockgenState, cc_pll_ratio[0],
                       14),
    DEFINE_PROP_UINT32("cc-pll2-ratio", QorIQClockgenState, cc_pll_ratio[1],
                       12),
    DEFINE_PROP_UINT32("platform-pll-ratio", QorIQClockgenState,
                       platform_pll_ratio, 6),
    DEFINE_PROP_UINT32("ddr-pll-ratio", QorIQClockgenState, ddr_pll_ratio,
                       16),
};

static void qoriq_clockgen_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = qoriq_clockgen_reset_hold;
    dc->realize = qoriq_clockgen_realize;
    device_class_set_props(dc, qoriq_clockgen_properties);
}

/*
 * The clocks of the T2080RDB, as its U-Boot assumes them: a 66.66 MHz
 * system clock, a 600 MHz platform, 1.8 GHz cores and 933 MHz DDR
 */
static void t2080_clockgen_init(Object *obj)
{
    QorIQClockgenState *s = QORIQ_CLOCKGEN(obj);

    s->sysclk = 66660000;
    s->cc_pll_ratio[0] = 27;
    s->cc_pll_ratio[1] = 24;
    s->platform_pll_ratio = 9;
    s->ddr_pll_ratio = 14;
}

/*
 * The clocks of the LS1043ARDB, as its reset configuration word sets them:
 * a 100 MHz system clock, a 400 MHz platform, 1.6 GHz cores and 1600 MT/s
 * DDR
 */
static void ls1043a_clockgen_init(Object *obj)
{
    QorIQClockgenState *s = QORIQ_CLOCKGEN(obj);

    s->timer_sysclk_divider = 4;
    s->cc_pll_ratio[0] = 16;
    s->cc_pll_ratio[1] = 10;
    s->platform_pll_ratio = 4;
    s->ddr_pll_ratio = 16;
}

static const TypeInfo types[] = {
    {
        .name          = TYPE_QORIQ_CLOCKGEN,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QorIQClockgenState),
        .instance_init = qoriq_clockgen_init,
        .class_init    = qoriq_clockgen_class_init,
    },
    {
        .name          = "fsl,t1040-clockgen",
        .parent        = TYPE_QORIQ_CLOCKGEN,
    },
    {
        .name          = "fsl,t2080-clockgen",
        .parent        = TYPE_QORIQ_CLOCKGEN,
        .instance_init = t2080_clockgen_init,
    },
    {
        .name          = "fsl,ls1043a-clockgen",
        .parent        = TYPE_QORIQ_CLOCKGEN,
        .instance_init = ls1043a_clockgen_init,
    },
};

DEFINE_TYPES(types)
