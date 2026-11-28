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
 * The cores' timebase runs at a sixteenth of the platform clock, which is
 * what firmware and operating systems derive from the clock configuration.
 * Let the emulated timebase tick at that rate, so that their delays and
 * clocks are right.
 */
#define CLOCKGEN_SYSCLK_HZ  (100 * 1000 * 1000)

static void qoriq_clockgen_realize(DeviceState *dev, Error **errp)
{
    QorIQClockgenState *s = QORIQ_CLOCKGEN(dev);

    qoriq_platform_set_timer_freq((uint64_t)CLOCKGEN_SYSCLK_HZ *
                                  s->platform_pll_ratio / 16);
}

static void qoriq_clockgen_reset_hold(Object *obj, ResetType type)
{
    QorIQClockgenState *s = QORIQ_CLOCKGEN(obj);

    memset(s->regs, 0, sizeof(s->regs));
}

/* Multiples of the 100 MHz system clock of the T1040D4RDB */
static const Property qoriq_clockgen_properties[] = {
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
};

DEFINE_TYPES(types)
