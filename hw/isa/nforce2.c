/*
 * NVIDIA nForce2 MCP2 LPC bridge
 *
 * There is no public data sheet. The register behaviour modelled here was
 * derived from what vendor BIOSes do.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/range.h"
#include "qapi/error.h"
#include "qapi/qapi-events-run-state.h"
#include "hw/acpi/acpi.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/dma/i8257.h"
#include "hw/i2c/smbus_nforce2.h"
#include "hw/ide/nforce2.h"
#include "hw/ide/pci.h"
#include "hw/isa/isa.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_device.h"
#include "hw/rtc/mc146818rtc.h"
#include "hw/southbridge/nforce2.h"
#include "migration/vmstate.h"
#include "system/runstate.h"

#define NFORCE2_IO_BLOCK_SIZE 0x100

#define NFORCE2_NUM_OHCI 2

#define TYPE_NFORCE2_PCI_BRIDGE "nforce2-pci-bridge"

enum {
    NFORCE2_IO_PM,      /* config 0x60: power management */
    NFORCE2_IO_SYSCTL,  /* config 0x64: system control */
    NFORCE2_IO_ANALOG,  /* config 0x68 */
    NFORCE2_IO_BLOCKS,
};

/*
 * Interrupt lines, numbered by the position of their nibble in the routing
 * registers starting at config 0x7c. The mapping is described by the DSDT.
 */
#define NFORCE2_IRQ_ROUTING     0x7c
enum {
    NFORCE2_IRQ_A = 0,          /* external lines */
    NFORCE2_IRQ_D = 3,
    NFORCE2_IRQ_AGP = 4,
    NFORCE2_IRQ_SCI = 8,
    NFORCE2_IRQ_SMBUS = 10,
    NFORCE2_IRQ_EHCI = 11,
    NFORCE2_IRQ_FIREWIRE = 12,
    NFORCE2_IRQ_ETH1 = 13,
    NFORCE2_IRQ_OHCI0 = 16,
    NFORCE2_IRQ_OHCI1 = 17,
    NFORCE2_IRQ_ETH0 = 18,
    NFORCE2_IRQ_APU = 19,
    NFORCE2_IRQ_AC97 = 20,
    NFORCE2_IRQ_MODEM = 21,
    NFORCE2_IRQ_IDE = 22,
    NFORCE2_NUM_IRQS = 24,
};

/* Registers of the power management block */
#define NFORCE2_PM1_CNT         0x04
#define NFORCE2_GPE0_STS        0x20    /* write one to clear */

/* Registers of the system control block */
#define NFORCE2_SMI_STS         0x00    /* write one to clear */
#define NFORCE2_SMI_EN          0x04
#define   NFORCE2_SMI_CMD         BIT(10)
#define   NFORCE2_SMI_SLEEP       BIT(15)
#define NFORCE2_SMI_CMD_PORT    0x2e
#define NFORCE2_GPE1_STS        0xa0    /* write one to clear */
/* One register per GPIO pin, bits inferred from what vendor BIOSes do */
#define NFORCE2_GPIO            0xc0
#define NFORCE2_GPIO_END        0xf2
#define   NFORCE2_GPIO_OUT_HIGH   BIT(0)
#define   NFORCE2_GPIO_MODE       0x0c
#define   NFORCE2_GPIO_MODE_OUT   0x04
#define   NFORCE2_GPIO_LEVEL      BIT(5)  /* read only */
#define   NFORCE2_GPIO_LATCH      BIT(6)  /* write one to clear */

typedef struct NForce2IOBlock {
    MemoryRegion mr;
    uint8_t regs[NFORCE2_IO_BLOCK_SIZE];
} NForce2IOBlock;

/* An index/data port pair into CMOS RAM */
typedef struct NForce2RTCWindow {
    MemoryRegion mr;
    MC146818RtcState *rtc;
    uint8_t index;
    uint8_t index_mask;
} NForce2RTCWindow;

OBJECT_DECLARE_SIMPLE_TYPE(NForce2LPCState, NFORCE2_LPC)

struct NForce2LPCState {
    PCIDevice parent_obj;

