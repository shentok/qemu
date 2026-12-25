/*
 * QEMU PowerPC e500 DDR SDRAM memory controller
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
 * QEMU's RAM needs no training, so the controller keeps the configuration
 * that firmware programs and completes every operation firmware starts at
 * once.  The chip select bounds and configuration registers then describe
 * the populated memory, which operating systems such as MorphOS read back
 * to size RAM.  The PQ3 and QorIQ SoCs have the same controller, which
 * differs in its block revision.
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "system/memory.h"
#include "trace.h"

#define TYPE_FSL_DDR "fsl-ddr"
OBJECT_DECLARE_TYPE(FslDdrState, FslDdrClass, FSL_DDR)

#define DDR_REGS_SIZE       0x1000

#define DDR_SDRAM_CFG_2     0x114
#define  SDRAM_CFG_2_D_INIT 0x00000010
#define DDR_SDRAM_MD_CNTL   0x120
#define  MD_CNTL_MD_EN      0x80000000
#define DDR_MTCR            0x400
#define  MTCR_BIST_EN       0x80000000
#define DDR_IP_REV1         0xbf8
#define DDR_IP_REV2         0xbfc
#define DDR_DEBUG_2         0xf04
#define  DEBUG_2_IDLE       0x00000002
#define  DEBUG_2_BUSY       0x00000c00

struct FslDdrState {
    SysBusDevice parent;

    MemoryRegion ops;
    qemu_irq irq;

    uint32_t regs[DDR_REGS_SIZE / 4];
};

/* Block revision as reported in IP_REV1 and IP_REV2 */
typedef struct FslDdrRevision {
    uint32_t ip_rev1;
    uint32_t ip_rev2;
} FslDdrRevision;

struct FslDdrClass {
    SysBusDeviceClass parent_class;

    FslDdrRevision rev;
};

static uint64_t fsl_ddr_read(void *opaque, hwaddr addr, unsigned len)
{
    FslDdrState *s = opaque;
    FslDdrClass *k = FSL_DDR_GET_CLASS(s);
    uint32_t value;

    switch (addr) {
    case DDR_IP_REV1:
        value = k->rev.ip_rev1;
        break;
    case DDR_IP_REV2:
        value = k->rev.ip_rev2;
        break;
    case DDR_DEBUG_2:
        value = (s->regs[addr / 4] & ~DEBUG_2_BUSY) | DEBUG_2_IDLE;
        break;
    default:
        value = s->regs[addr / 4];
        break;
    }

    trace_fsl_ddr_read(addr, value);

    return value;
}

static void fsl_ddr_write(void *opaque, hwaddr addr, uint64_t value,
                          unsigned len)
{
    FslDdrState *s = opaque;

    trace_fsl_ddr_write(addr, value);

    /* Data initialization, mode register commands and BIST finish at once */
    switch (addr) {
    case DDR_SDRAM_CFG_2:
        value &= ~SDRAM_CFG_2_D_INIT;
        break;
    case DDR_SDRAM_MD_CNTL:
        value &= ~MD_CNTL_MD_EN;
        break;
    case DDR_MTCR:
        value &= ~MTCR_BIST_EN;
        break;
    case DDR_IP_REV1:
    case DDR_IP_REV2:
        return;
    }

    s->regs[addr / 4] = value;
}

static const MemoryRegionOps fsl_ddr_ops = {
    .read = fsl_ddr_read,
    .write = fsl_ddr_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void fsl_ddr_init(Object *obj)
{
    FslDdrState *s = FSL_DDR(obj);

    memory_region_init_io(&s->ops, obj, &fsl_ddr_ops, s,
                          "DDR control registers", DDR_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->ops);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static void fsl_ddr_reset_hold(Object *obj, ResetType type)
{
    FslDdrState *s = FSL_DDR(obj);

    memset(s->regs, 0, sizeof(s->regs));
}

static void fsl_ddr_class_init(ObjectClass *klass, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = fsl_ddr_reset_hold;
}

static void fsl_ddr_revision_class_init(ObjectClass *klass,
                                        const void *data)
{
    FSL_DDR_CLASS(klass)->rev = *(const FslDdrRevision *)data;
}

/*
 * The block revisions of the PQ3 controllers are not known here, so they
 * report zero, which selects no revision specific errata in firmware.
 */
static const FslDdrRevision pq3_ddr_rev = { 0, 0 };

/* Block revision 4.7, as on the T2080 */
static const FslDdrRevision qoriq_v4_7_ddr_rev = { 0x00020407, 0 };

/* Block revision 5.0, as on the T1040 */
static const FslDdrRevision qoriq_v5_ddr_rev = { 0x00020500, 0 };

/*
 * Device trees of the Layerscape SoCs name the controller without its
 * revision, so it reports zero, as the PQ3 ones do.
 */
static const FslDdrRevision qoriq_ddr_rev = { 0, 0 };

static const TypeInfo types[] = {
    {
        .name          = TYPE_FSL_DDR,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(FslDdrState),
        .instance_init = fsl_ddr_init,
        .class_size    = sizeof(FslDdrClass),
        .class_init    = fsl_ddr_class_init,
        .abstract      = true,
    },
    {
        .name          = "fsl,p1020-memory-controller",
        .parent        = TYPE_FSL_DDR,
        .class_init    = fsl_ddr_revision_class_init,
        .class_data    = &pq3_ddr_rev,
    },
    {
        .name          = "fsl,p1022-memory-controller",
        .parent        = TYPE_FSL_DDR,
        .class_init    = fsl_ddr_revision_class_init,
        .class_data    = &pq3_ddr_rev,
    },
    {
        .name          = "fsl,mpc8572-memory-controller",
        .parent        = TYPE_FSL_DDR,
        .class_init    = fsl_ddr_revision_class_init,
        .class_data    = &pq3_ddr_rev,
    },
    {
        .name          = "fsl,qoriq-memory-controller",
        .parent        = TYPE_FSL_DDR,
        .class_init    = fsl_ddr_revision_class_init,
        .class_data    = &qoriq_ddr_rev,
    },
    {
        .name          = "fsl,qoriq-memory-controller-v4.7",
        .parent        = TYPE_FSL_DDR,
        .class_init    = fsl_ddr_revision_class_init,
        .class_data    = &qoriq_v4_7_ddr_rev,
    },
    {
        .name          = "fsl,qoriq-memory-controller-v5.0",
        .parent        = TYPE_FSL_DDR,
        .class_init    = fsl_ddr_revision_class_init,
        .class_data    = &qoriq_v5_ddr_rev,
    },
};

DEFINE_TYPES(types)
