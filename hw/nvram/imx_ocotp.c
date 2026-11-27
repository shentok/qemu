/*
 * i.MX On-Chip OTP Controller
 *
 * Copyright (c) 2026 Bernhard Beschow <shentey@gmail.com>
 *
 * Models the fuse array, the shadow registers and the programming and direct
 * read interfaces of the OCOTP controller found in various i.MX SoCs. The
 * variants differ in the size of the fuse array, the layout of
 * HW_OCOTP_CTRL and the register map, which are class parameters.
 *
 * Fuses can be backed by a block device to make programmed fuses persistent,
 * with four bytes in little endian order per fuse word. The shadow registers
 * are loaded from the fuses on reset or when requested via
 * HW_OCOTP_CTRL[RELOAD_SHADOWS].
 *
 * Most variants program and sense the fuses one word at a time, while the
 * i.MX7 operates on whole banks of four words via HW_OCOTP_DATA0..3 and
 * HW_OCOTP_READ_FUSE_DATA0..3, where writing HW_OCOTP_DATA0 starts the
 * programming.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/nvram/imx_ocotp.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/registerfields.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "system/block-backend.h"

REG32(HW_OCOTP_CTRL, 0x000)
    FIELD(HW_OCOTP_CTRL, WR_UNLOCK, 16, 16)
REG32(HW_OCOTP_CTRL_SET, 0x004)
REG32(HW_OCOTP_CTRL_CLR, 0x008)
REG32(HW_OCOTP_CTRL_TOG, 0x00c)
REG32(HW_OCOTP_TIMING, 0x010)
REG32(HW_OCOTP_DATA, 0x020)
#define OCOTP_READ_CTRL_READ_FUSE   BIT(0)

/* Register map of most variants */
#define IMX6_OCOTP_READ_CTRL        0x030
#define IMX6_OCOTP_READ_FUSE_DATA   0x040
#define IMX6_OCOTP_SW_STICKY        0x050
#define IMX6_OCOTP_SCS              0x060
#define IMX6_OCOTP_VERSION          0x090

/* i.MX7 register map, with the data registers 0x10 apart */
#define IMX7_OCOTP_READ_CTRL        0x060
#define IMX7_OCOTP_READ_FUSE_DATA   0x070
#define IMX7_OCOTP_SW_STICKY        0x0b0
#define IMX7_OCOTP_SCS              0x0c0

#define OCOTP_SHADOW_BASE           0x400
#define OCOTP_SHADOW_STRIDE         0x10
#define OCOTP_WR_UNLOCK_KEY         0x3e77

/* Logical registers, independent of the SoC specific register map */
enum {
    OCOTP_CTRL,
    OCOTP_TIMING,
    OCOTP_DATA,
    OCOTP_READ_CTRL,
    OCOTP_READ_FUSE_DATA,
    OCOTP_SW_STICKY,
    OCOTP_SCS,
    OCOTP_VERSION,
    OCOTP_INVALID,
};

/*
 * Decodes the register at @offset below the shadow registers. @op returns the
 * set/clear/toggle variant (0 to 3), @idx the index of a data register.
 */
