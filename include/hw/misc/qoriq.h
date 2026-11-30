/*
 * QorIQ platform interface
 *
 * The global utilities and the clocking block of the QorIQ SoCs act on the
 * cores: they identify them, release them from reset and set the rate of
 * their timers.  How that is done depends on the architecture of the cores,
 * PowerPC or Arm, which the machine knows.  A machine whose SoC has these
 * blocks implements this interface; without it, the blocks do not act on
 * the cores.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QORIQ_H
#define HW_MISC_QORIQ_H

#include "qemu/units.h"
#include "qom/object.h"
#include "system/memory.h"

#define TYPE_QORIQ_PLATFORM "qoriq-platform"
typedef struct QorIQPlatformClass QorIQPlatformClass;
DECLARE_CLASS_CHECKERS(QorIQPlatformClass, QORIQ_PLATFORM, TYPE_QORIQ_PLATFORM)

/**
 * QorIQPlatformClass:
 * @get_pvr: the processor version of the cores
 * @get_svr: the system version the cores report, which identifies the SoC
 * @set_svr: let the cores report @svr
 * @set_timer_freq: let the timers of the cores run at @hz
 * @hold_timers: hold the timers of the cores in @cpu_mask, and let the
 * others run
 * @release_core: start the held core @cs, as the boot release register
 * does; @pir is the power-on processor ID of the core
 */
struct QorIQPlatformClass {
    InterfaceClass parent_class;

    uint32_t (*get_pvr)(Object *obj);
    uint32_t (*get_svr)(Object *obj);
    void (*set_svr)(Object *obj, uint32_t svr);
    void (*set_timer_freq)(Object *obj, uint64_t hz);
    void (*hold_timers)(Object *obj, uint32_t cpu_mask);
    void (*release_core)(Object *obj, CPUState *cs, uint32_t pir);
};

uint32_t qoriq_platform_get_pvr(void);
uint32_t qoriq_platform_get_svr(void);
void qoriq_platform_set_svr(uint32_t svr);
void qoriq_platform_set_timer_freq(uint64_t hz);
void qoriq_platform_hold_timers(uint32_t cpu_mask);
void qoriq_platform_release_core(CPUState *cs, uint32_t pir);

/* Latch word @word of the reset configuration word, as the PBL does */
void qoriq_guts_load_rcw(unsigned int word, uint32_t value);

/* The pre-boot loader, which reads a PBL image from the boot medium */
#define QORIQ_PBL_PREAMBLE  0xaa55aa55
#define QORIQ_PBL_MAX_SIZE  (1 * MiB)

/**
 * QorIQPblLayout: where the PBL of a SoC writes to
 * @ccsr: the address of the CCSR, which the commands address
 * @rcwsr: the CCSR offset of RCWSR1 of the device configuration
 * @altcbar: the CCSR offset of the alternate configuration base address
 * register, or of its lower half
 * @altcbarh: the CCSR offset of its upper half, 0 for none
 * @altcbar_shift: how far the address is shifted right in @altcbar
 */
typedef struct QorIQPblLayout {
    hwaddr ccsr;
    uint32_t rcwsr;
    uint32_t altcbar;
    uint32_t altcbarh;
    unsigned int altcbar_shift;
} QorIQPblLayout;

/* Whether @image starts with a PBL image */
bool qoriq_pbl_present(const void *image, size_t size);

/*
 * Run the commands of the PBL image @image through @as, and latch the RCW
 * it carries.  Returns the number of commands, or -1 if it is no PBL image.
 */
int qoriq_pbl_run(AddressSpace *as, const void *image, size_t size,
                  const QorIQPblLayout *layout);

#endif
