/*
 * i.MX On-Chip OTP Controller
 *
 * Copyright (c) 2026 Bernhard Beschow <shentey@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef IMX_OCOTP_H
#define IMX_OCOTP_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_IMX_OCOTP "imx-ocotp"
OBJECT_DECLARE_TYPE(IMXOcotpState, IMXOcotpClass, IMX_OCOTP)

#define TYPE_IMX6_OCOTP "imx6-ocotp"
#define TYPE_IMX6UL_OCOTP "imx6ul-ocotp"
#define TYPE_IMX7_OCOTP "imx7-ocotp"
#define TYPE_IMX8MM_OCOTP "imx8mm-ocotp"
#define TYPE_IMX8MP_OCOTP "imx8mp-ocotp"

#define IMX_OCOTP_DATA_REGS 4

struct IMXOcotpState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    BlockBackend *blk;

    uint32_t ctrl;
    uint32_t timing;
    uint32_t data[IMX_OCOTP_DATA_REGS];
    uint32_t read_ctrl;
    uint32_t read_fuse_data[IMX_OCOTP_DATA_REGS];
    uint32_t sw_sticky;
    uint32_t scs;

    /* Fuses and their shadow registers, one word each */
    uint32_t *fuses;
    uint32_t *shadow;
    uint32_t num_words;
};

struct IMXOcotpClass {
    SysBusDeviceClass parent_class;

    uint32_t num_banks;
    uint32_t words_per_bank;
    /* HW_OCOTP_CTRL layout */
    uint32_t addr_mask;
    uint32_t error_bit;
    uint32_t reload_bit;
    /* Size of the register window and value of HW_OCOTP_VERSION, if any */
    uint64_t mmio_size;
    uint32_t version;
    /*
     * Banks whose shadow registers are preceded by a hole in the register
     * map, and the sizes of the holes
     */
    uint32_t hole_bank[2];
    uint32_t hole_size[2];
    /* i.MX7: the fuses are programmed and sensed one bank at a time */
    bool bank_access;
};

#endif /* IMX_OCOTP_H */