    qemu_irq isa_irqs_in[ISA_NUM_IRQS];
    qemu_irq apic_irqs[NFORCE2_NUM_APIC_IRQS];
    qemu_irq smi_irq;
    qemu_irq sci_irq;
    uint32_t irq_levels;        /* of the NFORCE2_IRQ_* lines */
    uint32_t gsi_levels;        /* as driven by this device */
    ACPIREGS ar;
    MemoryRegion pm1_cnt_mem;
    Notifier powerdown_notifier;
    MC146818RtcState rtc;
    NForce2RTCWindow rtc_std;   /* ports 0x70/0x71 */
    NForce2RTCWindow rtc_ext;   /* ports 0x72/0x73 */
    PCIDevice *smbus;
    PCIDevice *pci_bridge;
    PCIIDEState ide;
    NForce2IOBlock io[NFORCE2_IO_BLOCKS];
    MemoryRegion rcr_mem;
    uint8_t rcr;

    bool has_acpi;
    bool has_pic;
    bool has_pit;
    bool has_usb;
    bool smm_enabled;
};

static uint64_t nforce2_io_read(void *opaque, hwaddr addr, unsigned size)
{
    NForce2IOBlock *block = opaque;

    return ldn_le_p(block->regs + addr, size);
}

static void nforce2_io_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    NForce2IOBlock *block = opaque;

    stn_le_p(block->regs + addr, size, val);
}

static const MemoryRegionOps nforce2_io_ops = {
    .read = nforce2_io_read,
    .write = nforce2_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void nforce2_raise_smi(NForce2LPCState *s, uint32_t source)
{
    uint8_t *regs = s->io[NFORCE2_IO_SYSCTL].regs;

    if (!s->smm_enabled || !(ldl_le_p(regs + NFORCE2_SMI_EN) & source)) {
        return;
    }

    stl_le_p(regs + NFORCE2_SMI_STS,
             ldl_le_p(regs + NFORCE2_SMI_STS) | source);
    qemu_irq_raise(s->smi_irq);
}

static void nforce2_update_sci(ACPIREGS *ar)
{
    NForce2LPCState *s = container_of(ar, NForce2LPCState, ar);
    uint16_t sts = acpi_pm1_evt_get_sts(ar);

    qemu_set_irq(s->sci_irq,
                 !!(sts & ar->pm1.evt.en & ACPI_BITMASK_PM1_COMMON_ENABLED));

    acpi_pm_tmr_update(ar, (ar->pm1.evt.en & ACPI_BITMASK_TIMER_ENABLE) &&
                           !(sts & ACPI_BITMASK_TIMER_STATUS));
}

static void nforce2_powerdown_req(Notifier *n, void *opaque)
{
    NForce2LPCState *s = container_of(n, NForce2LPCState, powerdown_notifier);

    acpi_pm1_evt_power_down(&s->ar);
}

static void nforce2_sleep(NForce2LPCState *s)
{
    uint8_t *regs = s->io[NFORCE2_IO_SYSCTL].regs;
    int type = extract32(s->ar.pm1.cnt.cnt, 10, 3);

    /*
     * The BIOS wants to do the last steps itself. Its SMI handler repeats the
     * request while the status bit is still set, which goes through.
     */
    if (s->smm_enabled &&
        (ldl_le_p(regs + NFORCE2_SMI_EN) & NFORCE2_SMI_SLEEP) &&
        !(ldl_le_p(regs + NFORCE2_SMI_STS) & NFORCE2_SMI_SLEEP)) {
        nforce2_raise_smi(s, NFORCE2_SMI_SLEEP);
        return;
    }

    switch (type) {
    case 6: /* S4 */
        qapi_event_send_suspend_disk();
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        break;
    case 7: /* S5 */
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "nforce2: sleep type %d\n", type);
        break;
    }
}

static uint64_t nforce2_pm1_cnt_read(void *opaque, hwaddr addr, unsigned size)
{
    NForce2LPCState *s = opaque;

    return addr < 2 ? extract32(s->ar.pm1.cnt.cnt, addr * 8, 8) : 0;
}

