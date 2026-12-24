/*
 * NXP Layerscape supplemental configuration unit (SCFG)
 *
 * The SCFG holds miscellaneous SoC settings, mostly plain registers that
 * firmware configures and QEMU does not act on.  Two of them matter to
 * the emulation: the alignment of the GIC-400 registers, which firmware
 * reads to find the GIC, and the boot location pointer, where cores that
 * the boot release register of the device configuration releases start.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/visitor.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "system/memory.h"
#include "trace.h"

#define TYPE_LAYERSCAPE_SCFG "layerscape-scfg"
OBJECT_DECLARE_SIMPLE_TYPE(LayerscapeScfgState, LAYERSCAPE_SCFG)

#define SCFG_SIZE                   0x10000
#define SCFG_GIC400_ADDR_ALIGN      0x188
#define  GIC400_ADDR_ALIGN_4K       0x80000000
#define SCFG_BOOTLOCPTRH            0x600
#define SCFG_BOOTLOCPTRL            0x604

struct LayerscapeScfgState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    uint32_t regs[SCFG_SIZE / 4];
    bool gic_4k_align;
};

static uint64_t ls_scfg_read(void *opaque, hwaddr addr, unsigned size)
{
    LayerscapeScfgState *s = opaque;
    uint32_t value = s->regs[addr / 4];

    trace_layerscape_scfg_read(addr, value);

    return value;
}

static void ls_scfg_write(void *opaque, hwaddr addr, uint64_t value,
                          unsigned size)
{
    LayerscapeScfgState *s = opaque;

    trace_layerscape_scfg_write(addr, value);

    switch (addr) {
    case SCFG_GIC400_ADDR_ALIGN:
        /* The GIC stays where the device tree maps it */
        break;
    default:
        s->regs[addr / 4] = value;
        break;
    }
}

static const MemoryRegionOps ls_scfg_ops = {
    .read = ls_scfg_read,
    .write = ls_scfg_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void ls_scfg_get_boot_location(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    LayerscapeScfgState *s = LAYERSCAPE_SCFG(obj);
    uint64_t value = (uint64_t)s->regs[SCFG_BOOTLOCPTRH / 4] << 32 |
                     s->regs[SCFG_BOOTLOCPTRL / 4];

    visit_type_uint64(v, name, &value, errp);
}

static void ls_scfg_init(Object *obj)
{
    LayerscapeScfgState *s = LAYERSCAPE_SCFG(obj);

    memory_region_init_io(&s->mmio, obj, &ls_scfg_ops, s, "layerscape-scfg",
                          SCFG_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    object_property_add(obj, "boot-location", "uint64", NULL,
                        ls_scfg_get_boot_location, NULL, NULL, NULL);
}

static void ls_scfg_reset_hold(Object *obj, ResetType type)
{
    LayerscapeScfgState *s = LAYERSCAPE_SCFG(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[SCFG_GIC400_ADDR_ALIGN / 4] = s->gic_4k_align ?
                                          GIC400_ADDR_ALIGN_4K : 0;
}

/*
 * The registers of the GIC-400 of revision 1.1 of the LS1043A are aligned
 * to 4 KiB or to 64 KiB, as the reset configuration selects.  Device trees
 * mostly describe the 4 KiB alignment, which firmware fixes up otherwise.
 */
static const Property ls_scfg_properties[] = {
    DEFINE_PROP_BOOL("gic-4k-align", LayerscapeScfgState, gic_4k_align, true),
};

static void ls_scfg_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Layerscape supplemental configuration unit";
    rc->phases.hold = ls_scfg_reset_hold;
    device_class_set_props(dc, ls_scfg_properties);
}

static const TypeInfo ls_scfg_types[] = {
    {
        .name          = TYPE_LAYERSCAPE_SCFG,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(LayerscapeScfgState),
        .instance_init = ls_scfg_init,
        .class_init    = ls_scfg_class_init,
    },
    {
        .name          = "fsl,ls1043a-scfg",
        .parent        = TYPE_LAYERSCAPE_SCFG,
    },
};

DEFINE_TYPES(ls_scfg_types)
