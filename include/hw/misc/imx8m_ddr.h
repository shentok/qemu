/*
 * i.MX 8M DDR Controller
 *
 * Copyright (c) 2025 Bernhard Beschow <shentey@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef FSL_IMX8M_DDR_H
#define FSL_IMX8M_DDR_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_IMX8M_DDR "fsl-imx8m-ddr"
OBJECT_DECLARE_SIMPLE_TYPE(FslImx8mDdrState, IMX8M_DDR)

#define IMX8M_DDR_NUM_REGS      (0x6000 / sizeof(uint32_t))

struct FslImx8mDdrState {
    SysBusDevice parent_obj;

    MemoryRegion io;

    uint32_t regs[IMX8M_DDR_NUM_REGS];
};

#endif /* FSL_IMX8M_DDR_H */