static void nforce2_pm1_cnt_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size)
{
    NForce2LPCState *s = opaque;
    uint32_t cnt = s->ar.pm1.cnt.cnt;

    if (addr >= 2) {
        return;
    }

    cnt = deposit32(cnt, addr * 8, 8, val);
    s->ar.pm1.cnt.cnt = cnt & ~ACPI_BITMASK_SLEEP_ENABLE;
    if (cnt & ACPI_BITMASK_SLEEP_ENABLE) {
        nforce2_sleep(s);
    }
}

static const MemoryRegionOps nforce2_pm1_cnt_ops = {
    .read = nforce2_pm1_cnt_read,
    .write = nforce2_pm1_cnt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static uint64_t nforce2_pm_read(void *opaque, hwaddr addr, unsigned size)
{
    NForce2LPCState *s = opaque;

    return s->io[NFORCE2_IO_PM].regs[addr];
}

static void nforce2_pm_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    NForce2LPCState *s = opaque;
    uint8_t *regs = s->io[NFORCE2_IO_PM].regs;

    switch (addr) {
    case NFORCE2_GPE0_STS ... NFORCE2_GPE0_STS + 3:
        regs[addr] &= ~val;
        break;
    default:
        regs[addr] = val;
        break;
    }
}

static const MemoryRegionOps nforce2_pm_ops = {
    .read = nforce2_pm_read,
    .write = nforce2_pm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static uint64_t nforce2_sysctl_read(void *opaque, hwaddr addr, unsigned size)
{
    NForce2LPCState *s = opaque;

    uint8_t val = s->io[NFORCE2_IO_SYSCTL].regs[addr];

    if (addr >= NFORCE2_GPIO && addr < NFORCE2_GPIO_END) {
        /* Nothing is connected, so assume that inputs are pulled up */
        bool out = (val & NFORCE2_GPIO_MODE) == NFORCE2_GPIO_MODE_OUT;

        if (!out || (val & NFORCE2_GPIO_OUT_HIGH)) {
            val |= NFORCE2_GPIO_LEVEL;
        }
    }

    return val;
}

static void nforce2_sysctl_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    NForce2LPCState *s = opaque;
    uint8_t *regs = s->io[NFORCE2_IO_SYSCTL].regs;

    switch (addr) {
    case NFORCE2_SMI_STS ... NFORCE2_SMI_STS + 3:
    case NFORCE2_GPE1_STS ... NFORCE2_GPE1_STS + 7:
        regs[addr] &= ~val;
        break;
    case NFORCE2_SMI_CMD_PORT:
        regs[addr] = val;
        nforce2_raise_smi(s, NFORCE2_SMI_CMD);
        break;
    case NFORCE2_GPIO ... NFORCE2_GPIO_END - 1:
        regs[addr] = val & ~(NFORCE2_GPIO_LEVEL | NFORCE2_GPIO_LATCH);
        break;
    default:
        regs[addr] = val;
        break;
    }
}

