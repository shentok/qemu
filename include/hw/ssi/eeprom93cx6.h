/*
 * 93C46/56/66 Microwire serial EEPROM
 *
 * Local experiment: exposes the Microwire EEPROM of hw/nvram/eeprom93xx.c
 * on the SSI bus.  The bit timings and the instruction state machine live
 * in the shared model, this device only drives its three pins.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SSI_EEPROM93CX6_H
#define HW_SSI_EEPROM93CX6_H

#include "hw/ssi/ssi.h"
#include "hw/nvram/eeprom93xx.h"
#include "qemu/typedefs.h"
#include "qom/object.h"

#define TYPE_EEPROM93CX6 "93cx6"
OBJECT_DECLARE_SIMPLE_TYPE(Eeprom93cx6State, EEPROM93CX6)

/* Largest supported member: a 93C66 with 16 bit words, 512 bytes. */
#define EEPROM93CX6_MAX_WORDS 256

struct Eeprom93cx6State {
    SSIPeripheral parent_obj;

    eeprom_t *eeprom;
    BlockBackend *blk;
    uint16_t nwords;

    /* Contents as last written to the image, to avoid rewriting it. */
    uint16_t shadow[EEPROM93CX6_MAX_WORDS];
};

#endif
