/*
 * Device tree simple-bus
 *
 * A "simple-bus" node groups memory mapped devices, which the device tree
 * walker maps into the window the bus opens through "ranges": the CCSR of
 * the QorIQ SoCs for instance, or the SoC of an Arm board.  The registers
 * of devices that QEMU does not model read as zero and ignore writes, as
 * firmware and operating systems touch some of them regardless.
 *
 * An empty "ranges" means that the bus passes its addresses through, so
 * the window then covers the address space of the parent, below the
 * devices mapped there.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <libfdt.h>
#include "hw/core/qdev-dt-interface.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "system/memory.h"
#include "trace.h"

#define TYPE_SIMPLE_BUS "simple-bus"
OBJECT_DECLARE_SIMPLE_TYPE(SimpleBusState, SIMPLE_BUS)

struct SimpleBusState {
    SysBusDevice parent_obj;

    MemoryRegion window;
};

static uint64_t simple_bus_read(void *opaque, hwaddr addr, unsigned size)
{
    trace_simple_bus_read(addr, size);

    return 0;
}

static void simple_bus_write(void *opaque, hwaddr addr, uint64_t value,
                             unsigned size)
{
    trace_simple_bus_write(addr, value, size);
}

static const MemoryRegionOps simple_bus_ops = {
    .read = simple_bus_read,
    .write = simple_bus_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void simple_bus_init(Object *obj)
{
    SimpleBusState *s = SIMPLE_BUS(obj);

    /* "ranges" sizes the window */
    memory_region_init_io(&s->window, obj, &simple_bus_ops, s, "simple-bus",
                          UINT64_MAX);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->window);
}

static void simple_bus_handle_device_tree_node_pre(DeviceState *dev, int node,
                                                   QDevFdtContext *context)
{
    SimpleBusState *s = SIMPLE_BUS(dev);
    int parent = fdt_parent_offset(context->fdt, node);
    DeviceState *bus = qdev_fdt_find_device(context, parent);
    int len;

    if (!fdt_getprop(context->fdt, node, "ranges", &len) || len) {
        return;
    }

    memory_region_add_subregion_overlap(
        sysbus_mmio_get_region(bus ? SYS_BUS_DEVICE(bus) : context->root, 0),
        0, &s->window, -1);
}

static void simple_bus_class_init(ObjectClass *klass, const void *data)
{
    DeviceDeviceTreeIfClass *dt = DEVICE_DT_IF_CLASS(klass);

    dt->handle_device_tree_node_pre = simple_bus_handle_device_tree_node_pre;
}

static const TypeInfo simple_bus_types[] = {
    {
        .name          = TYPE_SIMPLE_BUS,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SimpleBusState),
        .instance_init = simple_bus_init,
        .class_init    = simple_bus_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { TYPE_DEVICE_DT_IF },
            { }
        },
    },
};

DEFINE_TYPES(simple_bus_types)
