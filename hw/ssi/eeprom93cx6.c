/*
 * 93C46/56/66 Microwire serial EEPROM
 *
 * Local experiment: drives the Microwire bus of hw/nvram/eeprom93xx.c from
 * the SSI bus.  The shared model implements the instruction set (read,
 * write, erase, EWEN, EWDS, WRAL, ERAL), so this device only has to map
 * the three pins onto SSI transfers and to keep a backing image in sync.
 *
 * The image is a sequence of big endian 16 bit words, so a 512 byte image
 * describes a 93C66.  Writes reach the image when the chip select is
 * released, because that is when the EEPROM commits the cycle.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/block/block.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/nvram/eeprom93xx.h"
#include "hw/ssi/eeprom93cx6.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "system/block-backend.h"

static const Property eeprom93cx6_props[] = {
    DEFINE_PROP_DRIVE("drive", Eeprom93cx6State, blk),
};

static void eeprom93cx6_flush(Eeprom93cx6State *s)
{
    uint16_t *contents = eeprom93xx_data(s->eeprom);
    int i;

    if (!s->blk || !blk_is_writable(s->blk)) {
        return;
    }

    for (i = 0; i < s->nwords; i++) {
        uint8_t raw[2];

        if (contents[i] == s->shadow[i]) {
            continue;
        }

        s->shadow[i] = contents[i];
        raw[0] = contents[i] >> 8;
        raw[1] = contents[i] & 0xff;
        blk_pwrite(s->blk, i * 2, sizeof(raw), raw, 0);
    }
}

static void eeprom93cx6_realize(SSIPeripheral *dev, Error **errp)
{
    Eeprom93cx6State *s = EEPROM93CX6(dev);
    uint8_t raw[EEPROM93CX6_MAX_WORDS * 2];
    uint16_t nwords = EEPROM93CX6_MAX_WORDS;
    int64_t len;
    int i;

    if (s->blk) {
        len = blk_getlength(s->blk);
        if (len < 2 * 64 || len > sizeof(raw) || !is_power_of_2(len)) {
            error_setg(errp, "invalid %s image size %" PRId64
                       ", expected a power of two between 128 and 512 bytes",
                       object_get_typename(OBJECT(dev)), len);
            return;
        }
        nwords = len / 2;
    }

    s->nwords = nwords;
    s->eeprom = eeprom93xx_new(DEVICE(dev), nwords);
    memset(eeprom93xx_data(s->eeprom), 0xff, nwords * 2);

    if (s->blk) {
        if (blk_pread(s->blk, 0, nwords * 2, raw, 0) < 0) {
            error_setg(errp, "could not read the %s image",
                       object_get_typename(OBJECT(dev)));
            eeprom93xx_free(DEVICE(dev), s->eeprom);
            s->eeprom = NULL;
            return;
        }

        for (i = 0; i < nwords; i++) {
            eeprom93xx_data(s->eeprom)[i] = (raw[2 * i] << 8) | raw[2 * i + 1];
        }

        blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_ALL, NULL);
        if (!blk_is_writable(s->blk)) {
            error_report_once("%s: image is not writable, writes are discarded",
                              object_get_typename(OBJECT(dev)));
        }
    }

    memcpy(s->shadow, eeprom93xx_data(s->eeprom), nwords * 2);
}

static void eeprom93cx6_unrealize(DeviceState *dev)
{
    Eeprom93cx6State *s = EEPROM93CX6(dev);

    eeprom93xx_free(dev, s->eeprom);
}

static uint32_t eeprom93cx6_transfer(SSIPeripheral *dev, uint32_t value)
{
    Eeprom93cx6State *s = EEPROM93CX6(dev);
    uint32_t ret = 0;
    int i;

    /* Microwire shifts MSB first, one byte per SSI transfer. */
    for (i = 7; i >= 0; i--) {
        int di = (value >> i) & 1;

        eeprom93xx_write(s->eeprom, 1, 0, di);
        /* The rising clock edge shifts the data in and the data out. */
        eeprom93xx_write(s->eeprom, 1, 1, di);
        ret |= (eeprom93xx_read(s->eeprom) & 1) << i;
    }

    return ret;
}

static int eeprom93cx6_set_cs(SSIPeripheral *dev, bool select)
{
    Eeprom93cx6State *s = EEPROM93CX6(dev);

    /*
     * The SSI layer passes the level of the chip select line, so a high
     * level releases the EEPROM.  Releasing it ends the cycle, which is
     * also when a write or erase is committed.
     */
    eeprom93xx_write(s->eeprom, !select, 0, 0);

    if (select) {
        eeprom93cx6_flush(s);
    }

    return 0;
}

static void eeprom93cx6_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *sc = SSI_PERIPHERAL_CLASS(klass);

    dc->unrealize = eeprom93cx6_unrealize;
    dc->user_creatable = false;
    device_class_set_props(dc, eeprom93cx6_props);
    sc->realize = eeprom93cx6_realize;
    sc->transfer = eeprom93cx6_transfer;
    sc->set_cs = eeprom93cx6_set_cs;
    sc->cs_polarity = SSI_CS_LOW;
}

static const TypeInfo eeprom93cx6_types[] = {
    {
        .name          = TYPE_EEPROM93CX6,
        .parent        = TYPE_SSI_PERIPHERAL,
        .instance_size = sizeof(Eeprom93cx6State),
        .class_init    = eeprom93cx6_class_init,
    },
};

DEFINE_TYPES(eeprom93cx6_types)
