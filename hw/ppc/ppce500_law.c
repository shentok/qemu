/*
 * QEMU PowerPC e500 Local Access Window code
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
 * The block at the start of the CCSR holds the CCSR base address, the boot
 * page setup and the local access windows.  QEMU lays out the address map
 * as the device tree describes it, so the windows are kept as plain
 * storage.  Writing the CCSR base address moves the whole CCSR, which is
 * how firmware relocates it from its reset address.
 *
 * The PQ3 SoCs (e500v2) have the ECM flavour with a single CCSRBAR and a
 * boot page translation register (BPTR).  The QorIQ SoCs (e500mc and
 * later) have the CoreNet flavour, which commits a 36 bit CCSR base
 * address through CCSRAR and translates the boot page to RAM through its
 * boot space translation registers.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "target/ppc/cpu.h"
#include "trace.h"

#define TYPE_E500_LAW "e500-law"
OBJECT_DECLARE_TYPE(PPCE500LAWState, PPCE500LAWClass, E500_LAW)

#define E500_LAW_SIZE           0x1000ULL
#define E500_MPIC_REGS_OFFSET   0x40000ULL
#define CORENET_NUM_LAWS        32

struct PPCE500LAWState {
    SysBusDevice parent;

    MemoryRegion mmio;
    uint64_t ccsrbar_reset;
    bool ccsrbar_from_dtb;
    MemoryRegion boot_page;

    /* ECM */
    uint32_t bptr;

    /* CoreNet */
    uint32_t ccsrbarh_shadow;
    uint32_t ccsrbarh;
    uint32_t ccsrbarl;
    uint32_t bstrh;
    uint32_t bstrl;
    uint32_t bstar;
    uint32_t laws[CORENET_NUM_LAWS * 4];
};

struct PPCE500LAWClass {
    SysBusDeviceClass parent_class;

    const MemoryRegionOps *ops;
    const char *name;
    void (*reset)(PPCE500LAWState *s);
};

static void e500_law_move_ccsr(PPCE500LAWState *s, hwaddr base)
{
    CPUState *cs;

    memory_region_set_address(s->mmio.container, base);

    CPU_FOREACH(cs) {
        CPUPPCState *env = &POWERPC_CPU(cs)->env;

        env->mpic_iack = base + E500_MPIC_REGS_OFFSET + 0xa0;
    }

    trace_ppce500_law_ccsr_moved(base);
}

#define E500_BOOT_PAGE      0xfffff000ULL

/*
 * Boot page translation redirects the boot page, from which released
 * cores start, to RAM where firmware placed its release code.
 */
static void e500_law_set_boot_page(PPCE500LAWState *s, hwaddr base,
                                   uint64_t size, bool enabled)
{
    MachineState *ms = MACHINE(qdev_get_machine());

    enabled = enabled && size >= 4 * KiB &&
              size <= 4 * GiB - E500_BOOT_PAGE &&
              base + size <= memory_region_size(ms->ram);

    if (memory_region_is_mapped(&s->boot_page)) {
        memory_region_del_subregion(get_system_memory(), &s->boot_page);
        object_unparent(OBJECT(&s->boot_page));
    }

    trace_ppce500_law_boot_page(base, size, enabled);

    if (!enabled) {
        return;
    }

    memory_region_init_alias(&s->boot_page, OBJECT(s), "e500-boot-page",
                             ms->ram, base, size);
    memory_region_add_subregion_overlap(get_system_memory(), E500_BOOT_PAGE,
                                        &s->boot_page, 1);
}

/* ECM flavour */

REG32(CCSRBAR, 0x00)
    FIELD(CCSRBAR, BASE_ADDR, 8, 16)
REG32(BPTR, 0x20)
    FIELD(BPTR, EN, 31, 1)
    FIELD(BPTR, BOOT_PAGE, 0, 24)

static void ecm_law_update_boot_page(PPCE500LAWState *s)
{
    hwaddr base = (hwaddr)FIELD_EX32(s->bptr, BPTR, BOOT_PAGE) << 12;

    e500_law_set_boot_page(s, base, 4 * KiB, FIELD_EX32(s->bptr, BPTR, EN));
}