static int ocotp_decode(IMXOcotpState *s, hwaddr offset, unsigned *op,
                        unsigned *idx)
{
    IMXOcotpClass *k = IMX_OCOTP_GET_CLASS(s);
    hwaddr read_ctrl, read_fuse_data, sw_sticky, scs;
    unsigned num_data = k->bank_access ? IMX_OCOTP_DATA_REGS : 1;

    *op = (offset & 0xf) / 4;
    *idx = 0;

    if (k->bank_access) {
        read_ctrl = IMX7_OCOTP_READ_CTRL;
        read_fuse_data = IMX7_OCOTP_READ_FUSE_DATA;
        sw_sticky = IMX7_OCOTP_SW_STICKY;
        scs = IMX7_OCOTP_SCS;
    } else {
        read_ctrl = IMX6_OCOTP_READ_CTRL;
        read_fuse_data = IMX6_OCOTP_READ_FUSE_DATA;
        sw_sticky = IMX6_OCOTP_SW_STICKY;
        scs = IMX6_OCOTP_SCS;
    }

    /* Only the control and SCS registers have set/clear/toggle variants */
    if (offset < A_HW_OCOTP_TIMING) {
        return OCOTP_CTRL;
    }
    if (offset >= scs && offset < scs + 0x10) {
        return OCOTP_SCS;
    }
    if (*op) {
        return OCOTP_INVALID;
    }

    if (offset == A_HW_OCOTP_TIMING) {
        return OCOTP_TIMING;
    }
    if (offset >= A_HW_OCOTP_DATA &&
        offset < A_HW_OCOTP_DATA + num_data * 0x10) {
        *idx = (offset - A_HW_OCOTP_DATA) / 0x10;
        return OCOTP_DATA;
    }
    if (offset == read_ctrl) {
        return OCOTP_READ_CTRL;
    }
    if (offset >= read_fuse_data && offset < read_fuse_data + num_data * 0x10) {
        *idx = (offset - read_fuse_data) / 0x10;
        return OCOTP_READ_FUSE_DATA;
    }
    if (offset == sw_sticky) {
        return OCOTP_SW_STICKY;
    }
    if (!k->bank_access && k->version && offset == IMX6_OCOTP_VERSION) {
        return OCOTP_VERSION;
    }

    return OCOTP_INVALID;
}

/* Offset of the shadow registers of @bank, accounting for holes in the map */
static hwaddr ocotp_bank_offset(IMXOcotpClass *k, uint32_t bank)
{
    hwaddr offset = OCOTP_SHADOW_BASE +
                    bank * k->words_per_bank * OCOTP_SHADOW_STRIDE;

    for (int i = 0; i < ARRAY_SIZE(k->hole_bank); i++) {
        if (k->hole_size[i] && bank >= k->hole_bank[i]) {
            offset += k->hole_size[i];
        }
    }

    return offset;
}

/* Index of the fuse word whose shadow register is at @offset, or -1 */
static int ocotp_shadow_index(IMXOcotpState *s, hwaddr offset)
{
    IMXOcotpClass *k = IMX_OCOTP_GET_CLASS(s);

    for (uint32_t bank = 0; bank < k->num_banks; bank++) {
        hwaddr base = ocotp_bank_offset(k, bank);

        if (offset >= base &&
            offset < base + k->words_per_bank * OCOTP_SHADOW_STRIDE) {
            if (offset % OCOTP_SHADOW_STRIDE) {
                return -1;
            }
            return bank * k->words_per_bank +
                   (offset - base) / OCOTP_SHADOW_STRIDE;
        }
    }

    return -1;
}

static void ocotp_set_error(IMXOcotpState *s)
{
    s->ctrl |= BIT(IMX_OCOTP_GET_CLASS(s)->error_bit);
}

/*
 * Words addressed by HW_OCOTP_CTRL[ADDR]: one word on most variants, a whole
 * bank on i.MX7. Returns the index of the first word, or -1 if out of range.
 */
static int ocotp_addressed_words(IMXOcotpState *s, unsigned *count)
{
    IMXOcotpClass *k = IMX_OCOTP_GET_CLASS(s);
    uint32_t addr = s->ctrl & k->addr_mask;

    if (k->bank_access) {
        addr *= k->words_per_bank;
        *count = k->words_per_bank;
    } else {
        *count = 1;
    }

    return addr + *count <= s->num_words ? addr : -1;
}

static void ocotp_reload_shadows(IMXOcotpState *s)
{
    memcpy(s->shadow, s->fuses, s->num_words * sizeof(*s->fuses));
}

