/*
 * Pre-boot loader of the QorIQ and Layerscape SoCs
 *
 * The pre-boot loader (PBL) reads the reset configuration word (RCW) and
 * pre-boot initialization (PBI) commands from the boot medium.  Each
 * command writes 4 or 64 bytes of data to an offset into the CCSR or, if
 * bit 31 is set, into the alternate configuration space, which the ALTCBAR
 * register places.  Its byte count also tells whether more commands
 * follow; the last one carries a CRC.  The RCW is a write to the RCWSR
 * registers of the device configuration.  PBI commands set up e.g. on-chip
 * SRAM and copy the firmware there, which the boot core then starts.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "hw/misc/qoriq.h"
#include "system/memory.h"
#include "trace.h"

#define PBL_CMD_ACS         0x80000000
#define PBL_CMD_CONT        0x01000000
#define PBL_CMD_SIZE_4      0x08000000
#define PBL_CMD_SIZE_MASK   0x7e000000
#define PBL_CMD_ADDR_MASK   0x00ffffff
#define PBL_NUM_RCWSR       16

bool qoriq_pbl_present(const void *image, size_t size)
{
    return size >= 4 && ldl_be_p(image) == QORIQ_PBL_PREAMBLE;
}

int qoriq_pbl_run(AddressSpace *as, const void *image, size_t size,
                  const QorIQPblLayout *layout)
{
    const uint8_t *pbl = image;
    hwaddr alt = 0;
    size_t pos = 4;
    int commands = 0;

    if (!qoriq_pbl_present(image, size)) {
        return -1;
    }

    while (pos + 4 <= size) {
        uint32_t cmd = ldl_be_p(pbl + pos);
        uint32_t off = cmd & PBL_CMD_ADDR_MASK;
        bool acs = cmd & PBL_CMD_ACS;
        uint32_t len;

        switch (cmd & PBL_CMD_SIZE_MASK) {
        case 0:
            len = 64;
            break;
        case PBL_CMD_SIZE_4:
            len = 4;
            break;
        default:
            qemu_log_mask(LOG_GUEST_ERROR, "PBL: unknown command 0x%08x\n",
                          cmd);
            return commands;
        }
        pos += 4;
        if (pos + len > size) {
            break;
        }

        for (uint32_t i = 0; i < len; i += 4) {
            uint32_t data = ldl_be_p(pbl + pos + i);
            uint32_t reg = off + i;

            if (!acs && reg >= layout->rcwsr &&
                reg < layout->rcwsr + PBL_NUM_RCWSR * 4) {
                qoriq_guts_load_rcw((reg - layout->rcwsr) / 4, data);
                continue;
            }
            if (!acs && layout->altcbarh && reg == layout->altcbarh) {
                alt = deposit64(alt, 32, 32, data);
            } else if (!acs && reg == layout->altcbar) {
                alt = deposit64(alt, 0, 32,
                                (uint64_t)data << layout->altcbar_shift);
            }
            address_space_stl_be(as, (acs ? alt : layout->ccsr) + reg, data,
                                 MEMTXATTRS_UNSPECIFIED, NULL);
        }
        pos += len;
        commands++;

        if (!(cmd & PBL_CMD_CONT)) {
            break;
        }
    }

    trace_qoriq_pbl_done(commands);
    return commands;
}
