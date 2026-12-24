/*
 * QEMU PowerPC e500v2 Level 2 Cache Registers code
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
 * The shared caches of the e500 SoCs can serve part of their ways as SRAM
 * at an address of software's choice, which firmware runs from before it
 * has initialized the DRAM.  The cache itself is not modelled.
 *
 * The PQ3 SoCs (e500v2) have an L2 cache, which L2CTL and L2SRBAR set up.
 * The QorIQ SoCs (e500mc and later) have a CoreNet platform cache (CPC),
 * which CPCCSR0 and CPCSRCR0/1 set up.  The e6500 clusters of the QorIQ
 * chassis 2 SoCs additionally share an L2 cache, which L2CSR0 sets up and
 * which cannot serve as SRAM.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "trace.h"

#define E500_L2CACHE_REGS_SIZE     0x1000ULL

#define TYPE_E500_L2CACHE "e500-l2-cache"
OBJECT_DECLARE_TYPE(PPCE500L2CacheState, PPCE500L2CacheClass, E500_L2CACHE)

struct PPCE500L2CacheState {
    SysBusDevice parent;

    MemoryRegion mmio;
    MemoryRegion ram;
    MemoryRegion sram;
    qemu_irq irq;

    uint32_t cache_size;
    uint32_t regs[E500_L2CACHE_REGS_SIZE / 4];
};

struct PPCE500L2CacheClass {
    SysBusDeviceClass parent_class;

    const MemoryRegionOps *ops;
    void (*reset)(PPCE500L2CacheState *s);
    /* Priority of the SRAM over what else is mapped at its address */
    int sram_priority;
    /* Whether the ways of the cache can serve as SRAM */
    bool has_sram;
};

/* Map the first @size bytes of the SRAM at @base, or nothing */
static void e500_l2cache_map_sram(PPCE500L2CacheState *s, bool enabled,
                                  hwaddr base, uint64_t size)
{
    PPCE500L2CacheClass *k = E500_L2CACHE_GET_CLASS(s);

    if (memory_region_is_mapped(&s->sram)) {
        memory_region_del_subregion(get_system_memory(), &s->sram);
        object_unparent(OBJECT(&s->sram));
    }

    if (!enabled || !size) {
        return;
    }

    memory_region_init_alias(&s->sram, OBJECT(s), "e500-sram", &s->ram, 0,
                             MIN(size, s->cache_size));
    memory_region_add_subregion_overlap(get_system_memory(), base, &s->sram,
                                        k->sram_priority);
}

/* PQ3 L2 cache */

#define L2CTL                      0x000
#define L2SRBAR0                   0x100

/* L2CTL/L2SR register fields */
#define L2CTL_L2E                  (1u << 31)
#define L2CTL_L2SIZ_SHIFT          28
#define L2CTL_L2SIZ_MASK           (3u << L2CTL_L2SIZ_SHIFT)
#define L2CTL_L2SRAM_MASK          0x00070000

/*
 * The cache size is reported in the read-only L2SIZ field. Note that the
 * encoding differs between SoCs (on e500v2 SoCs 1 means 256 KiB), so only
 * the sizes known to be valid for the modelled SoCs are accepted.
 */
static uint32_t ppce500_l2cache_size_field(uint32_t cache_size)
{
    switch (cache_size) {
    case 256 * KiB:
        return 1;
    case 512 * KiB:
        return 2;
    case 1024 * KiB:
        return 3;
    default:
        g_assert_not_reached();
    }
}

static void ppce500_l2cache_update_sram(PPCE500L2CacheState *s)
{
    e500_l2cache_map_sram(s, s->regs[L2CTL / 4] & L2CTL_L2SRAM_MASK,
                          s->regs[L2SRBAR0 / 4] & 0xffffc000, s->cache_size);
}

static void ppce500_l2cache_io_write(void *opaque, hwaddr addr, uint64_t data,
                                     unsigned size)
{
    PPCE500L2CacheState *s = opaque;

    trace_ppce500_l2cache_io_write(addr, data, size);

    switch (addr) {
    case L2CTL:
        /* L2SIZ is read-only, everything else is writable */
        s->regs[L2CTL / 4] = (data & ~L2CTL_L2SIZ_MASK) |
                             (s->regs[L2CTL / 4] & L2CTL_L2SIZ_MASK);
        ppce500_l2cache_update_sram(s);
        break;
    case L2SRBAR0:
        s->regs[L2SRBAR0 / 4] = data;
        ppce500_l2cache_update_sram(s);
        break;
    }
}

static uint64_t ppce500_l2cache_io_read(void *opaque, hwaddr addr, unsigned size)
{
    PPCE500L2CacheState *s = opaque;
    uint64_t ret = 0;

    switch (addr) {
    case L2CTL:
        ret = s->regs[L2CTL / 4];
        break;
    }

    trace_ppce500_l2cache_io_read(addr, ret, size);
    return ret;
}