static void ocotp_program(IMXOcotpState *s)
{
    unsigned count;
    int addr = ocotp_addressed_words(s, &count);

    if (FIELD_EX32(s->ctrl, HW_OCOTP_CTRL, WR_UNLOCK) != OCOTP_WR_UNLOCK_KEY ||
        addr < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: invalid fuse programming at "
                      "address 0x%x\n", object_get_typename(OBJECT(s)),
                      s->ctrl & IMX_OCOTP_GET_CLASS(s)->addr_mask);
        ocotp_set_error(s);
        return;
    }

    /* Programming can only set bits */
    for (unsigned i = 0; i < count; i++) {
        s->fuses[addr + i] |= s->data[i];
    }
    s->ctrl = FIELD_DP32(s->ctrl, HW_OCOTP_CTRL, WR_UNLOCK, 0);

    if (s->blk) {
        uint32_t le[IMX_OCOTP_DATA_REGS];

        for (unsigned i = 0; i < count; i++) {
            le[i] = cpu_to_le32(s->fuses[addr + i]);
        }
        if (blk_pwrite(s->blk, addr * sizeof(*le), count * sizeof(*le), le,
                       0) < 0) {
            qemu_log_mask(LOG_UNIMP, "%s: failed to write fuses at 0x%x\n",
                          object_get_typename(OBJECT(s)), addr);
        }
    }
}

static void ocotp_sense(IMXOcotpState *s)
{
    unsigned count;
    int addr = ocotp_addressed_words(s, &count);

    if (addr < 0) {
        ocotp_set_error(s);
        return;
    }

    for (unsigned i = 0; i < count; i++) {
        s->read_fuse_data[i] = s->fuses[addr + i];
    }
}

static void ocotp_write_ctrl(IMXOcotpState *s, uint32_t val)
{
    uint32_t reload = BIT(IMX_OCOTP_GET_CLASS(s)->reload_bit);

    s->ctrl = val;

    if (s->ctrl & reload) {
        ocotp_reload_shadows(s);
        s->ctrl &= ~reload;
    }
}

static uint32_t ocotp_apply_op(uint32_t reg, uint32_t val, unsigned op)
{
    switch (op) {
    case 1:
        return reg | val;
    case 2:
        return reg & ~val;
    case 3:
        return reg ^ val;
    default:
        return val;
    }
}

static uint64_t imx_ocotp_read(void *opaque, hwaddr offset, unsigned size)
{
    IMXOcotpState *s = opaque;
    unsigned op, idx;

    if (offset >= OCOTP_SHADOW_BASE) {
        int index = ocotp_shadow_index(s, offset);

        if (index < 0) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: bad read offset 0x%"
                          HWADDR_PRIx "\n", object_get_typename(OBJECT(s)),
                          offset);
            return 0;
        }
        return s->shadow[index];
    }

    switch (ocotp_decode(s, offset, &op, &idx)) {
    case OCOTP_CTRL:
        /* Never busy since operations complete immediately */
        return s->ctrl;
    case OCOTP_TIMING:
        return s->timing;
    case OCOTP_DATA:
        return s->data[idx];
    case OCOTP_READ_CTRL:
        return s->read_ctrl;
    case OCOTP_READ_FUSE_DATA:
        return s->read_fuse_data[idx];
    case OCOTP_SW_STICKY:
        return s->sw_sticky;
    case OCOTP_SCS:
        return s->scs;
    case OCOTP_VERSION:
        return IMX_OCOTP_GET_CLASS(s)->version;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented read at 0x%" HWADDR_PRIx
                      "\n", object_get_typename(OBJECT(s)), offset);
        return 0;
    }
}

static void imx_ocotp_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    IMXOcotpState *s = opaque;
    uint32_t val = value;
    unsigned op, idx;

    if (offset >= OCOTP_SHADOW_BASE) {
        int index = ocotp_shadow_index(s, offset);

        if (index < 0) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: bad write offset 0x%"
                          HWADDR_PRIx "\n", object_get_typename(OBJECT(s)),
                          offset);
            return;
        }
        /* Overriding shadow registers is allowed until the next reload */
        s->shadow[index] = val;
        return;
    }

    switch (ocotp_decode(s, offset, &op, &idx)) {
    case OCOTP_CTRL:
        ocotp_write_ctrl(s, ocotp_apply_op(s->ctrl, val, op));
        break;
    case OCOTP_TIMING:
        s->timing = val;
        break;
    case OCOTP_DATA:
        s->data[idx] = val;
        /* On i.MX7, writing HW_OCOTP_DATA0 programs the whole bank */
        if (idx == 0) {
            ocotp_program(s);
        }
        break;
    case OCOTP_READ_CTRL:
        if (val & OCOTP_READ_CTRL_READ_FUSE) {
            ocotp_sense(s);
        }
        s->read_ctrl = 0;
        break;
    case OCOTP_READ_FUSE_DATA:
        break;
    case OCOTP_SW_STICKY:
        /* Sticky bits can only be set until the next reset */
        s->sw_sticky |= val;
        break;
    case OCOTP_SCS:
        s->scs = ocotp_apply_op(s->scs, val, op);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented write at 0x%" HWADDR_PRIx
                      "\n", object_get_typename(OBJECT(s)), offset);
        break;
    }
}

