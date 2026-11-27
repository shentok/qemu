/*
 * i.MX On-Chip OTP Controller
 *
 * Copyright (c) 2026 Bernhard Beschow <shentey@gmail.com>
 *
 * Models the fuse array, the shadow registers and the programming and direct
 * read interfaces of the OCOTP controller found in various i.MX SoCs. The
 * variants differ in the size of the fuse array and in the layout of
 * HW_OCOTP_CTRL, which are class parameters.
 *
 * Fuses can be backed by a block device to make programmed fuses persistent,
 * with four bytes in little endian order per fuse word. The shadow registers
 * are loaded from the fuses on reset or when requested via
 * HW_OCOTP_CTRL[RELOAD_SHADOWS].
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
REG32(HW_OCOTP_READ_CTRL, 0x030)
    FIELD(HW_OCOTP_READ_CTRL, READ_FUSE, 0, 1)
REG32(HW_OCOTP_READ_FUSE_DATA, 0x040)
REG32(HW_OCOTP_SW_STICKY, 0x050)
REG32(HW_OCOTP_SCS, 0x060)
REG32(HW_OCOTP_SCS_SET, 0x064)
REG32(HW_OCOTP_SCS_CLR, 0x068)
REG32(HW_OCOTP_SCS_TOG, 0x06c)
REG32(HW_OCOTP_VERSION, 0x090)

#define OCOTP_SHADOW_BASE       0x400
#define OCOTP_SHADOW_STRIDE     0x10
#define OCOTP_WR_UNLOCK_KEY     0x3e77

static void ocotp_reload_shadows(IMXOcotpState *s)
{
    memcpy(s->shadow, s->fuses, s->num_words * sizeof(*s->fuses));
}

static void ocotp_set_error(IMXOcotpState *s)
{
    s->ctrl |= BIT(IMX_OCOTP_GET_CLASS(s)->error_bit);
}

/* Fuse word addressed by HW_OCOTP_CTRL[ADDR], or -1 if out of range */
static int ocotp_addressed_word(IMXOcotpState *s)
{
    uint32_t addr = s->ctrl & IMX_OCOTP_GET_CLASS(s)->addr_mask;

    return addr < s->num_words ? addr : -1;
}

static void ocotp_program(IMXOcotpState *s, uint32_t val)
{
    int addr = ocotp_addressed_word(s);

    if (FIELD_EX32(s->ctrl, HW_OCOTP_CTRL, WR_UNLOCK) != OCOTP_WR_UNLOCK_KEY ||
        addr < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: invalid fuse programming at "
                      "address 0x%x\n", object_get_typename(OBJECT(s)),
                      s->ctrl & IMX_OCOTP_GET_CLASS(s)->addr_mask);
        ocotp_set_error(s);
        return;
    }

    /* Programming can only set bits */
    s->fuses[addr] |= val;
    s->ctrl = FIELD_DP32(s->ctrl, HW_OCOTP_CTRL, WR_UNLOCK, 0);

    if (s->blk) {
        uint32_t le = cpu_to_le32(s->fuses[addr]);

        if (blk_pwrite(s->blk, addr * sizeof(le), sizeof(le), &le, 0) < 0) {
            qemu_log_mask(LOG_UNIMP, "%s: failed to write fuse 0x%x\n",
                          object_get_typename(OBJECT(s)), addr);
        }
    }
}

static void ocotp_sense(IMXOcotpState *s)
{
    int addr = ocotp_addressed_word(s);

    if (addr < 0) {
        ocotp_set_error(s);
        return;
    }

    s->read_fuse_data = s->fuses[addr];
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

/* Index of the fuse word whose shadow register is at @offset, or -1 */
static int ocotp_shadow_index(IMXOcotpState *s, hwaddr offset)
{
    uint32_t index = (offset - OCOTP_SHADOW_BASE) / OCOTP_SHADOW_STRIDE;

    if (offset % OCOTP_SHADOW_STRIDE || index >= s->num_words) {
        return -1;
    }

    return index;
}

static uint64_t imx_ocotp_read(void *opaque, hwaddr offset, unsigned size)
{
    IMXOcotpState *s = opaque;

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

    switch (offset) {
    case A_HW_OCOTP_CTRL:
    case A_HW_OCOTP_CTRL_SET:
    case A_HW_OCOTP_CTRL_CLR:
    case A_HW_OCOTP_CTRL_TOG:
        /* Never busy since operations complete immediately */
        return s->ctrl;
    case A_HW_OCOTP_TIMING:
        return s->timing;
    case A_HW_OCOTP_DATA:
        return s->data;
    case A_HW_OCOTP_READ_CTRL:
        return s->read_ctrl;
    case A_HW_OCOTP_READ_FUSE_DATA:
        return s->read_fuse_data;
    case A_HW_OCOTP_SW_STICKY:
        return s->sw_sticky;
    case A_HW_OCOTP_SCS:
    case A_HW_OCOTP_SCS_SET:
    case A_HW_OCOTP_SCS_CLR:
    case A_HW_OCOTP_SCS_TOG:
        return s->scs;
    case A_HW_OCOTP_VERSION:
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

    switch (offset) {
    case A_HW_OCOTP_CTRL:
        ocotp_write_ctrl(s, val);
        break;
    case A_HW_OCOTP_CTRL_SET:
        ocotp_write_ctrl(s, s->ctrl | val);
        break;
    case A_HW_OCOTP_CTRL_CLR:
        ocotp_write_ctrl(s, s->ctrl & ~val);
        break;
    case A_HW_OCOTP_CTRL_TOG:
        ocotp_write_ctrl(s, s->ctrl ^ val);
        break;
    case A_HW_OCOTP_TIMING:
        s->timing = val;
        break;
    case A_HW_OCOTP_DATA:
        s->data = val;
        ocotp_program(s, val);
        break;
    case A_HW_OCOTP_READ_CTRL:
        if (FIELD_EX32(val, HW_OCOTP_READ_CTRL, READ_FUSE)) {
            ocotp_sense(s);
        }
        s->read_ctrl = 0;
        break;
    case A_HW_OCOTP_SW_STICKY:
        /* Sticky bits can only be set until the next reset */
        s->sw_sticky |= val;
        break;
    case A_HW_OCOTP_SCS:
        s->scs = val;
        break;
    case A_HW_OCOTP_SCS_SET:
        s->scs |= val;
        break;
    case A_HW_OCOTP_SCS_CLR:
        s->scs &= ~val;
        break;
    case A_HW_OCOTP_SCS_TOG:
        s->scs ^= val;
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
    s->data = 0;
    s->read_ctrl = 0;
    s->read_fuse_data = 0;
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
        VMSTATE_UINT32(data, IMXOcotpState),
        VMSTATE_UINT32(read_ctrl, IMXOcotpState),
        VMSTATE_UINT32(read_fuse_data, IMXOcotpState),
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
