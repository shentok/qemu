/*
 * Attansic ATXP1 voltage controller
 *
 * Only what the ABit NF7 BIOS needs is modelled, and all of it is inferred from
 * the BIOS code rather than a data sheet. It programs registers 5, 7 and 8,
 * halts, and expects the board to reset; the last write is assumed to do that.
 * After the reset it only continues booting if bit 7 of register 8 or bit 5 of
 * register 0 is set, so the latter is assumed to report the chip's own reset.
 * The registers keep their values across a system reset.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/i2c/smbus_slave.h"
#include "migration/vmstate.h"
#include "system/runstate.h"

#define TYPE_ATXP1 "atxp1"

#define ATXP1_NUM_REGS      16
#define ATXP1_STATUS_REG    0
#define ATXP1_RESET_REG     8

#define ATXP1_STATUS_DID_RESET  0x20

OBJECT_DECLARE_SIMPLE_TYPE(ATXP1State, ATXP1)

struct ATXP1State {
    SMBusDevice parent_obj;

    uint8_t regs[ATXP1_NUM_REGS];
    uint8_t index;
};

static uint8_t atxp1_receive_byte(SMBusDevice *dev)
{
    ATXP1State *s = ATXP1(dev);

    return s->regs[s->index++ % ATXP1_NUM_REGS];
}

static int atxp1_write_data(SMBusDevice *dev, uint8_t *buf, uint8_t len)
{
    ATXP1State *s = ATXP1(dev);
    int i;

    s->index = buf[0];
    for (i = 1; i < len; i++) {
        uint8_t reg = s->index++ % ATXP1_NUM_REGS;

        s->regs[reg] = buf[i];
        if (reg == ATXP1_RESET_REG) {
            s->regs[ATXP1_STATUS_REG] |= ATXP1_STATUS_DID_RESET;
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        }
    }

    return 0;
}

static void atxp1_reset_hold(Object *obj, ResetType type)
{
    ATXP1State *s = ATXP1(obj);

    s->index = 0;
}

static const VMStateDescription vmstate_atxp1 = {
    .name = TYPE_ATXP1,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_SMBUS_DEVICE(parent_obj, ATXP1State),
        VMSTATE_UINT8_ARRAY(regs, ATXP1State, ATXP1_NUM_REGS),
        VMSTATE_UINT8(index, ATXP1State),
        VMSTATE_END_OF_LIST()
    }
};

static void atxp1_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SMBusDeviceClass *sc = SMBUS_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = atxp1_reset_hold;
    sc->receive_byte = atxp1_receive_byte;
    sc->write_data = atxp1_write_data;
    dc->vmsd = &vmstate_atxp1;
}

static const TypeInfo atxp1_types[] = {
    {
        .name          = TYPE_ATXP1,
        .parent        = TYPE_SMBUS_DEVICE,
        .instance_size = sizeof(ATXP1State),
        .class_init    = atxp1_class_init,
    },
};

DEFINE_TYPES(atxp1_types)