static const MemoryRegionOps imx_ocotp_ops = {
    .read = imx_ocotp_read,
    .write = imx_ocotp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void imx_ocotp_reset_hold(Object *obj, ResetType type)
{
    IMXOcotpState *s = IMX_OCOTP(obj);

    s->ctrl = 0;
    s->timing = 0;
    memset(s->data, 0, sizeof(s->data));
    s->read_ctrl = 0;
    memset(s->read_fuse_data, 0, sizeof(s->read_fuse_data));
    s->sw_sticky = 0;
    s->scs = 0;
    ocotp_reload_shadows(s);
}

static void imx_ocotp_realize(DeviceState *dev, Error **errp)
{
    IMXOcotpState *s = IMX_OCOTP(dev);
    IMXOcotpClass *k = IMX_OCOTP_GET_CLASS(s);
    size_t size;

    s->num_words = k->num_banks * k->words_per_bank;
    size = s->num_words * sizeof(*s->fuses);
    s->fuses = g_new0(uint32_t, s->num_words);
    s->shadow = g_new0(uint32_t, s->num_words);

    if (s->blk) {
        int64_t len = blk_getlength(s->blk);

        if (len < size) {
            error_setg(errp, "%s: backing file size %" PRId64 " < %zu",
                       object_get_typename(OBJECT(s)), len, size);
            return;
        }

        if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                         BLK_PERM_ALL, errp) < 0) {
            return;
        }

        if (blk_pread(s->blk, 0, size, s->fuses, 0) < 0) {
            error_setg(errp, "%s: failed to read backing file",
                       object_get_typename(OBJECT(s)));
            return;
        }

        for (uint32_t i = 0; i < s->num_words; i++) {
            s->fuses[i] = le32_to_cpu(s->fuses[i]);
        }
    }

    memory_region_init_io(&s->iomem, OBJECT(dev), &imx_ocotp_ops, s,
                          object_get_typename(OBJECT(s)), k->mmio_size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static const VMStateDescription imx_ocotp_vmstate = {
    .name = TYPE_IMX_OCOTP,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, IMXOcotpState),
        VMSTATE_UINT32(timing, IMXOcotpState),
        VMSTATE_UINT32_ARRAY(data, IMXOcotpState, IMX_OCOTP_DATA_REGS),
        VMSTATE_UINT32(read_ctrl, IMXOcotpState),
        VMSTATE_UINT32_ARRAY(read_fuse_data, IMXOcotpState,
                             IMX_OCOTP_DATA_REGS),
        VMSTATE_UINT32(sw_sticky, IMXOcotpState),
        VMSTATE_UINT32(scs, IMXOcotpState),
        VMSTATE_VARRAY_UINT32_ALLOC(fuses, IMXOcotpState, num_words, 0,
                                    vmstate_info_uint32, uint32_t),
        VMSTATE_VARRAY_UINT32_ALLOC(shadow, IMXOcotpState, num_words, 0,
                                    vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    },
};

static const Property imx_ocotp_properties[] = {
    DEFINE_PROP_DRIVE("drive", IMXOcotpState, blk),
};

static void imx_ocotp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = imx_ocotp_realize;
    rc->phases.hold = imx_ocotp_reset_hold;
    dc->vmsd = &imx_ocotp_vmstate;
    device_class_set_props(dc, imx_ocotp_properties);
    dc->desc = "i.MX On-Chip OTP Controller";
}

