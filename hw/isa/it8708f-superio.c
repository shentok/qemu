/*
 * ITE IT8708F Super I/O
 *
 * The register layout and defaults follow coreboot's superiotool.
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
#include "hw/isa/superio.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(IT8708FState, IT8708F_SUPERIO)

/* global registers */
#define IT8708F_CONFIG         0x02
#define   IT8708F_CONFIG_EXIT    0x02
#define IT8708F_LDN            0x07
#define IT8708F_DEVICE_ID1     0x20
#define IT8708F_DEVICE_ID2     0x21

/* registers of each logical device */
#define IT8708F_LDN_REGS       0x30
#define IT8708F_ENABLE         0x30
#define IT8708F_IOBASE         0x60

enum {
    IT8708F_LDN_FDC,
    IT8708F_LDN_UART_A,
    IT8708F_LDN_UART_B,
    IT8708F_LDN_PARALLEL,
    IT8708F_LDN_KBC = 5,
    IT8708F_LDN_MOUSE,
    IT8708F_NUM_LDNS = 11,
};

struct IT8708FState {
    ISASuperIODevice parent_obj;

    MemoryRegion io;

    bool config_mode;
    uint32_t keys;      /* the last four bytes written outside of it */
    uint8_t index;
    uint8_t global[IT8708F_LDN_REGS];
    uint8_t ldn[IT8708F_NUM_LDNS][0x100 - IT8708F_LDN_REGS];
};

static uint8_t *it8708f_ldn_reg(IT8708FState *s, int ldn, uint8_t reg)
{
    return &s->ldn[ldn][reg - IT8708F_LDN_REGS];
}

static void it8708f_update(IT8708FState *s)
{
    ISASuperIODevice *sio = ISA_SUPERIO(s);
    int ldn;

    for (ldn = IT8708F_LDN_FDC; ldn <= IT8708F_LDN_PARALLEL; ldn++) {
        uint16_t base = lduw_be_p(it8708f_ldn_reg(s, ldn, IT8708F_IOBASE));
        bool enable = (*it8708f_ldn_reg(s, ldn, IT8708F_ENABLE) & 1) && base;

        switch (ldn) {
        case IT8708F_LDN_FDC:
            isa_fdc_set_enabled(sio->floppy, enable);
            if (enable) {
                isa_fdc_set_iobase(sio->floppy, base);
            }
            break;
        case IT8708F_LDN_PARALLEL:
            isa_parallel_set_enabled(sio->parallel[0], enable);
            if (enable) {
                isa_parallel_set_iobase(sio->parallel[0], base);
            }
            break;
        default: {
            ISADevice *uart = sio->serial[ldn - IT8708F_LDN_UART_A];

            isa_serial_set_enabled(uart, enable);
            if (enable) {
                isa_serial_set_iobase(uart, base);
            }
            break;
        }
        }
    }
}

static uint64_t it8708f_read(void *opaque, hwaddr addr, unsigned size)
{
    IT8708FState *s = opaque;
    uint8_t ldn = s->global[IT8708F_LDN];

    if (!s->config_mode) {
        return 0xff;
    }
    if (addr == 0) {
        return s->index;
    }
    if (s->index < IT8708F_LDN_REGS) {
        return s->global[s->index];
    }
    return ldn < IT8708F_NUM_LDNS ? *it8708f_ldn_reg(s, ldn, s->index) : 0xff;
}

static void it8708f_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    IT8708FState *s = opaque;
    uint8_t ldn = s->global[IT8708F_LDN];

    if (!s->config_mode) {
        if (addr == 0) {
            s->keys = s->keys << 8 | val;
            s->config_mode = (s->keys & 0xffff) == 0x8787 ||
                             s->keys == 0x87015555;
        }
        return;
    }

    if (addr == 0) {
        s->index = val;
        return;
    }

    if (s->index == IT8708F_CONFIG) {
        if (val & IT8708F_CONFIG_EXIT) {
            s->config_mode = false;
            s->keys = 0;
        }
        return;
    }

    if (s->index < IT8708F_LDN_REGS) {
        if (s->index != IT8708F_DEVICE_ID1 && s->index != IT8708F_DEVICE_ID2) {
            s->global[s->index] = val;
        }
    } else if (ldn < IT8708F_NUM_LDNS) {
        *it8708f_ldn_reg(s, ldn, s->index) = val;
        if (s->index == IT8708F_ENABLE ||
            s->index == IT8708F_IOBASE || s->index == IT8708F_IOBASE + 1) {
            it8708f_update(s);
        }
    }
}