static const MemoryRegionOps nforce2_sysctl_ops = {
    .read = nforce2_sysctl_read,
    .write = nforce2_sysctl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void nforce2_lpc_update_io(NForce2LPCState *s)
{
    PCIDevice *d = PCI_DEVICE(s);
    int i;

    memory_region_transaction_begin();
    for (i = 0; i < NFORCE2_IO_BLOCKS; i++) {
        uint16_t base = pci_get_word(d->config + 0x60 + i * 4) & 0xff00;

        memory_region_set_address(&s->io[i].mr, base);
        memory_region_set_enabled(&s->io[i].mr, base != 0);
    }
    memory_region_transaction_commit();
}

/* Which I/O APIC input does a line drive, if any? */
static int nforce2_irq_to_apic(int line, int route)
{
    switch (line) {
    case NFORCE2_IRQ_A ... NFORCE2_IRQ_D:
        return 16 + line;
    case NFORCE2_IRQ_AGP:
        return 16;
    case NFORCE2_IRQ_SMBUS:
        return 23;
    default:
        break;
    }

    /* The remaining lines reuse ISA IRQs which are unavailable to PCI */
    switch (route) {
    case 8:
        return 20;
    case 13:
        return 21;
    case 2:
        return 22;
    default:
        return -1;
    }
}

static void nforce2_lpc_update_irqs(NForce2LPCState *s)
{
    PCIDevice *d = PCI_DEVICE(s);
    uint32_t levels = 0, changed;
    int i;

    for (i = 0; i < NFORCE2_NUM_IRQS; i++) {
        uint8_t byte = d->config[NFORCE2_IRQ_ROUTING + i / 2];
        int route = extract32(byte, i % 2 * 4, 4);
        int apic = nforce2_irq_to_apic(i, route);

        if (!(s->irq_levels & BIT(i))) {
            continue;
        }
        if (apic >= 0) {
            levels |= BIT(apic);
        }
        switch (route) {
        case 3 ... 7:
        case 9 ... 12:
        case 14 ... 15:
            levels |= BIT(route);
            break;
        default:
            break;
        }
    }

    changed = levels ^ s->gsi_levels;
    s->gsi_levels = levels;
    for (i = 0; i < ISA_NUM_IRQS; i++) {
        if (changed & BIT(i)) {
            qemu_set_irq(s->isa_irqs_in[i], !!(levels & BIT(i)));
        }
    }
    for (i = 0; i < NFORCE2_NUM_APIC_IRQS; i++) {
        uint32_t mask = BIT(NFORCE2_APIC_IRQ_BASE + i);

        if (changed & mask) {
            qemu_set_irq(s->apic_irqs[i], !!(levels & mask));
        }
    }
}

static void nforce2_lpc_config_write(PCIDevice *d, uint32_t address,
                                     uint32_t val, int len)
{
    pci_default_write_config(d, address, val, len);

    if (ranges_overlap(address, len, 0x60, NFORCE2_IO_BLOCKS * 4)) {
        nforce2_lpc_update_io(NFORCE2_LPC(d));
    }
    if (ranges_overlap(address, len, NFORCE2_IRQ_ROUTING,
                       NFORCE2_NUM_IRQS / 2)) {
        nforce2_lpc_update_irqs(NFORCE2_LPC(d));
    }
}

static uint64_t nforce2_rcr_read(void *opaque, hwaddr addr, unsigned size)
{
    NForce2LPCState *s = opaque;

    return s->rcr;
}

static void nforce2_rcr_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    NForce2LPCState *s = opaque;

    if (val & 4) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    s->rcr = val & 2;
}

static const MemoryRegionOps nforce2_rcr_ops = {
    .read = nforce2_rcr_read,
    .write = nforce2_rcr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static uint64_t nforce2_rtc_read(void *opaque, hwaddr addr, unsigned size)
{
    NForce2RTCWindow *w = opaque;

    if (addr == 0) {
        return w->index;
    }

    return mc146818rtc_get_cmos_data(w->rtc, w->index & w->index_mask);
}

static void nforce2_rtc_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    NForce2RTCWindow *w = opaque;

    if (addr == 0) {
        w->index = val;
    } else {
        mc146818rtc_set_cmos_data(w->rtc, w->index & w->index_mask, val);
    }
}

