/*
 * i.MX 8M DDR Performance Monitor
 *
 * Copyright (c) 2026 Bernhard Beschow <shentey@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef FSL_IMX8M_DDR_PERF_H
#define FSL_IMX8M_DDR_PERF_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_IMX8M_DDR_PERF "fsl-imx8m-ddr-perf"
OBJECT_DECLARE_SIMPLE_TYPE(FslImx8mDdrPerfState, IMX8M_DDR_PERF)

#define IMX8M_DDR_PERF_NUM_REGS (0x1000 / sizeof(uint32_t))

struct FslImx8mDdrPerfState {
    SysBusDevice parent_obj;

    MemoryRegion io;

    uint32_t regs[IMX8M_DDR_PERF_NUM_REGS];
};

#endif /* FSL_IMX8M_DDR_PERF_H */
