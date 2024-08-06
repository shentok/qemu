/*
 * Flattened device tree SSI integration
 *
 * Copyright (C) 2024 Bernhard Beschow <shentey@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-dt-interface.h"
#include "hw/core/qdev-properties.h"
#include "hw/ssi/ssi.h"
#include "qemu/module.h"

/* "reg" is the chip select of the device */
static void ssi_fdt_place(DeviceState *dev, BusState *bus, int node,
                          QDevFdtContext *context)
{
    if (qdev_fdt_get_num_regs(context->fdt, node) > 0) {
        qdev_prop_set_uint8(dev, "cs",
                            qdev_fdt_get_reg_addr(context->fdt, node, 0));
    }
}

/* The controller drives the chip select through its "cs" GPIO outputs */
static void ssi_fdt_plug(DeviceState *dev, BusState *bus, int node,
                         QDevFdtContext *context)
{
    uint32_t cs = SSI_PERIPHERAL(dev)->cs_index;

    qdev_connect_gpio_out_named(bus->parent, "cs", cs,
                                qdev_get_gpio_in_named(dev, SSI_GPIO_CS, 0));
}

static const QDevFdtBusOps ssi_fdt_bus_ops = {
    .bus_type = TYPE_SSI_BUS,
    .device_type = TYPE_SSI_PERIPHERAL,
    .place = ssi_fdt_place,
    .plug = ssi_fdt_plug,
};

static void ssi_fdt_register(void)
{
    qdev_fdt_register_bus_ops(&ssi_fdt_bus_ops);
}

type_init(ssi_fdt_register)
