/*
 * NVIDIA nForce2 MCP2 SMBus controller
 *
 * The function contains two independent hosts whose register layout follows
 * the ACPI SMBus host controller. The layout matches the one used by the
 * i2c-nforce2 driver of Linux.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/range.h"
#include "hw/i2c/smbus_master.h"
#include "hw/i2c/smbus_nforce2.h"
#include "hw/pci/pci_device.h"
#include "migration/vmstate.h"

#define NFORCE2_SMBUS_HOSTS     2
#define NFORCE2_SMBUS_IO_SIZE   0x40

/* config space */
#define NFORCE2_SMBUS_BASE      0x50

/* host registers */
#define SMB_PRTCL   0x00
#define SMB_STS     0x01
#define SMB_ADDR    0x02
#define SMB_CMD     0x03
#define SMB_DATA    0x04
#define SMB_BCNT    0x24

#define SMB_STS_DONE            0x80
#define SMB_STS_ADDR_NACK       0x10
#define SMB_STS_UNSUPPORTED     0x19

#define SMB_PRTCL_READ          0x01
#define SMB_PRTCL_QUICK         0x02
#define SMB_PRTCL_BYTE          0x04
#define SMB_PRTCL_BYTE_DATA     0x06
#define SMB_PRTCL_WORD_DATA     0x08
#define SMB_PRTCL_BLOCK_DATA    0x0a
#define SMB_PRTCL_MASK          0x7e

#define SMB_BLOCK_MAX           32

typedef struct NForce2SMBusHost {
    MemoryRegion io;
    I2CBus *bus;
    uint8_t regs[NFORCE2_SMBUS_IO_SIZE];
} NForce2SMBusHost;

OBJECT_DECLARE_SIMPLE_TYPE(NForce2SMBusState, NFORCE2_SMBUS)

struct NForce2SMBusState {
    PCIDevice parent_obj;

    NForce2SMBusHost host[NFORCE2_SMBUS_HOSTS];
};

/*
 * Some vendor BIOSes ignore the status, so data read from an absent device
 * must be 0 for them to see that it is missing.
 */
static void nforce2_smbus_transfer(NForce2SMBusHost *h, uint8_t prtcl)
{
    bool read = prtcl & SMB_PRTCL_READ;
    uint8_t addr = h->regs[SMB_ADDR] >> 1;
    uint8_t cmd = h->regs[SMB_CMD];
    uint8_t *data = h->regs + SMB_DATA;
    uint8_t status = 0;
    int ret = 0;

    switch (prtcl & SMB_PRTCL_MASK) {
    case SMB_PRTCL_QUICK:
        ret = smbus_quick_command(h->bus, addr, read);
        break;
    case SMB_PRTCL_BYTE:
        if (read) {
            ret = smbus_receive_byte(h->bus, addr);
            data[0] = MAX(ret, 0);
        } else {
            ret = smbus_send_byte(h->bus, addr, cmd);
        }
        break;
    case SMB_PRTCL_BYTE_DATA:
        if (read) {
            ret = smbus_read_byte(h->bus, addr, cmd);
            data[0] = MAX(ret, 0);
        } else {
            ret = smbus_write_byte(h->bus, addr, cmd, data[0]);
        }
        break;
    case SMB_PRTCL_WORD_DATA:
        if (read) {
            ret = smbus_read_word(h->bus, addr, cmd);
            stw_le_p(data, MAX(ret, 0));
        } else {
            ret = smbus_write_word(h->bus, addr, cmd, lduw_le_p(data));
        }
        break;
    case SMB_PRTCL_BLOCK_DATA:
        if (read) {
            ret = smbus_read_block(h->bus, addr, cmd, data, SMB_BLOCK_MAX,
                                   true, true);
            h->regs[SMB_BCNT] = MAX(ret, 0);
        } else {
            ret = smbus_write_block(h->bus, addr, cmd, data,
                                    MIN(h->regs[SMB_BCNT], SMB_BLOCK_MAX),
                                    true);
        }
        break;
    default:
        status = SMB_STS_UNSUPPORTED;
        break;
    }

    if (ret < 0) {
        status = SMB_STS_ADDR_NACK;
    }
    /* The MSI K7N2 BIOS retries forever if both are reported at once */
    h->regs[SMB_STS] = status ?: SMB_STS_DONE;
}

static uint64_t nforce2_smbus_read(void *opaque, hwaddr addr, unsigned size)
{
    NForce2SMBusHost *h = opaque;

    return h->regs[addr];
}

static void nforce2_smbus_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    NForce2SMBusHost *h = opaque;

    switch (addr) {
    case SMB_PRTCL:
        if (val) {
            nforce2_smbus_transfer(h, val);
        }
        break;
    case SMB_STS:
        h->regs[SMB_STS] &= ~val;
        break;
    default:
        h->regs[addr] = val;
        break;
    }
}

