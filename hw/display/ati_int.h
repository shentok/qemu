/*
 * QEMU ATI SVGA emulation
 *
 * Copyright (c) 2019 BALATON Zoltan
 *
 * This work is licensed under the GNU GPL license version 2 or later.
 */

#ifndef ATI_INT_H
#define ATI_INT_H

#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/pci/pci_device.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/display/i2c-ddc.h"
#include "vga_int.h"
#include "qom/object.h"

/*#define DEBUG_ATI*/

#ifdef DEBUG_ATI
#define DPRINTF(fmt, ...) printf("%s: " fmt, __func__, ## __VA_ARGS__)
#else
#define DPRINTF(fmt, ...) do {} while (0)
#endif

#define PCI_VENDOR_ID_ATI 0x1002
/* Rage128 Pro GL */
#define PCI_DEVICE_ID_ATI_RAGE128_PF 0x5046
/* Radeon RV100 (VE) */
#define PCI_DEVICE_ID_ATI_RADEON_QY 0x5159

#define ATI_RAGE128_LINEAR_APER_SIZE (64 * MiB)
#define ATI_R100_LINEAR_APER_SIZE (128 * MiB)
#define ATI_HOST_DATA_ACC_BITS 128

#define TYPE_ATI_VGA "ati-vga"
OBJECT_DECLARE_SIMPLE_TYPE(ATIVGAState, ATI_VGA)

typedef struct ATIVGARegs {
    uint32_t mm_index;
    uint32_t bios_scratch[8];
    uint32_t gen_int_cntl;
    uint32_t gen_int_status;
    uint32_t crtc_gen_cntl;
    uint32_t crtc_ext_cntl;
    uint32_t dac_cntl;
    uint32_t gpio_vga_ddc;
    uint32_t gpio_dvi_ddc;
    uint32_t gpio_monid;
    uint32_t config_cntl;
    uint32_t palette[256];
    uint32_t crtc_h_total_disp;
    uint32_t crtc_h_sync_strt_wid;
    uint32_t crtc_v_total_disp;
    uint32_t crtc_v_sync_strt_wid;
    uint32_t crtc_offset;
    uint32_t crtc_offset_cntl;
    uint32_t crtc_pitch;
    uint32_t cur_offset;
    uint32_t cur_hv_pos;
    uint32_t cur_hv_offs;
    uint32_t cur_color0;
    uint32_t cur_color1;
    uint32_t dst_offset;
    uint32_t dst_pitch;
    uint32_t dst_tile;
    uint32_t dst_width;
    uint32_t dst_height;
    uint32_t src_offset;
    uint32_t src_pitch;
    uint32_t src_tile;
    uint32_t src_x;
    uint32_t src_y;
    uint32_t dst_x;
    uint32_t dst_y;
    uint32_t dp_gui_master_cntl;
    uint32_t dp_brush_bkgd_clr;
    uint32_t dp_brush_frgd_clr;
    uint32_t dp_src_frgd_clr;
    uint32_t dp_src_bkgd_clr;
    uint16_t sc_top;
    uint16_t sc_left;
    uint16_t sc_bottom;
    uint16_t sc_right;
    uint16_t src_sc_bottom;
    uint16_t src_sc_right;
    uint32_t dp_cntl;
    uint32_t dp_datatype;
    uint32_t dp_mix;
    uint32_t dp_write_mask;
    uint32_t default_offset;
    uint32_t default_pitch;
    uint16_t default_sc_bottom;
    uint16_t default_sc_right;
    uint32_t default_tile;
    uint32_t mc_fb_location;
    uint32_t cp_rb_base;
    uint32_t cp_rb_cntl;
    uint32_t cp_rb_rptr_addr;
    uint32_t cp_rb_rptr;
    uint32_t cp_rb_wptr;
    uint32_t cp_ib_base;
    uint32_t cp_ib_bufsz;
    uint32_t scratch_umsk;
    uint32_t scratch_addr;
    uint32_t scratch[6];
    uint32_t aic_cntl;
    uint32_t aic_pt_base;
    uint32_t aic_lo_addr;
    uint32_t aic_hi_addr;
} ATIVGARegs;

#define ATI_PM4_MAX_DATA        0x4000      /* dwords of a type 3 packet */
#define ATI_3D_NUM_REGS         ((0x2800 - 0x1c00) / 4)

/* State of the PM4 packet stream written to the command FIFO */
typedef struct ATIPM4State {
    uint32_t header;            /* header of the current packet */
    uint32_t count;             /* data dwords left in the current packet */
    uint32_t reg;               /* next register of a type 0 or 1 packet */
    uint32_t n;                 /* data dwords of a type 3 packet so far */
    uint32_t data[ATI_PM4_MAX_DATA];
} ATIPM4State;

typedef struct ATIHostDataState {
    bool active;
    uint32_t row;
    uint32_t col;
    uint32_t next;
    uint32_t acc[4];
} ATIHostDataState;

struct ATIVGAState {
    PCIDevice dev;
    VGACommonState vga;
    char *model;
    uint16_t dev_id;
    uint8_t mode;
    uint8_t use_pixman;
    bool cursor_guest_mode;
    uint16_t cursor_size;
    uint32_t cursor_offset;
    QEMUCursor *cursor;
    QEMUTimer vblank_timer;
    QEMUTimer edid_timer;
    bitbang_i2c_interface bbi2c;
    I2CDDCState i2cddc;
    GraphicHwOps hw_ops;
    bool edid_pinned;
    uint64_t linear_aper_sz;
    MemoryRegion linear_aper;
    MemoryRegion io;
    MemoryRegion mm;
    ATIVGARegs regs;
    ATIHostDataState host_data;
    uint32_t cp_csq_cntl;
    bool cp_ib_active;
    ATIPM4State pm4;
    uint32_t regs3d[ATI_3D_NUM_REGS];
};

const char *ati_reg_name(int num);

void ati_2d_blt(ATIVGAState *s);
uint32_t ati_mc_to_vram(ATIVGAState *s, uint32_t addr);

bool ati_3d_packet_supported(uint8_t opcode);
void ati_3d_packet(ATIVGAState *s, uint8_t opcode, const uint32_t *d, int n);
bool ati_host_data_flush(ATIVGAState *s);
void ati_host_data_finish(ATIVGAState *s);

#endif /* ATI_INT_H */
