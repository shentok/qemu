/*
 * i.MX 8M DDR PHY Controller
 *
 * Copyright (c) 2025 Bernhard Beschow <shentey@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef FSL_IMX8M_DDR_PHY_H
#define FSL_IMX8M_DDR_PHY_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_IMX8M_DDR_PHY "fsl-imx8m-ddr-phy"
OBJECT_DECLARE_SIMPLE_TYPE(FslImx8mDdrPhyState, IMX8M_DDR_PHY)

struct FslImx8mDdrPhyState {
    SysBusDevice parent_obj;

    MemoryRegion io;

    uint32_t reg_340010;
};

#endif /* FSL_IMX8M_DDR_PHY_H */
