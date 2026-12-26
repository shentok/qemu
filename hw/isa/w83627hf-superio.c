/*
 * Winbond W83627HF Super I/O
 *
 * The floppy, parallel and serial ports can be moved and disabled. Changing
 * their IRQs and DMA channels has no effect. The keyboard controller is always
 * present and all other logical devices are storage without function.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qapi/error.h"
#include "hw/block/fdc.h"
#include "hw/char/parallel-isa.h"
#include "hw/char/serial-isa.h"
#include "hw/core/qdev-properties.h"
#include "hw/isa/superio.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(W83627HFState, W83627HF_SUPERIO)

#define W83627HF_KEY_ENTER      0x87    /* to be written twice */
#define W83627HF_KEY_EXIT       0xaa

/* global registers */
#define W83627HF_LDN            0x07
#define W83627HF_DEVICE_ID      0x20
#define W83627HF_REVISION       0x21

/* registers of each logical device */
#define W83627HF_LDN_REGS       0x30
#define W83627HF_ENABLE         0x30
#define W83627HF_IOBASE         0x60

enum {
    W83627HF_LDN_FDC,
    W83627HF_LDN_PARALLEL,
    W83627HF_LDN_UART_A,
    W83627HF_LDN_UART_B,
    W83627HF_LDN_KBC = 5,
    W83627HF_NUM_LDNS = 12,
};

struct W83627HFState {
    ISASuperIODevice parent_obj;

    MemoryRegion io;
    uint16_t config_port;

    uint8_t keys;       /* number of enter keys seen, 2: configuration mode */
    uint8_t index;
    uint8_t global[W83627HF_LDN_REGS];
    uint8_t ldn[W83627HF_NUM_LDNS][0x100 - W83627HF_LDN_REGS];
};

static uint8_t *w83627hf_ldn_reg(W83627HFState *s, int ldn, uint8_t reg)
{
    return &s->ldn[ldn][reg - W83627HF_LDN_REGS];
}

static void w83627hf_update(W83627HFState *s)
{
    ISASuperIODevice *sio = ISA_SUPERIO(s);
    int ldn;

    for (ldn = W83627HF_LDN_FDC; ldn <= W83627HF_LDN_UART_B; ldn++) {
        uint16_t base = lduw_be_p(w83627hf_ldn_reg(s, ldn, W83627HF_IOBASE));
        bool enable = (*w83627hf_ldn_reg(s, ldn, W83627HF_ENABLE) & 1) && base;

        switch (ldn) {
        case W83627HF_LDN_FDC:
            isa_fdc_set_enabled(sio->floppy, enable);
            if (enable) {
                isa_fdc_set_iobase(sio->floppy, base);
            }
            break;
        case W83627HF_LDN_PARALLEL:
            isa_parallel_set_enabled(sio->parallel[0], enable);
            if (enable) {
                isa_parallel_set_iobase(sio->parallel[0], base);
            }
            break;
        default: {
            ISADevice *uart = sio->serial[ldn - W83627HF_LDN_UART_A];

            isa_serial_set_enabled(uart, enable);
            if (enable) {
                isa_serial_set_iobase(uart, base);
            }
            break;
        }
        }
    }
}

static uint64_t w83627hf_read(void *opaque, hwaddr addr, unsigned size)
{
    W83627HFState *s = opaque;
    uint8_t ldn = s->global[W83627HF_LDN];

    if (s->keys < 2) {
        return 0xff;
    }
    if (addr == 0) {
        return s->index;
    }
    if (s->index < W83627HF_LDN_REGS) {
        return s->global[s->index];
    }
    return ldn < W83627HF_NUM_LDNS ? *w83627hf_ldn_reg(s, ldn, s->index) : 0xff;
}

static void w83627hf_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    W83627HFState *s = opaque;
    uint8_t ldn = s->global[W83627HF_LDN];

    if (addr == 0) {
        if (s->keys < 2) {
            s->keys = val == W83627HF_KEY_ENTER ? s->keys + 1 : 0;
        } else if (val == W83627HF_KEY_EXIT) {
            s->keys = 0;
        } else {
            s->index = val;
        }
        return;
    }

    if (s->keys < 2) {
        return;
    }

    if (s->index < W83627HF_LDN_REGS) {
        if (s->index != W83627HF_DEVICE_ID && s->index != W83627HF_REVISION) {
            s->global[s->index] = val;
        }
    } else if (ldn < W83627HF_NUM_LDNS) {
        *w83627hf_ldn_reg(s, ldn, s->index) = val;
        if (s->index == W83627HF_ENABLE ||
            s->index == W83627HF_IOBASE || s->index == W83627HF_IOBASE + 1) {
            w83627hf_update(s);
        }
    }
}

