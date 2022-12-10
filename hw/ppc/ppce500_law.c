/*
 * QEMU PowerPC e500v2 Local Access Window code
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

#define TYPE_E500_LAW "fsl,ecm-law"
OBJECT_DECLARE_SIMPLE_TYPE(PPCE500LAWState, E500_LAW)

struct PPCE500LAWState {
    SysBusDevice parent;

    hwaddr ccsrbar_base;
    bool ccsrbar_from_dtb;
    uint32_t bptr;
    MemoryRegion mmio;
    MemoryRegion boot_page;
};

#define MPC85XX_LAW_SIZE 0x1000ULL
#define MPC8544_MPIC_REGS_OFFSET 0x40000ULL

REG32(CCSRBAR, 0x00)
    FIELD(CCSRBAR, BASE_ADDR, 8, 16)
REG32(BPTR, 0x20)
    FIELD(BPTR, EN, 31, 1)
    FIELD(BPTR, BOOT_PAGE, 0, 24)

static uint64_t ppce500_law_read(void *opaque, hwaddr addr, unsigned len)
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

static void ppce500_handle_ccsrbar_changed(PPCE500LAWState *s)
{
    MemoryRegion *ccsr = s->mmio.container;
    CPUState *cs;

    CPU_FOREACH(cs) {
        CPUPPCState *env = &POWERPC_CPU(cs)->env;
        env->mpic_iack = ccsr->addr + MPC8544_MPIC_REGS_OFFSET + 0xa0;
    }
}

/*
 * Boot page translation redirects the boot page at the top of the 32 bit
 * address space, from which released cores start, to RAM where firmware
 * placed its release code.
 */
static void ppce500_handle_bptr_changed(PPCE500LAWState *s)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    hwaddr base = (hwaddr)FIELD_EX32(s->bptr, BPTR, BOOT_PAGE) << 12;

    if (memory_region_is_mapped(&s->boot_page)) {
        memory_region_del_subregion(get_system_memory(), &s->boot_page);
        object_unparent(OBJECT(&s->boot_page));
    }

    if (!FIELD_EX32(s->bptr, BPTR, EN) ||
        base + 4 * KiB > memory_region_size(ms->ram)) {
        return;
    }

    memory_region_init_alias(&s->boot_page, OBJECT(s), "e500-boot-page",
                             ms->ram, base, 4 * KiB);
    memory_region_add_subregion_overlap(get_system_memory(), 0xfffff000,
                                        &s->boot_page, 1);
}

static void ppce500_law_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned len)
{
    PPCE500LAWState *s = opaque;

    switch (addr) {
    case A_CCSRBAR:
        memory_region_set_address(s->mmio.container,
                                  (value & 0xffff00) << 12);
        ppce500_handle_ccsrbar_changed(s);
        trace_ppce500_ccsr_base_write(value, s->mmio.container->addr);
        break;

    case A_BPTR:
        s->bptr = value;
        ppce500_handle_bptr_changed(s);
        break;

    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented "
                      "[0x%" HWADDR_PRIx "] <- 0x%" PRIx32 "\n",
                      __func__, addr, (uint32_t)value);
        break;
    }
}

static const MemoryRegionOps ppce500_law_ops = {
    .read = ppce500_law_read,
    .write = ppce500_law_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ppce500_law_init(Object *obj)
{
    PPCE500LAWState *s = E500_LAW(obj);

    memory_region_init_io(&s->mmio, obj, &ppce500_law_ops, s,
                          "e500 LAW control registers", MPC85XX_LAW_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static void ppce500_law_reset_hold(Object *obj, ResetType type)
{
    PPCE500LAWState *s = E500_LAW(obj);
    MachineState *ms = MACHINE(qdev_get_machine());

    s->bptr = 0;
    ppce500_handle_bptr_changed(s);

    /*
     * CCSRBAR resets to the SoC reset address and firmware relocates the
     * CCSR by writing CCSRBAR.  A directly booted kernel instead takes the
     * CCSR location from the device tree and never relocates it, so QEMU
     * has to do what firmware would do and keep the CCSR where the device
     * tree placed it.
     */
    if (ms->dtb && ms->kernel_filename && s->mmio.container &&
        !s->ccsrbar_from_dtb) {
        s->ccsrbar_base = s->mmio.container->addr;
        s->ccsrbar_from_dtb = true;
    }

    memory_region_set_address(s->mmio.container, s->ccsrbar_base);
    ppce500_handle_ccsrbar_changed(s);
}

static const Property ppce500_law_properties[] = {
    DEFINE_PROP_UINT64("ccsrbar-reset", PPCE500LAWState, ccsrbar_base,
                       0xFF700000ULL),
};

static void ppce500_law_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = ppce500_law_reset_hold;

    device_class_set_props(dc, ppce500_law_properties);
}

static const TypeInfo types[] = {
    {
        .name          = TYPE_E500_LAW,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(PPCE500LAWState),
        .instance_init = ppce500_law_init,
        .class_init    = ppce500_law_class_init,
    },
};

DEFINE_TYPES(types);
