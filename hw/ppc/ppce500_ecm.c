/*
 * QEMU PowerQUICC III e500 coherency module (ECM)
 *
 * The ECM connects the cores to the platform.  Firmware enables the cores
 * through its boot processor control register: after reset only the boot
 * core runs, and setting the enable bit of a secondary core releases it to
 * the boot page, which the boot page translation register of the local
 * access window block redirects to the release code of firmware.  The other
 * registers report errors, which QEMU does not detect, and are kept as
 * plain storage.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/cpu.h"
#include "hw/core/registerfields.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "e500.h"
#include "qom/object.h"
#include "system/memory.h"
#include "trace.h"

#define TYPE_E500_ECM "e500-ecm"
OBJECT_DECLARE_SIMPLE_TYPE(PPCE500ECMState, E500_ECM)

#define ECM_SIZE            0x1000

REG32(EEBACR, 0x000)
REG32(EEBPCR, 0x010)
    FIELD(EEBPCR, CPU_EN, 24, 8)

struct PPCE500ECMState {
    SysBusDevice parent;

    MemoryRegion mmio;
    qemu_irq irq;

    uint32_t regs[ECM_SIZE / 4];
};

static void ppce500_ecm_write_eebpcr(PPCE500ECMState *s, uint32_t value)
{
    uint32_t enabled = FIELD_EX32(s->regs[A_EEBPCR / 4], EEBPCR, CPU_EN);
    uint32_t released = FIELD_EX32(value, EEBPCR, CPU_EN) & ~enabled;
    CPUState *cs;

    /* Cores stay enabled until the next reset */
    s->regs[A_EEBPCR / 4] = value | enabled << R_EEBPCR_CPU_EN_SHIFT;

    CPU_FOREACH(cs) {
        if (cs->cpu_index && cs->cpu_index < 8 &&
            (released & BIT(cs->cpu_index))) {
            trace_ppce500_ecm_release_core(cs->cpu_index);
            ppce500_release_cpu(cs, cs->cpu_index);
        }
    }
}

static uint64_t ppce500_ecm_read(void *opaque, hwaddr addr, unsigned len)
{
    PPCE500ECMState *s = opaque;
    uint32_t value = s->regs[addr / 4];

    trace_ppce500_ecm_read(addr, value);

    return value;
}

static void ppce500_ecm_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned len)
{
    PPCE500ECMState *s = opaque;

    trace_ppce500_ecm_write(addr, value);

    switch (addr) {
    case A_EEBPCR:
        ppce500_ecm_write_eebpcr(s, value);
        break;
    default:
        s->regs[addr / 4] = value;
        break;
    }
}

static const MemoryRegionOps ppce500_ecm_ops = {
    .read = ppce500_ecm_read,
    .write = ppce500_ecm_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ppce500_ecm_init(Object *obj)
{
    PPCE500ECMState *s = E500_ECM(obj);

    memory_region_init_io(&s->mmio, obj, &ppce500_ecm_ops, s, "e500-ecm",
                          ECM_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static void ppce500_ecm_reset_hold(Object *obj, ResetType type)
{
    PPCE500ECMState *s = E500_ECM(obj);

    memset(s->regs, 0, sizeof(s->regs));
    /* The boot core is enabled by the reset configuration */
    s->regs[A_EEBPCR / 4] = FIELD_DP32(0, EEBPCR, CPU_EN, 1);
}

static void ppce500_ecm_class_init(ObjectClass *klass, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = ppce500_ecm_reset_hold;
}

static const TypeInfo types[] = {
    {
        .name          = TYPE_E500_ECM,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(PPCE500ECMState),
        .instance_init = ppce500_ecm_init,
        .class_init    = ppce500_ecm_class_init,
    },
    {
        .name          = "fsl,p1020-ecm",
        .parent        = TYPE_E500_ECM,
    },
    {
        .name          = "fsl,p1022-ecm",
        .parent        = TYPE_E500_ECM,
    },
    {
        .name          = "fsl,mpc8544-ecm",
        .parent        = TYPE_E500_ECM,
    },
};

DEFINE_TYPES(types)
