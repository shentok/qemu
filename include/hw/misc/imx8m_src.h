/*
 * i.MX 8M Plus System Reset Controller
 *
 * Copyright (c) 2025 Bernhard Beschow <shentey@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef FSL_IMX8M_SRC_H
#define FSL_IMX8M_SRC_H

#include "hw/core/sysbus.h"
#include "system/memory.h"
#include "qom/object.h"
#include "target/arm/cpu-qom.h"

typedef struct IMX8MPGPRState IMX8MPGPRState;

#define TYPE_IMX8M_SRC "fsl-imx8m-src"
OBJECT_DECLARE_SIMPLE_TYPE(FslImx8mSrcState, IMX8M_SRC)

#define FSL_IMX8M_SRC_NUM_REGS (0x100 / 4)

/*
 * Bits of SRC_M7RCR (i.MX8MP) / SRC_M4RCR (i.MX8MM), the reset control
 * register of the Cortex-M core at offset 0xc.
 */
#define SRC_M7RCR_SW_NON_SCLR_RST  (1u << 0)  /* latching core reset */
#define SRC_M7RCR_SW_C_RST         (1u << 1)  /* self-clearing core reset */
#define SRC_M7RCR_SW_P_RST         (1u << 2)  /* self-clearing platform reset */
#define SRC_M7RCR_ENABLE           (1u << 3)

/* Per-core power state reported by the GPC; 1 means "domain is up". */
#define IMX8M_SRC_CPU_POWERED "cpu-powered"

struct FslImx8mSrcState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;

    /* Power state of each core, driven by the GPC */
    bool powered[4];

    /* Last CPU run state applied by the SRC, to detect level changes */
    bool running[4];

    uint32_t regs[FSL_IMX8M_SRC_NUM_REGS];
    uint8_t boot_mode;

    /*
     * Cortex-M7 (i.MX8MP) or Cortex-M4 (i.MX8MM) control.  Without a GPR,
     * as on the i.MX8MM, there is no CPUWAIT and the core vector table
     * address is mcore_vector_base (0, the ITCM, as on hardware, by
     * default).
     */
    ARMCPU           *mcore_cpu;
    IMX8MPGPRState   *gpr;
    bool              mcore_cpuwait;
    uint32_t          mcore_vector_base;
    uint32_t          mcore_rcr_reset;
};

#endif /* FSL_IMX8M_SRC_H */
