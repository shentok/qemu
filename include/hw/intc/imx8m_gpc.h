#ifndef FSL_IMX8M_GPC_H
#define FSL_IMX8M_GPC_H

#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "system/memory.h"
#include "qom/object.h"

#define IMX8M_GPC_REQUEST_WAKE_GIC "request-wake-gic"
#define IMX8M_GPC_WFI "wfi"
#define IMX8M_GPC_CPU_POWER "cpu-power"

enum FslImx8mGpcRegisters {
    IMX8M_GPC_NUM = 0x1000 / sizeof(uint32_t),
};

typedef struct FslImx8mGpcCpuState {
    bool request_wake_gic;
    bool wfi;
    bool powered;
} FslImx8mGpcCpuState;

struct FslImx8mGpcState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[IMX8M_GPC_NUM];
    FslImx8mGpcCpuState cpu[4];

    /* Per-core power state reported to the SRC */
    qemu_irq cpu_power[4];
};

/*
 * The CPU power up/down trigger registers moved between SoC generations.
 * Everything else the CPU power state machine uses is common.
 */
struct FslImx8mGpcClass {
    SysBusDeviceClass parent_class;

    uint32_t cpu_pgc_up_trg;
    uint32_t cpu_pgc_dn_trg;
};

#define TYPE_IMX8M_GPC "imx8m-gpc"
OBJECT_DECLARE_TYPE(FslImx8mGpcState, FslImx8mGpcClass, IMX8M_GPC)

#define TYPE_IMX8MP_GPC "imx8mp-gpc"
#define TYPE_IMX8MM_GPC "imx8mm-gpc"

#endif /* FSL_IMX8M_GPC_H */