static const MemoryRegionOps l2cache_io_ops = {
    .read = ppce500_l2cache_io_read,
    .write = ppce500_l2cache_io_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

static void ppce500_l2cache_reset(PPCE500L2CacheState *s)
{
    s->regs[L2CTL / 4] =
        ppce500_l2cache_size_field(s->cache_size) << L2CTL_L2SIZ_SHIFT;
}

/* QorIQ CoreNet platform cache */

#define CPCCSR0                    0x000
#define CPCCFG0                    0x008
#define CPCSRCR1                   0x100
#define CPCSRCR0                   0x104

#define CPC_CSR0_CE                0x80000000
/* Flash invalidate, hardware flush and lock flash clear complete at once */
#define CPC_CSR0_ACTIONS           0x00200c00
#define CPC_SRCR0_SRBARL_MASK      0xffff8000
#define CPC_SRCR0_SRAMSZ_SHIFT     1
#define CPC_SRCR0_SRAMSZ_MASK      0x0000000e
#define CPC_SRCR0_SRAMEN           0x00000001

#define CPC_NUM_WAYS               8
#define CPC_LINE_SIZE              64

/* CPCCFG0: size in units of 64 KiB, ways - 1, line size / 32 - 1 */
static uint32_t ppce500_cpc_cfg0(PPCE500L2CacheState *s)
{
    return (CPC_LINE_SIZE / 32 - 1) << 23 | (CPC_NUM_WAYS - 1) << 14 |
           (s->cache_size / (64 * KiB));
}

/* The SRAM takes 2^SRAMSZ ways while the cache is enabled */
static void ppce500_cpc_update_sram(PPCE500L2CacheState *s)
{
    uint32_t srcr0 = s->regs[CPCSRCR0 / 4];
    uint32_t ways = 1u << ((srcr0 & CPC_SRCR0_SRAMSZ_MASK) >>
                           CPC_SRCR0_SRAMSZ_SHIFT);
    hwaddr base = deposit64(srcr0 & CPC_SRCR0_SRBARL_MASK, 32, 32,
                            s->regs[CPCSRCR1 / 4]);

    e500_l2cache_map_sram(s, (s->regs[CPCCSR0 / 4] & CPC_CSR0_CE) &&
                             (srcr0 & CPC_SRCR0_SRAMEN),
                          base, (uint64_t)ways * s->cache_size / CPC_NUM_WAYS);
}

static void ppce500_cpc_io_write(void *opaque, hwaddr addr, uint64_t data,
                                 unsigned size)
{
    PPCE500L2CacheState *s = opaque;

    trace_ppce500_l2cache_io_write(addr, data, size);

    switch (addr) {
    case CPCCSR0:
        s->regs[addr / 4] = data & ~CPC_CSR0_ACTIONS;
        ppce500_cpc_update_sram(s);
        break;
    case CPCCFG0:
        break;
    case CPCSRCR1:
    case CPCSRCR0:
        s->regs[addr / 4] = data;
        ppce500_cpc_update_sram(s);
        break;
    default:
        s->regs[addr / 4] = data;
        break;
    }
}

static uint64_t ppce500_cpc_io_read(void *opaque, hwaddr addr, unsigned size)
{
    PPCE500L2CacheState *s = opaque;
    uint64_t ret = addr == CPCCFG0 ? ppce500_cpc_cfg0(s) : s->regs[addr / 4];

    trace_ppce500_l2cache_io_read(addr, ret, size);
    return ret;
}

static const MemoryRegionOps cpc_io_ops = {
    .read = ppce500_cpc_io_read,
    .write = ppce500_cpc_io_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ppce500_cpc_reset(PPCE500L2CacheState *s)
{
}

/* e6500 cluster L2 cache */

#define L2CSR0                     0x000
#define L2CFG0                     0x008

/* Flash invalidate, flush and lock flash clear complete at once */
#define L2CSR0_ACTIONS             0x00200c00

#define CLUSTER_L2_NUM_WAYS        16
#define CLUSTER_L2_LINE_SIZE       64

/* L2CFG0: size in units of 64 KiB, ways - 1, line size / 32 - 1 */
static uint32_t ppce500_cluster_l2_cfg0(PPCE500L2CacheState *s)
{
    return (CLUSTER_L2_LINE_SIZE / 32 - 1) << 23 |
           (CLUSTER_L2_NUM_WAYS - 1) << 14 | (s->cache_size / (64 * KiB));
}

static void ppce500_cluster_l2_io_write(void *opaque, hwaddr addr,
                                        uint64_t data, unsigned size)
{
    PPCE500L2CacheState *s = opaque;

    trace_ppce500_l2cache_io_write(addr, data, size);

    if (addr >= sizeof(s->regs)) {
        return;
    }

    switch (addr) {
    case L2CSR0:
        s->regs[addr / 4] = data & ~L2CSR0_ACTIONS;
        break;
    case L2CFG0:
        break;
    default:
        s->regs[addr / 4] = data;
        break;
    }
}

static uint64_t ppce500_cluster_l2_io_read(void *opaque, hwaddr addr,
                                           unsigned size)
{
    PPCE500L2CacheState *s = opaque;
    uint64_t ret = 0;

    if (addr == L2CFG0) {
        ret = ppce500_cluster_l2_cfg0(s);
    } else if (addr < sizeof(s->regs)) {
        ret = s->regs[addr / 4];
    }

    trace_ppce500_l2cache_io_read(addr, ret, size);
    return ret;
}

static const MemoryRegionOps cluster_l2_io_ops = {
    .read = ppce500_cluster_l2_io_read,
    .write = ppce500_cluster_l2_io_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ppce500_cluster_l2_reset(PPCE500L2CacheState *s)
{
}

/* Common */

static void e500_l2cache_realize(DeviceState *dev, Error **errp)
{
    PPCE500L2CacheState *s = E500_L2CACHE(dev);
    PPCE500L2CacheClass *k = E500_L2CACHE_GET_CLASS(dev);

    memory_region_init_io(&s->mmio, OBJECT(s), k->ops, s,
                          "l2 cache control", E500_L2CACHE_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);

    if (k->has_sram &&
        !memory_region_init_ram(&s->ram, OBJECT(s), "e500-sram-ram",
                                s->cache_size, errp)) {
        return;
    }

    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static void e500_l2cache_reset_hold(Object *obj, ResetType type)
{
    PPCE500L2CacheState *s = E500_L2CACHE(obj);
    PPCE500L2CacheClass *k = E500_L2CACHE_GET_CLASS(obj);

    memset(s->regs, 0, sizeof(s->regs));
    k->reset(s);
    e500_l2cache_map_sram(s, false, 0, 0);
}

static const Property e500_l2cache_props[] = {
    DEFINE_PROP_UINT32("cache-size", PPCE500L2CacheState, cache_size,
                       256 * KiB),
};

static void e500_l2cache_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = e500_l2cache_realize;
    device_class_set_props(dc, e500_l2cache_props);
    rc->phases.hold = e500_l2cache_reset_hold;
}

static void ppce500_l2cache_class_init(ObjectClass *klass, const void *data)
{
    PPCE500L2CacheClass *k = E500_L2CACHE_CLASS(klass);

    k->ops = &l2cache_io_ops;
    k->reset = ppce500_l2cache_reset;
    k->has_sram = true;
}

/*
 * The CPC SRAM is where the pre-boot loader puts the firmware that the core
 * starts, below the boot window of the flash controller.
 */
static void ppce500_cpc_class_init(ObjectClass *klass, const void *data)
{
    PPCE500L2CacheClass *k = E500_L2CACHE_CLASS(klass);

    k->ops = &cpc_io_ops;
    k->reset = ppce500_cpc_reset;
    k->has_sram = true;
    k->sram_priority = 1;
}

static void ppce500_cluster_l2_class_init(ObjectClass *klass,
                                          const void *data)
{
    PPCE500L2CacheClass *k = E500_L2CACHE_CLASS(klass);

    k->ops = &cluster_l2_io_ops;
    k->reset = ppce500_cluster_l2_reset;
}

/* The T2080 has a 512 KiB CPC and a 2 MiB L2 in its e6500 cluster */
static void t2080_cpc_init(Object *obj)
{
    E500_L2CACHE(obj)->cache_size = 512 * KiB;
}

static void t2080_cluster_l2_init(Object *obj)
{
    E500_L2CACHE(obj)->cache_size = 2 * MiB;
}

static const TypeInfo types[] = {
    {
        .name          = TYPE_E500_L2CACHE,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(PPCE500L2CacheState),
        .class_size    = sizeof(PPCE500L2CacheClass),
        .class_init    = e500_l2cache_class_init,
        .abstract      = true,
    },
    {
        .name          = "fsl,p1020-l2-cache-controller",
        .parent        = TYPE_E500_L2CACHE,
        .class_init    = ppce500_l2cache_class_init,
    },
    {
        .name          = "fsl,p1022-l2-cache-controller",
        .parent        = "fsl,p1020-l2-cache-controller",
    },
    {
        .name          = "fsl,mpc8572-l2-cache-controller",
        .parent        = "fsl,p1020-l2-cache-controller",
    },
    {
        .name          = "fsl,t1040-l3-cache-controller",
        .parent        = TYPE_E500_L2CACHE,
        .class_init    = ppce500_cpc_class_init,
    },
    {
        .name          = "fsl,t2080-l3-cache-controller",
        .parent        = "fsl,t1040-l3-cache-controller",
        .instance_init = t2080_cpc_init,
    },
    {
        .name          = "fsl,t2080-l2-cache-controller",
        .parent        = TYPE_E500_L2CACHE,
        .class_init    = ppce500_cluster_l2_class_init,
        .instance_init = t2080_cluster_l2_init,
    },
};

DEFINE_TYPES(types);