static uint64_t ecm_law_read(void *opaque, hwaddr addr, unsigned len)
{
    PPCE500LAWState *s = opaque;
    uint64_t value = 0;

    switch (addr) {
    case A_CCSRBAR:
        value |= (s->mmio.container->addr >> 12) & 0xffff00;
        trace_ppce500_ccsr_base_read(value, s->mmio.container->addr);
        break;

    case A_BPTR:
        value = s->bptr;
        break;

    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented "
                      "[0x%" HWADDR_PRIx "] -> 0\n",
                      __func__, addr);
        break;
    }

    return value;
}

static void ecm_law_write(void *opaque, hwaddr addr, uint64_t value,
                          unsigned len)
{
    PPCE500LAWState *s = opaque;

    switch (addr) {
    case A_CCSRBAR:
        e500_law_move_ccsr(s, (value & 0xffff00) << 12);
        trace_ppce500_ccsr_base_write(value, s->mmio.container->addr);
        break;

    case A_BPTR:
        s->bptr = value;
        ecm_law_update_boot_page(s);
        break;

    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented "
                      "[0x%" HWADDR_PRIx "] <- 0x%" PRIx32 "\n",
                      __func__, addr, (uint32_t)value);
        break;
    }
}

static const MemoryRegionOps ecm_law_ops = {
    .read = ecm_law_read,
    .write = ecm_law_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ecm_law_reset(PPCE500LAWState *s)
{
    s->bptr = 0;
    ecm_law_update_boot_page(s);
}

/* CoreNet flavour */

REG32(CCSRBARH, 0x000)
REG32(CCSRBARL, 0x004)
REG32(CCSRAR, 0x008)
    FIELD(CCSRAR, C, 31, 1)
REG32(BSTRH, 0x020)
REG32(BSTRL, 0x024)
REG32(BSTAR, 0x028)
    FIELD(BSTAR, EN, 31, 1)
    FIELD(BSTAR, SIZE, 0, 6)
#define A_LAW_FIRST         0xc00
#define A_LAW_LAST          (A_LAW_FIRST + CORENET_NUM_LAWS * 0x10 - 1)

static void corenet_law_move_ccsr(PPCE500LAWState *s, hwaddr base)
{
    s->ccsrbarh = base >> 32;
    s->ccsrbarl = base;
    e500_law_move_ccsr(s, base);
}

static void corenet_law_update_boot_page(PPCE500LAWState *s)
{
    e500_law_set_boot_page(s, deposit64(s->bstrl, 32, 32, s->bstrh),
                           2ULL << FIELD_EX32(s->bstar, BSTAR, SIZE),
                           FIELD_EX32(s->bstar, BSTAR, EN));
}

static uint64_t corenet_law_read(void *opaque, hwaddr addr, unsigned len)
{
    PPCE500LAWState *s = opaque;
    uint32_t value = 0;

    switch (addr) {
    case A_CCSRBARH:
        value = s->ccsrbarh;
        break;
    case A_CCSRBARL:
        value = s->ccsrbarl;
        break;
    case A_CCSRAR:
        break;
    case A_BSTRH:
        value = s->bstrh;
        break;
    case A_BSTRL:
        value = s->bstrl;
        break;
    case A_BSTAR:
        value = s->bstar;
        break;
    case A_LAW_FIRST ... A_LAW_LAST:
        value = s->laws[(addr - A_LAW_FIRST) / 4];
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented [0x%" HWADDR_PRIx
                      "] -> 0\n", __func__, addr);
        break;
    }

    trace_ppce500_law_read(addr, value);

    return value;
}

static void corenet_law_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned len)
{
    PPCE500LAWState *s = opaque;

    trace_ppce500_law_write(addr, value);

    switch (addr) {
    case A_CCSRBARH:
        /* Takes effect together with CCSRBARL */
        s->ccsrbarh_shadow = value;
        break;
    case A_CCSRBARL:
        s->ccsrbarh = s->ccsrbarh_shadow;
        s->ccsrbarl = value;
        break;
    case A_CCSRAR:
        if (FIELD_EX32(value, CCSRAR, C)) {
            corenet_law_move_ccsr(s, deposit64(s->ccsrbarl, 32, 32,
                                               s->ccsrbarh));
        }
        break;
    case A_BSTRH:
        s->bstrh = value;
        corenet_law_update_boot_page(s);
        break;
    case A_BSTRL:
        s->bstrl = value;
        corenet_law_update_boot_page(s);
        break;
    case A_BSTAR:
        s->bstar = value;
        corenet_law_update_boot_page(s);
        break;
    case A_LAW_FIRST ... A_LAW_LAST:
        s->laws[(addr - A_LAW_FIRST) / 4] = value;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented [0x%" HWADDR_PRIx
                      "] <- 0x%" PRIx64 "\n", __func__, addr, value);
        break;
    }
}

