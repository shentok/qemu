/*
 * Flattened device tree I2C integration
 *
 * Copyright (C) 2024 Bernhard Beschow <shentey@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "qemu/osdep.h"
#include "hw/i2c/i2c.h"
#include "hw/core/qdev-dt-interface.h"
#include "hw/core/qdev-properties.h"
#include "qemu/module.h"

/* The first cell of "reg" is the address of the device on the bus */
static void i2c_fdt_place(DeviceState *dev, BusState *bus, int node,
                          QDevFdtContext *context)
{
    if (qdev_fdt_get_num_regs(context->fdt, node) > 0) {
        qdev_prop_set_uint8(dev, "address",
                            qdev_fdt_get_reg_addr(context->fdt, node, 0));
    }
}

static const QDevFdtBusOps i2c_fdt_bus_ops = {
    .bus_type = TYPE_I2C_BUS,
    .device_type = TYPE_I2C_SLAVE,
    .place = i2c_fdt_place,
};

static void i2c_fdt_register(void)
{
    qdev_fdt_register_bus_ops(&i2c_fdt_bus_ops);
}

type_init(i2c_fdt_register)