static const MemoryRegionOps nforce2_rtc_ops = {
    .read = nforce2_rtc_read,
    .write = nforce2_rtc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void nforce2_lpc_set_irq(void *opaque, int irq_num, int level)
{
    NForce2LPCState *s = opaque;

    s->irq_levels = deposit32(s->irq_levels, irq_num, 1, !!level);
    nforce2_lpc_update_irqs(s);
}

/* Integrated devices have lines of their own */
static int nforce2_lpc_map_irq(PCIDevice *d, int pin)
{
    int slot = PCI_SLOT(d->devfn);

    switch (slot) {
    case 0x01:
        return NFORCE2_IRQ_SMBUS;
    case 0x02:
        return pin == 0 ? NFORCE2_IRQ_OHCI0 :
               pin == 1 ? NFORCE2_IRQ_OHCI1 : NFORCE2_IRQ_EHCI;
    case 0x04:
        return NFORCE2_IRQ_ETH0;
    case 0x05:
        return NFORCE2_IRQ_APU;
    case 0x06:
        return pin == 0 ? NFORCE2_IRQ_AC97 : NFORCE2_IRQ_MODEM;
    case 0x09:
        return NFORCE2_IRQ_IDE;
    case 0x0c:
        return NFORCE2_IRQ_ETH1;
    case 0x0d:
        return NFORCE2_IRQ_FIREWIRE;
    case 0x1e:
        return NFORCE2_IRQ_AGP;
    case 0x08: /* the pins of the slots are the external lines */
        return NFORCE2_IRQ_A + pin;
    default:
        return NFORCE2_IRQ_A + (slot + pin) % 4;
    }
}

static void nforce2_lpc_reset_hold(Object *obj, ResetType type)
{
    NForce2LPCState *s = NFORCE2_LPC(obj);
    PCIDevice *d = PCI_DEVICE(obj);

    memset(d->config + PCI_CONFIG_HEADER_SIZE, 0,
           PCI_CONFIG_SPACE_SIZE - PCI_CONFIG_HEADER_SIZE);
    s->rcr = 0;
    acpi_pm1_evt_reset(&s->ar);
    acpi_pm1_cnt_reset(&s->ar);
    acpi_pm_tmr_reset(&s->ar);
    nforce2_update_sci(&s->ar);
    nforce2_lpc_update_irqs(s);
    /*
     * The I/O block registers keep their values: the BIOS leaves a flag in the
     * system control block, resets the machine and expects to find it again.
     * SMIs need to be off, though, since the CPU forgets where its handler is.
     */
    memset(s->io[NFORCE2_IO_SYSCTL].regs, 0, NFORCE2_SMI_EN + 4);
    nforce2_lpc_update_io(s);
}

static void nforce2_lpc_realize(PCIDevice *d, Error **errp)
{
    static const char *const names[NFORCE2_IO_BLOCKS] = {
        "nforce2-pm", "nforce2-sysctl", "nforce2-analog",
    };
    static const MemoryRegionOps *const ops[NFORCE2_IO_BLOCKS] = {
        &nforce2_pm_ops, &nforce2_sysctl_ops, &nforce2_io_ops,
    };
    NForce2LPCState *s = NFORCE2_LPC(d);
    void *const opaques[NFORCE2_IO_BLOCKS] = {
        s, s, &s->io[NFORCE2_IO_ANALOG],
    };
    DeviceState *dev = DEVICE(d);
    ISABus *isa_bus;
    int i;

    isa_bus = isa_bus_new(dev, pci_address_space(d), pci_address_space_io(d),
                          errp);
    if (!isa_bus) {
        return;
    }
    isa_bus_register_input_irqs(isa_bus, s->isa_irqs_in);

    i8257_dma_init(OBJECT(d), isa_bus, 0);

    qdev_prop_set_int32(DEVICE(&s->rtc), "base_year", 2000);
    qdev_prop_set_bit(DEVICE(&s->rtc), "internal_io", false);
    if (!qdev_realize(DEVICE(&s->rtc), BUS(isa_bus), errp)) {
        return;
    }
    isa_connect_gpio_out(ISA_DEVICE(&s->rtc), 0, s->rtc.isairq);

    /* bit 7 of port 0x70 masks NMIs; port 0x72 indexes all 256 bytes */
    s->rtc_std = (NForce2RTCWindow) { .rtc = &s->rtc, .index_mask = 0x7f };
    s->rtc_ext = (NForce2RTCWindow) { .rtc = &s->rtc, .index_mask = 0xff };
    memory_region_init_io(&s->rtc_std.mr, OBJECT(s), &nforce2_rtc_ops,
                          &s->rtc_std, "nforce2-rtc", 2);
    isa_register_ioport(ISA_DEVICE(&s->rtc), &s->rtc_std.mr, s->rtc.io_base);
    memory_region_init_io(&s->rtc_ext.mr, OBJECT(s), &nforce2_rtc_ops,
                          &s->rtc_ext, "nforce2-rtc-ext", 2);
    isa_register_ioport(ISA_DEVICE(&s->rtc), &s->rtc_ext.mr,
                        s->rtc.io_base + 2);

    for (i = 0; i < NFORCE2_IO_BLOCKS; i++) {
        memory_region_init_io(&s->io[i].mr, OBJECT(s), ops[i], opaques[i],
                              names[i], NFORCE2_IO_BLOCK_SIZE);
        memory_region_set_enabled(&s->io[i].mr, false);
        memory_region_add_subregion(pci_address_space_io(d), 0, &s->io[i].mr);
        pci_set_word(d->wmask + 0x60 + i * 4, 0xff00);
    }

    s->sci_irq = qemu_allocate_irq(nforce2_lpc_set_irq, s, NFORCE2_IRQ_SCI);
    acpi_pm1_evt_init(&s->ar, nforce2_update_sci, &s->io[NFORCE2_IO_PM].mr);
    acpi_pm_tmr_init(&s->ar, nforce2_update_sci, &s->io[NFORCE2_IO_PM].mr);
    memory_region_init_io(&s->pm1_cnt_mem, OBJECT(s), &nforce2_pm1_cnt_ops, s,
                          "nforce2-pm1-cnt", 4);
    memory_region_add_subregion(&s->io[NFORCE2_IO_PM].mr, NFORCE2_PM1_CNT,
                                &s->pm1_cnt_mem);
    s->powerdown_notifier.notify = nforce2_powerdown_req;
    qemu_register_powerdown_notifier(&s->powerdown_notifier);

    memory_region_init_io(&s->rcr_mem, OBJECT(s), &nforce2_rcr_ops, s,
                          "nforce2-reset-control", 1);
    memory_region_add_subregion_overlap(pci_address_space_io(d), 0xcf9,
                                        &s->rcr_mem, 1);

    /* Function 1: SMBus */
    s->smbus = pci_new(d->devfn + 1, TYPE_NFORCE2_SMBUS);
    object_property_add_child(OBJECT(s), "smbus", OBJECT(s->smbus));
    if (!pci_realize_and_unref(s->smbus, pci_get_bus(d), errp)) {
        return;
    }

    /*
     * Device +1: USB. It is always present as the BIOS writes to address 0
     * if there is none.
     */
    for (i = 0; i < NFORCE2_NUM_OHCI; i++) {
        g_autofree char *name = g_strdup_printf("ohci%d", i);
        PCIDevice *ohci = pci_new_multifunction(
            PCI_DEVFN(PCI_SLOT(d->devfn) + 1, i), TYPE_NFORCE2_OHCI);

        object_property_add_child(OBJECT(s), name, OBJECT(ohci));
        if (!pci_realize_and_unref(ohci, pci_get_bus(d), errp)) {
            return;
        }
    }

    /* Device +7: bridge to the PCI slots */
    s->pci_bridge = pci_new(PCI_DEVFN(PCI_SLOT(d->devfn) + 7, 0),
                            TYPE_NFORCE2_PCI_BRIDGE);
    object_property_add_child(OBJECT(s), "pci-bridge", OBJECT(s->pci_bridge));
    if (!pci_realize_and_unref(s->pci_bridge, pci_get_bus(d), errp)) {
        return;
    }

    /* Device +8: IDE */
    qdev_prop_set_int32(DEVICE(&s->ide), "addr",
                        PCI_DEVFN(PCI_SLOT(d->devfn) + 8, 0));
    if (!qdev_realize(DEVICE(&s->ide), BUS(pci_get_bus(d)), errp)) {
        return;
    }

    pci_bus_irqs(pci_get_bus(d), nforce2_lpc_set_irq, s, NFORCE2_NUM_IRQS);
    pci_bus_map_irqs(pci_get_bus(d), nforce2_lpc_map_irq);
}

static void nforce2_lpc_init(Object *obj)
{
    NForce2LPCState *s = NFORCE2_LPC(obj);

    object_initialize_child(obj, "rtc", &s->rtc, TYPE_MC146818_RTC);
    object_initialize_child(obj, "ide", &s->ide, TYPE_NFORCE2_IDE);
    qdev_init_gpio_out_named(DEVICE(obj), s->isa_irqs_in, "isa-irqs",
                             ISA_NUM_IRQS);
    qdev_init_gpio_out_named(DEVICE(obj), s->apic_irqs, "apic-irqs",
                             NFORCE2_NUM_APIC_IRQS);
    qdev_init_gpio_out_named(DEVICE(obj), &s->smi_irq, "smi-irq", 1);
}

static const VMStateDescription vmstate_nforce2_io_block = {
    .name = "nforce2-io-block",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(regs, NForce2IOBlock, NFORCE2_IO_BLOCK_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static int nforce2_lpc_post_load(void *opaque, int version_id)
{
    nforce2_lpc_update_io(opaque);
    return 0;
}

static const VMStateDescription vmstate_nforce2_lpc = {
    .name = TYPE_NFORCE2_LPC,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = nforce2_lpc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, NForce2LPCState),
        VMSTATE_UINT8(rcr, NForce2LPCState),
        VMSTATE_UINT32(irq_levels, NForce2LPCState),
        VMSTATE_UINT32(gsi_levels, NForce2LPCState),
        VMSTATE_UINT16(ar.pm1.evt.sts, NForce2LPCState),
        VMSTATE_UINT16(ar.pm1.evt.en, NForce2LPCState),
        VMSTATE_UINT16(ar.pm1.cnt.cnt, NForce2LPCState),
        VMSTATE_TIMER_PTR(ar.tmr.timer, NForce2LPCState),
        VMSTATE_INT64(ar.tmr.overflow_time, NForce2LPCState),
        VMSTATE_UINT8(rtc_std.index, NForce2LPCState),
        VMSTATE_UINT8(rtc_ext.index, NForce2LPCState),
        VMSTATE_STRUCT_ARRAY(io, NForce2LPCState, NFORCE2_IO_BLOCKS, 1,
                             vmstate_nforce2_io_block, NForce2IOBlock),
        VMSTATE_END_OF_LIST()
    }
};

static const Property nforce2_lpc_props[] = {
    DEFINE_PROP_BOOL("has-acpi", NForce2LPCState, has_acpi, true),
    DEFINE_PROP_BOOL("has-pic", NForce2LPCState, has_pic, false),
    DEFINE_PROP_BOOL("has-pit", NForce2LPCState, has_pit, false),
    DEFINE_PROP_BOOL("has-usb", NForce2LPCState, has_usb, true),
    DEFINE_PROP_BOOL("smm-enabled", NForce2LPCState, smm_enabled, false),
};

static void nforce2_pci_bridge_realize(PCIDevice *d, Error **errp)
{
    pci_bridge_map_irq(PCI_BRIDGE(d), "pci-ext", pci_swizzle_map_irq_fn);
    pci_bridge_initfn(d, TYPE_PCI_BUS);
}

static void nforce2_pci_bridge_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = nforce2_pci_bridge_realize;
    k->exit = pci_bridge_exitfn;
    k->config_write = pci_bridge_write_config;
    k->vendor_id = PCI_VENDOR_ID_NVIDIA;
    k->device_id = 0x006c;
    k->revision = 0xa3;
    device_class_set_legacy_reset(dc, pci_bridge_reset);
    dc->vmsd = &vmstate_pci_device;
    dc->desc = "nForce2 external PCI bridge";
    /* Reason: built into the southbridge */
    dc->user_creatable = false;
    dc->hotpluggable = false;
}

static void nforce2_lpc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    k->realize = nforce2_lpc_realize;
    k->config_write = nforce2_lpc_config_write;
    k->vendor_id = PCI_VENDOR_ID_NVIDIA;
    k->device_id = 0x0060;
    k->revision = 0xa4;
    k->class_id = PCI_CLASS_BRIDGE_ISA;
    rc->phases.hold = nforce2_lpc_reset_hold;
    dc->desc = "nForce2 LPC bridge";
    dc->vmsd = &vmstate_nforce2_lpc;
    /* Reason: built into the southbridge, needs GPIOs wired up by the board */
    dc->user_creatable = false;
    dc->hotpluggable = false;
    device_class_set_props(dc, nforce2_lpc_props);
}

static const TypeInfo nforce2_lpc_types[] = {
    {
        .name          = TYPE_NFORCE2_PCI_BRIDGE,
        .parent        = TYPE_PCI_BRIDGE,
        .class_init    = nforce2_pci_bridge_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
    {
        .name          = TYPE_NFORCE2_LPC,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(NForce2LPCState),
        .instance_init = nforce2_lpc_init,
        .class_init    = nforce2_lpc_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(nforce2_lpc_types)