static const MemoryRegionOps nforce2_smbus_ops = {
    .read = nforce2_smbus_read,
    .write = nforce2_smbus_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void nforce2_smbus_update_io(NForce2SMBusState *s)
{
    PCIDevice *d = PCI_DEVICE(s);
    bool enabled = pci_get_word(d->config + PCI_COMMAND) & PCI_COMMAND_IO;
    int i;

    memory_region_transaction_begin();
    for (i = 0; i < NFORCE2_SMBUS_HOSTS; i++) {
        uint16_t base = pci_get_word(d->config + NFORCE2_SMBUS_BASE + i * 4) &
                        ~(NFORCE2_SMBUS_IO_SIZE - 1);

        memory_region_set_address(&s->host[i].io, base);
        memory_region_set_enabled(&s->host[i].io, enabled && base);
    }
    memory_region_transaction_commit();
}

static void nforce2_smbus_config_write(PCIDevice *d, uint32_t address,
                                       uint32_t val, int len)
{
    pci_default_write_config(d, address, val, len);

    if (range_covers_byte(address, len, PCI_COMMAND) ||
        ranges_overlap(address, len, NFORCE2_SMBUS_BASE,
                       NFORCE2_SMBUS_HOSTS * 4)) {
        nforce2_smbus_update_io(NFORCE2_SMBUS(d));
    }
}

static void nforce2_smbus_reset_hold(Object *obj, ResetType type)
{
    NForce2SMBusState *s = NFORCE2_SMBUS(obj);
    PCIDevice *d = PCI_DEVICE(obj);
    int i;

    memset(d->config + PCI_CONFIG_HEADER_SIZE, 0,
           PCI_CONFIG_SPACE_SIZE - PCI_CONFIG_HEADER_SIZE);
    for (i = 0; i < NFORCE2_SMBUS_HOSTS; i++) {
        /* bit 0 marks the base address as an I/O address */
        pci_set_long(d->config + NFORCE2_SMBUS_BASE + i * 4,
                     PCI_BASE_ADDRESS_SPACE_IO);
        memset(s->host[i].regs, 0, sizeof(s->host[i].regs));
    }
    nforce2_smbus_update_io(s);
}

static void nforce2_smbus_realize(PCIDevice *d, Error **errp)
{
    static const char *const bus_names[NFORCE2_SMBUS_HOSTS] = {
        "i2c", "i2c-aux",
    };
    NForce2SMBusState *s = NFORCE2_SMBUS(d);
    int i;

    /* create the first host's bus last so that -device picks it by default */
    for (i = NFORCE2_SMBUS_HOSTS - 1; i >= 0; i--) {
        s->host[i].bus = i2c_init_bus(DEVICE(d), bus_names[i]);
        memory_region_init_io(&s->host[i].io, OBJECT(s), &nforce2_smbus_ops,
                              &s->host[i], bus_names[i],
                              NFORCE2_SMBUS_IO_SIZE);
        memory_region_set_enabled(&s->host[i].io, false);
        memory_region_add_subregion(pci_address_space_io(d), 0,
                                    &s->host[i].io);
        pci_set_word(d->wmask + NFORCE2_SMBUS_BASE + i * 4,
                     ~(NFORCE2_SMBUS_IO_SIZE - 1));
    }
}

static int nforce2_smbus_post_load(void *opaque, int version_id)
{
    nforce2_smbus_update_io(opaque);
    return 0;
}

static const VMStateDescription vmstate_nforce2_smbus_host = {
    .name = "nforce2-smbus-host",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(regs, NForce2SMBusHost, NFORCE2_SMBUS_IO_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_nforce2_smbus = {
    .name = TYPE_NFORCE2_SMBUS,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = nforce2_smbus_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, NForce2SMBusState),
        VMSTATE_STRUCT_ARRAY(host, NForce2SMBusState, NFORCE2_SMBUS_HOSTS, 1,
                             vmstate_nforce2_smbus_host, NForce2SMBusHost),
        VMSTATE_END_OF_LIST()
    }
};

static void nforce2_smbus_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    k->realize = nforce2_smbus_realize;
    k->config_write = nforce2_smbus_config_write;
    k->vendor_id = PCI_VENDOR_ID_NVIDIA;
    k->device_id = 0x0064;
    k->revision = 0xa2;
    k->class_id = PCI_CLASS_SERIAL_SMBUS;
    rc->phases.hold = nforce2_smbus_reset_hold;
    dc->desc = "nForce2 SMBus controller";
    dc->vmsd = &vmstate_nforce2_smbus;
    /* Reason: built into the southbridge */
    dc->user_creatable = false;
    dc->hotpluggable = false;
}

static const TypeInfo nforce2_smbus_types[] = {
    {
        .name          = TYPE_NFORCE2_SMBUS,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(NForce2SMBusState),
        .class_init    = nforce2_smbus_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(nforce2_smbus_types)