/*
 * i.MX6Q/D: 16 banks of eight words. The shadow registers of banks 6 and 15
 * are preceded by holes of 0x100 and 0x80 bytes, respectively.
 */
static void imx6_ocotp_class_init(ObjectClass *klass, const void *data)
{
    IMXOcotpClass *k = IMX_OCOTP_CLASS(klass);

    k->num_banks = 16;
    k->words_per_bank = 8;
    k->addr_mask = 0x7f;
    k->error_bit = 9;
    k->reload_bit = 10;
    k->mmio_size = 16 * KiB;
    k->hole_bank[0] = 6;
    k->hole_size[0] = 0x100;
    k->hole_bank[1] = 15;
    k->hole_size[1] = 0x80;
}

/* i.MX6UL: like i.MX6Q/D, but without the hole in front of bank 15 */
static void imx6ul_ocotp_class_init(ObjectClass *klass, const void *data)
{
    IMXOcotpClass *k = IMX_OCOTP_CLASS(klass);

    k->num_banks = 16;
    k->words_per_bank = 8;
    k->addr_mask = 0x7f;
    k->error_bit = 9;
    k->reload_bit = 10;
    k->mmio_size = 4 * KiB;
    k->hole_bank[0] = 6;
    k->hole_size[0] = 0x100;
}

/* i.MX7: 16 banks of four words, programmed and sensed one bank at a time */
static void imx7_ocotp_class_init(ObjectClass *klass, const void *data)
{
    IMXOcotpClass *k = IMX_OCOTP_CLASS(klass);

    k->num_banks = 16;
    k->words_per_bank = 4;
    k->addr_mask = 0xf;
    k->error_bit = 9;
    k->reload_bit = 10;
    k->mmio_size = 64 * KiB;
    k->bank_access = true;
}

/* i.MX 8M Mini: 64 banks of four words */
static void imx8mm_ocotp_class_init(ObjectClass *klass, const void *data)
{
    IMXOcotpClass *k = IMX_OCOTP_CLASS(klass);

    k->num_banks = 64;
    k->words_per_bank = 4;
    k->addr_mask = 0xff;
    k->error_bit = 9;
    k->reload_bit = 10;
    k->mmio_size = 64 * KiB;
    k->version = 0x06000000;
}

/*
 * i.MX 8M Plus: 96 banks of four words. HW_OCOTP_CTRL[ADDR] is wider, which
 * moves the BUSY, ERROR and RELOAD_SHADOWS bits up by one.
 */
static void imx8mp_ocotp_class_init(ObjectClass *klass, const void *data)
{
    IMXOcotpClass *k = IMX_OCOTP_CLASS(klass);

    k->num_banks = 96;
    k->words_per_bank = 4;
    k->addr_mask = 0x1ff;
    k->error_bit = 10;
    k->reload_bit = 11;
    k->mmio_size = 64 * KiB;
    k->version = 0x06000000;
}

static const TypeInfo imx_ocotp_types[] = {
    {
        .name          = TYPE_IMX_OCOTP,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(IMXOcotpState),
        .class_size    = sizeof(IMXOcotpClass),
        .class_init    = imx_ocotp_class_init,
        .abstract      = true,
    }, {
        .name          = TYPE_IMX6_OCOTP,
        .parent        = TYPE_IMX_OCOTP,
        .class_init    = imx6_ocotp_class_init,
    }, {
        .name          = TYPE_IMX6UL_OCOTP,
        .parent        = TYPE_IMX_OCOTP,
        .class_init    = imx6ul_ocotp_class_init,
    }, {
        .name          = TYPE_IMX7_OCOTP,
        .parent        = TYPE_IMX_OCOTP,
        .class_init    = imx7_ocotp_class_init,
    }, {
        .name          = TYPE_IMX8MM_OCOTP,
        .parent        = TYPE_IMX_OCOTP,
        .class_init    = imx8mm_ocotp_class_init,
    }, {
        .name          = TYPE_IMX8MP_OCOTP,
        .parent        = TYPE_IMX_OCOTP,
        .class_init    = imx8mp_ocotp_class_init,
    },
};

DEFINE_TYPES(imx_ocotp_types)