static const MemoryRegionOps w83627hf_ops = {
    .read = w83627hf_read,
    .write = w83627hf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void w83627hf_reset_hold(Object *obj, ResetType type)
{
    static const struct {
        uint8_t ldn;
        uint16_t iobase;
        uint8_t irq;
    } defaults[] = {
        { W83627HF_LDN_FDC, 0x3f0, 6 },
        { W83627HF_LDN_PARALLEL, 0x378, 7 },
        { W83627HF_LDN_UART_A, 0x3f8, 4 },
        { W83627HF_LDN_UART_B, 0x2f8, 3 },
        { W83627HF_LDN_KBC, 0x60, 1 },
    };
    W83627HFState *s = W83627HF_SUPERIO(obj);
    int i;

    s->keys = 0;
    s->index = 0;
    memset(s->global, 0, sizeof(s->global));
    memset(s->ldn, 0, sizeof(s->ldn));
    s->global[W83627HF_DEVICE_ID] = 0x52;
    s->global[W83627HF_REVISION] = 0x17;

    for (i = 0; i < ARRAY_SIZE(defaults); i++) {
        *w83627hf_ldn_reg(s, defaults[i].ldn, W83627HF_ENABLE) = 1;
        stw_be_p(w83627hf_ldn_reg(s, defaults[i].ldn, W83627HF_IOBASE),
                 defaults[i].iobase);
        *w83627hf_ldn_reg(s, defaults[i].ldn, 0x70) = defaults[i].irq;
    }
    w83627hf_update(s);
}

static void w83627hf_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    W83627HFState *s = W83627HF_SUPERIO(dev);

    ISA_SUPERIO_GET_CLASS(s)->parent_realize(dev, errp);
    if (*errp) {
        return;
    }

    memory_region_init_io(&s->io, OBJECT(s), &w83627hf_ops, s, "w83627hf", 2);
    isa_register_ioport(ISA_DEVICE(s), &s->io, s->config_port);
}

static uint16_t w83627hf_serial_iobase(ISASuperIODevice *sio, uint8_t index)
{
    return index ? 0x2f8 : 0x3f8;
}

static unsigned int w83627hf_serial_irq(ISASuperIODevice *sio, uint8_t index)
{
    return index ? 3 : 4;
}

static int w83627hf_post_load(void *opaque, int version_id)
{
    w83627hf_update(opaque);
    return 0;
}

static const VMStateDescription vmstate_w83627hf = {
    .name = TYPE_W83627HF_SUPERIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = w83627hf_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(keys, W83627HFState),
        VMSTATE_UINT8(index, W83627HFState),
        VMSTATE_UINT8_ARRAY(global, W83627HFState, W83627HF_LDN_REGS),
        VMSTATE_UINT8_2DARRAY(ldn, W83627HFState, W83627HF_NUM_LDNS,
                              0x100 - W83627HF_LDN_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static const Property w83627hf_props[] = {
    /* 0x2e or 0x4e, selected by a strap pin */
    DEFINE_PROP_UINT16("config-port", W83627HFState, config_port, 0x2e),
};

static void w83627hf_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ISASuperIOClass *sc = ISA_SUPERIO_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    device_class_set_parent_realize(dc, w83627hf_realize, &sc->parent_realize);
    device_class_set_props(dc, w83627hf_props);
    dc->vmsd = &vmstate_w83627hf;
    dc->desc = "Winbond W83627HF Super I/O";
    rc->phases.hold = w83627hf_reset_hold;

    /* the devices default to the standard addresses if there is just one */
    sc->floppy.count = 1;
    sc->parallel.count = 1;
    sc->serial = (ISASuperIOFuncs){
        .count = 2,
        .get_iobase = w83627hf_serial_iobase,
        .get_irq = w83627hf_serial_irq,
    };
}

static const TypeInfo w83627hf_types[] = {
    {
        .name          = TYPE_W83627HF_SUPERIO,
        .parent        = TYPE_ISA_SUPERIO,
        .instance_size = sizeof(W83627HFState),
        .class_size    = sizeof(ISASuperIOClass),
        .class_init    = w83627hf_class_init,
    },
};

DEFINE_TYPES(w83627hf_types)