static const MemoryRegionOps it8708f_ops = {
    .read = it8708f_read,
    .write = it8708f_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void it8708f_reset_hold(Object *obj, ResetType type)
{
    static const struct {
        uint8_t ldn;
        uint16_t iobase;
        uint8_t irq;
    } defaults[] = {
        { IT8708F_LDN_FDC, 0x3f0, 6 },
        { IT8708F_LDN_UART_A, 0x3f8, 4 },
        { IT8708F_LDN_UART_B, 0x2f8, 3 },
        { IT8708F_LDN_PARALLEL, 0x378, 7 },
        { IT8708F_LDN_KBC, 0x60, 1 },
        { IT8708F_LDN_MOUSE, 0, 12 },
    };
    IT8708FState *s = IT8708F_SUPERIO(obj);
    int i;

    s->config_mode = false;
    s->keys = 0;
    s->index = 0;
    memset(s->global, 0, sizeof(s->global));
    memset(s->ldn, 0, sizeof(s->ldn));
    s->global[IT8708F_DEVICE_ID1] = 0x87;
    s->global[IT8708F_DEVICE_ID2] = 0x08;

    for (i = 0; i < ARRAY_SIZE(defaults); i++) {
        stw_be_p(it8708f_ldn_reg(s, defaults[i].ldn, IT8708F_IOBASE),
                 defaults[i].iobase);
        *it8708f_ldn_reg(s, defaults[i].ldn, 0x70) = defaults[i].irq;
    }
    /* everything else is off until firmware enables it */
    *it8708f_ldn_reg(s, IT8708F_LDN_KBC, IT8708F_ENABLE) = 1;
    it8708f_update(s);
}

static void it8708f_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    IT8708FState *s = IT8708F_SUPERIO(dev);

    ISA_SUPERIO_GET_CLASS(s)->parent_realize(dev, errp);
    if (*errp) {
        return;
    }

    memory_region_init_io(&s->io, OBJECT(s), &it8708f_ops, s, "it8708f", 2);
    isa_register_ioport(ISA_DEVICE(s), &s->io, 0x2e);
}

static uint16_t it8708f_serial_iobase(ISASuperIODevice *sio, uint8_t index)
{
    return index ? 0x2f8 : 0x3f8;
}

static unsigned int it8708f_serial_irq(ISASuperIODevice *sio, uint8_t index)
{
    return index ? 3 : 4;
}

static int it8708f_post_load(void *opaque, int version_id)
{
    it8708f_update(opaque);
    return 0;
}

static const VMStateDescription vmstate_it8708f = {
    .name = TYPE_IT8708F_SUPERIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = it8708f_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(config_mode, IT8708FState),
        VMSTATE_UINT32(keys, IT8708FState),
        VMSTATE_UINT8(index, IT8708FState),
        VMSTATE_UINT8_ARRAY(global, IT8708FState, IT8708F_LDN_REGS),
        VMSTATE_UINT8_2DARRAY(ldn, IT8708FState, IT8708F_NUM_LDNS,
                              0x100 - IT8708F_LDN_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static void it8708f_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ISASuperIOClass *sc = ISA_SUPERIO_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    device_class_set_parent_realize(dc, it8708f_realize, &sc->parent_realize);
    dc->vmsd = &vmstate_it8708f;
    dc->desc = "ITE IT8708F Super I/O";
    rc->phases.hold = it8708f_reset_hold;

    /* the devices default to the standard addresses if there is just one */
    sc->floppy.count = 1;
    sc->parallel.count = 1;
    sc->serial = (ISASuperIOFuncs){
        .count = 2,
        .get_iobase = it8708f_serial_iobase,
        .get_irq = it8708f_serial_irq,
    };
}

static const TypeInfo it8708f_types[] = {
    {
        .name          = TYPE_IT8708F_SUPERIO,
        .parent        = TYPE_ISA_SUPERIO,
        .instance_size = sizeof(IT8708FState),
        .class_size    = sizeof(ISASuperIOClass),
        .class_init    = it8708f_class_init,
    },
};

DEFINE_TYPES(it8708f_types)