static const MemoryRegionOps corenet_law_ops = {
    .read = corenet_law_read,
    .write = corenet_law_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void corenet_law_reset(PPCE500LAWState *s)
{
    s->ccsrbarh_shadow = 0;
    s->bstrh = 0;
    s->bstrl = 0;
    s->bstar = 0;
    corenet_law_update_boot_page(s);
    memset(s->laws, 0, sizeof(s->laws));
    s->ccsrbarh = s->ccsrbar_reset >> 32;
    s->ccsrbarl = s->ccsrbar_reset;
}

/* Common */

static void e500_law_init(Object *obj)
{
    PPCE500LAWState *s = E500_LAW(obj);
    PPCE500LAWClass *k = E500_LAW_GET_CLASS(obj);

    memory_region_init_io(&s->mmio, obj, k->ops, s, k->name, E500_LAW_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static void e500_law_reset_hold(Object *obj, ResetType type)
{
    PPCE500LAWState *s = E500_LAW(obj);
    PPCE500LAWClass *k = E500_LAW_GET_CLASS(obj);
    MachineState *ms = MACHINE(qdev_get_machine());

    if (!s->mmio.container) {
        return;
    }

    /*
     * The CCSR resets to the SoC reset address, from where firmware moves
     * it.  A directly booted kernel instead takes the CCSR location from
     * the device tree and never relocates it, so QEMU has to do what
     * firmware would do and keep the CCSR where the device tree placed it.
     */
    if (ms->dtb && ms->kernel_filename && !s->ccsrbar_from_dtb) {
        s->ccsrbar_reset = s->mmio.container->addr;
        s->ccsrbar_from_dtb = true;
    }

    k->reset(s);
    e500_law_move_ccsr(s, s->ccsrbar_reset);
}

static void e500_law_class_init(ObjectClass *klass, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = e500_law_reset_hold;
}

static const Property ecm_law_properties[] = {
    DEFINE_PROP_UINT64("ccsrbar-reset", PPCE500LAWState, ccsrbar_reset,
                       0xFF700000ULL),
};

static void ecm_law_class_init(ObjectClass *klass, const void *data)
{
    PPCE500LAWClass *k = E500_LAW_CLASS(klass);

    k->ops = &ecm_law_ops;
    k->name = "e500 LAW control registers";
    k->reset = ecm_law_reset;
    device_class_set_props(DEVICE_CLASS(klass), ecm_law_properties);
}

static const Property corenet_law_properties[] = {
    DEFINE_PROP_UINT64("ccsrbar-reset", PPCE500LAWState, ccsrbar_reset,
                       0xFE000000ULL),
};

static void corenet_law_class_init(ObjectClass *klass, const void *data)
{
    PPCE500LAWClass *k = E500_LAW_CLASS(klass);

    k->ops = &corenet_law_ops;
    k->name = "corenet-law";
    k->reset = corenet_law_reset;
    device_class_set_props(DEVICE_CLASS(klass), corenet_law_properties);
}

static const TypeInfo types[] = {
    {
        .name          = TYPE_E500_LAW,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(PPCE500LAWState),
        .instance_init = e500_law_init,
        .class_size    = sizeof(PPCE500LAWClass),
        .class_init    = e500_law_class_init,
        .abstract      = true,
    },
    {
        .name          = "fsl,ecm-law",
        .parent        = TYPE_E500_LAW,
        .class_init    = ecm_law_class_init,
    },
    {
        .name          = "fsl,corenet-law",
        .parent        = TYPE_E500_LAW,
        .class_init    = corenet_law_class_init,
    },
};

DEFINE_TYPES(types);
