/*
 * QEMU PowerPC e500-based platforms
 *
 * Copyright (C) 2009 Freescale Semiconductor, Inc. All rights reserved.
 *
 * Author: Yu Liu,     <yu.liu@freescale.com>
 *
 * This file is derived from hw/ppc440_bamboo.c,
 * the copyright for that material belongs to the original owners.
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of  the GNU General  Public License as published by
 * the Free Software Foundation;  either version 2 of the  License, or
 * (at your option) any later version.
 */

#include "qemu/osdep.h"
#include <libfdt.h>
#include "qemu/datadir.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/guest-random.h"
#include "exec/target_page.h"
#include "qapi/error.h"
#include "e500.h"
#include "ppce500_ccsr.h"
#include "net/net.h"
#include "qemu/config-file.h"
#include "hw/block/flash.h"
#include "hw/char/serial-mm.h"
#include "hw/pci/pci.h"
#include "system/block-backend-global-state.h"
#include "system/block-backend-io.h"
#include "system/physmem.h"
#include "system/system.h"
#include "system/kvm.h"
#include "system/tcg.h"
#include "system/hw_accel.h"
#include "system/reset.h"
#include "kvm_ppc.h"
#include "system/device_tree.h"
#include "hw/ppc/ppc.h"
#include "hw/ppc/openpic.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-dt-interface.h"
#include "hw/core/loader.h"
#include "elf.h"
#include "hw/core/sysbus.h"
#include "qemu/host-utils.h"
#include "qemu/option.h"
#include "hw/pci-host/ppce500.h"
#include "qemu/error-report.h"
#include "hw/core/platform-bus.h"
#include "hw/net/fsl_etsec/etsec.h"
#include "hw/i2c/i2c.h"
#include "hw/rtc/ds1338.h"
#include "hw/sd/sdhci.h"
#include "hw/misc/qoriq.h"
#include "hw/misc/unimp.h"
#include "hw/nvram/eeprom_at24c.h"
#include "qemu/bswap.h"
#include "exec/cpu-common.h"
#include "trace.h"

#define EPAPR_MAGIC                (0x45504150)
#define DTC_LOAD_PAD               0x1800000
#define DTC_PAD_MASK               0xFFFFF
#define DTB_MAX_SIZE               (8 * MiB)
#define INITRD_LOAD_PAD            0x2000000
#define INITRD_PAD_MASK            0xFFFFFF

#define RAM_SIZES_ALIGN            (64 * MiB)

/* TODO: parameterize */
#define MPC8544_MPIC_REGS_OFFSET   0x40000ULL
#define MPC8544_MSI_REGS_OFFSET   0x41600ULL
#define MPC8544_SERIAL0_REGS_OFFSET 0x4500ULL
#define MPC8544_SERIAL1_REGS_OFFSET 0x4600ULL
#define MPC8544_PCI_REGS_OFFSET    0x8000ULL
#define MPC8544_PCI_REGS_SIZE      0x1000ULL
#define MPC85XX_ESDHC_REGS_OFFSET  0x2e000ULL
#define MPC85XX_ESDHC_REGS_SIZE    0x1000ULL
#define MPC8544_UTIL_OFFSET        0xe0000ULL
#define MPC8XXX_GPIO_OFFSET        0x000FF000ULL
#define MPC8544_I2C_REGS_OFFSET    0x3000ULL
#define MPC8XXX_GPIO_IRQ           47
#define MPC8XXX_GPIO_PIN0          0x80000000 /* pins count from the MSB */
#define MPC8544_I2C_IRQ            43
#define MPC85XX_ESDHC_IRQ          72
#define RTC_REGS_OFFSET            0x68

static uint32_t *pci_map_create(void *fdt, uint32_t mpic, int first_slot,
                                int nr_slots, int *len)
{
    int i = 0;
    int slot;
    int pci_irq;
    int host_irq;
    int last_slot = first_slot + nr_slots;
    uint32_t *pci_map;

    *len = nr_slots * 4 * 7 * sizeof(uint32_t);
    pci_map = g_malloc(*len);

    for (slot = first_slot; slot < last_slot; slot++) {
        for (pci_irq = 0; pci_irq < 4; pci_irq++) {
            pci_map[i++] = cpu_to_be32(slot << 11);
            pci_map[i++] = cpu_to_be32(0x0);
            pci_map[i++] = cpu_to_be32(0x0);
            pci_map[i++] = cpu_to_be32(pci_irq + 1);
            pci_map[i++] = cpu_to_be32(mpic);
            host_irq = ppce500_pci_map_irq_slot(slot, pci_irq);
            pci_map[i++] = cpu_to_be32(host_irq + 1);
            pci_map[i++] = cpu_to_be32(0x1);
        }
    }

    assert((i * sizeof(uint32_t)) == *len);

    return pci_map;
}

static void dt_serial_create(void *fdt, unsigned long long offset,
                             const char *soc, uint32_t freq, const char *mpic,
                             const char *alias, int idx, bool defcon)
{
    char *ser;

    ser = g_strdup_printf("%s/serial@%llx", soc, offset);
    qemu_fdt_add_subnode(fdt, ser);
    qemu_fdt_setprop_string(fdt, ser, "device_type", "serial");
    qemu_fdt_setprop_string(fdt, ser, "compatible", "ns16550");
    qemu_fdt_setprop_cells(fdt, ser, "reg", offset, 0x100);
    qemu_fdt_setprop_cell(fdt, ser, "cell-index", idx);
    qemu_fdt_setprop_cell(fdt, ser, "clock-frequency", freq);
    qemu_fdt_setprop_cells(fdt, ser, "interrupts", 42, 2);
    qemu_fdt_setprop_phandle(fdt, ser, "interrupt-parent", mpic);
    qemu_fdt_setprop_string(fdt, "/aliases", alias, ser);

    if (defcon) {
        /*
         * "linux,stdout-path" and "stdout" properties are deprecated by linux
         * kernel. New platforms should only use the "stdout-path" property. Set
         * the new property and continue using older property to remain
         * compatible with the existing firmware.
         */
        qemu_fdt_setprop_string(fdt, "/chosen", "linux,stdout-path", ser);
        qemu_fdt_setprop_string(fdt, "/chosen", "stdout-path", ser);
    }
    g_free(ser);
}

static void create_dt_mpc8xxx_gpio(void *fdt, const char *soc, const char *mpic)
{
    hwaddr mmio0 = MPC8XXX_GPIO_OFFSET;
    int irq0 = MPC8XXX_GPIO_IRQ;
    gchar *node = g_strdup_printf("%s/gpio@%"PRIx64, soc, mmio0);
    gchar *poweroff = g_strdup_printf("%s/power-off", soc);
    int gpio_ph;

    qemu_fdt_add_subnode(fdt, node);
    qemu_fdt_setprop_string(fdt, node, "compatible", "fsl,qoriq-gpio");
    qemu_fdt_setprop_cells(fdt, node, "reg", mmio0, 0x1000);
    qemu_fdt_setprop_cells(fdt, node, "interrupts", irq0, 0x2);
    qemu_fdt_setprop_phandle(fdt, node, "interrupt-parent", mpic);
    qemu_fdt_setprop_cells(fdt, node, "#gpio-cells", 2);
    qemu_fdt_setprop(fdt, node, "gpio-controller", NULL, 0);
    gpio_ph = qemu_fdt_alloc_phandle(fdt);
    qemu_fdt_setprop_cell(fdt, node, "phandle", gpio_ph);
    qemu_fdt_setprop_cell(fdt, node, "linux,phandle", gpio_ph);

    /* Power Off Pin */
    qemu_fdt_add_subnode(fdt, poweroff);
    qemu_fdt_setprop_string(fdt, poweroff, "compatible", "gpio-poweroff");
    qemu_fdt_setprop_cells(fdt, poweroff, "gpios", gpio_ph, 0, 0);

    g_free(node);
    g_free(poweroff);
}

static void dt_rtc_create(void *fdt, const char *i2c, const char *alias)
{
    int offset = RTC_REGS_OFFSET;

    gchar *rtc = g_strdup_printf("%s/rtc@%"PRIx32, i2c, offset);
    qemu_fdt_add_subnode(fdt, rtc);
    qemu_fdt_setprop_string(fdt, rtc, "compatible", "pericom,pt7c4338");
    qemu_fdt_setprop_cells(fdt, rtc, "reg", offset);
    qemu_fdt_setprop_string(fdt, "/aliases", alias, rtc);

    g_free(rtc);
}

static void dt_i2c_create(void *fdt, const char *soc, const char *mpic,
                             const char *alias)
{
    hwaddr mmio0 = MPC8544_I2C_REGS_OFFSET;
    int irq0 = MPC8544_I2C_IRQ;

    gchar *i2c = g_strdup_printf("%s/i2c@%"PRIx64, soc, mmio0);
    qemu_fdt_add_subnode(fdt, i2c);
    qemu_fdt_setprop_string(fdt, i2c, "device_type", "i2c");
    qemu_fdt_setprop_string(fdt, i2c, "compatible", "fsl-i2c");
    qemu_fdt_setprop_cells(fdt, i2c, "reg", mmio0, 0x14);
    qemu_fdt_setprop_cells(fdt, i2c, "cell-index", 0);
    qemu_fdt_setprop_cells(fdt, i2c, "interrupts", irq0, 0x2);
    qemu_fdt_setprop_phandle(fdt, i2c, "interrupt-parent", mpic);
    qemu_fdt_setprop_cell(fdt, i2c, "#size-cells", 0);
    qemu_fdt_setprop_cell(fdt, i2c, "#address-cells", 1);
    qemu_fdt_setprop_string(fdt, "/aliases", alias, i2c);

    g_free(i2c);
}

static void dt_sdhc_create(void *fdt, const char *parent, const char *mpic)
{
    hwaddr mmio = MPC85XX_ESDHC_REGS_OFFSET;
    hwaddr size = MPC85XX_ESDHC_REGS_SIZE;
    int irq = MPC85XX_ESDHC_IRQ;
    g_autofree char *name = NULL;

    name = g_strdup_printf("%s/sdhc@%" PRIx64, parent, mmio);
    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop(fdt, name, "sdhci,auto-cmd12", NULL, 0);
    qemu_fdt_setprop_phandle(fdt, name, "interrupt-parent", mpic);
    qemu_fdt_setprop_cells(fdt, name, "bus-width", 4);
    qemu_fdt_setprop_cells(fdt, name, "interrupts", irq, 0x2);
    qemu_fdt_setprop_cells(fdt, name, "reg", mmio, size);
    qemu_fdt_setprop_string(fdt, name, "compatible", "fsl,esdhc");
}

typedef struct PlatformDevtreeData {
    void *fdt;
    const char *mpic;
    int irq_start;
    const char *node;
    PlatformBusDevice *pbus;
} PlatformDevtreeData;

static int create_devtree_etsec(SysBusDevice *sbdev, PlatformDevtreeData *data)
{
    eTSEC *etsec = ETSEC_COMMON(sbdev);
    PlatformBusDevice *pbus = data->pbus;
    hwaddr mmio0 = platform_bus_get_mmio_addr(pbus, sbdev, 0);
    int irq0 = platform_bus_get_irqn(pbus, sbdev, 0);
    int irq1 = platform_bus_get_irqn(pbus, sbdev, 1);
    int irq2 = platform_bus_get_irqn(pbus, sbdev, 2);
    gchar *node = g_strdup_printf("%s/ethernet@%"PRIx64, data->node, mmio0);
    gchar *group = g_strdup_printf("%s/queue-group", node);
    void *fdt = data->fdt;

    assert((int64_t)mmio0 >= 0);
    assert(irq0 >= 0);
    assert(irq1 >= 0);
    assert(irq2 >= 0);

    qemu_fdt_add_subnode(fdt, node);
    qemu_fdt_setprop(fdt, node, "ranges", NULL, 0);
    qemu_fdt_setprop_string(fdt, node, "device_type", "network");
    qemu_fdt_setprop_string(fdt, node, "compatible", "fsl,etsec2");
    qemu_fdt_setprop_string(fdt, node, "model", "eTSEC");
    qemu_fdt_setprop(fdt, node, "local-mac-address", etsec->conf.macaddr.a, 6);
    qemu_fdt_setprop_cells(fdt, node, "fixed-link", 0, 1, 1000, 0, 0);
    qemu_fdt_setprop_cells(fdt, node, "#size-cells", 1);
    qemu_fdt_setprop_cells(fdt, node, "#address-cells", 1);

    qemu_fdt_add_subnode(fdt, group);
    qemu_fdt_setprop_cells(fdt, group, "reg", mmio0, 0x1000);
    qemu_fdt_setprop_cells(fdt, group, "interrupts",
        data->irq_start + irq0, 0x2,
        data->irq_start + irq1, 0x2,
        data->irq_start + irq2, 0x2);

    g_free(node);
    g_free(group);

    return 0;
}

static void sysbus_device_create_devtree(SysBusDevice *sbdev, void *opaque)
{
    PlatformDevtreeData *data = opaque;
    bool matched = false;

    if (object_dynamic_cast(OBJECT(sbdev), TYPE_ETSEC_COMMON)) {
        create_devtree_etsec(sbdev, data);
        matched = true;
    }

    if (!matched) {
        error_report("Device %s is not supported by this machine yet.",
                     qdev_fw_name(DEVICE(sbdev)));
        exit(1);
    }
}

static void create_devtree_flash(SysBusDevice *sbdev,
                                 PlatformDevtreeData *data)
{
    g_autofree char *name = NULL;
    uint64_t num_blocks = object_property_get_uint(OBJECT(sbdev),
                                                   "num-blocks",
                                                   &error_fatal);
    uint64_t sector_length = object_property_get_uint(OBJECT(sbdev),
                                                      "sector-length",
                                                      &error_fatal);
    uint64_t bank_width = object_property_get_uint(OBJECT(sbdev),
                                                   "width",
                                                   &error_fatal);
    hwaddr flashbase = 0;
    hwaddr flashsize = num_blocks * sector_length;
    void *fdt = data->fdt;

    name = g_strdup_printf("%s/nor@%" PRIx64, data->node, flashbase);
    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop_string(fdt, name, "compatible", "cfi-flash");
    qemu_fdt_setprop_sized_cells(fdt, name, "reg",
                                 1, flashbase, 1, flashsize);
    qemu_fdt_setprop_cell(fdt, name, "bank-width", bank_width);
}

static void platform_bus_create_devtree(PPCE500MachineState *pms,
                                        void *fdt, const char *mpic)
{
    const PPCE500MachineClass *pmc = PPCE500_MACHINE_GET_CLASS(pms);
    gchar *node = g_strdup_printf("/platform@%"PRIx64, pmc->platform_bus_base);
    const char platcomp[] = "qemu,platform\0simple-bus";
    uint64_t addr = pmc->platform_bus_base;
    uint64_t size = pmc->platform_bus_size;
    int irq_start = pmc->platform_bus_first_irq;
    SysBusDevice *sbdev;
    bool ambiguous;

    /* Create a /platform node that we can put all devices into */

    qemu_fdt_add_subnode(fdt, node);
    qemu_fdt_setprop(fdt, node, "compatible", platcomp, sizeof(platcomp));

    /* Our platform bus region is less than 32bit big, so 1 cell is enough for
       address and size */
    qemu_fdt_setprop_cells(fdt, node, "#size-cells", 1);
    qemu_fdt_setprop_cells(fdt, node, "#address-cells", 1);
    qemu_fdt_setprop_cells(fdt, node, "ranges", 0, addr >> 32, addr, size);

    qemu_fdt_setprop_phandle(fdt, node, "interrupt-parent", mpic);

    /* Create dt nodes for dynamic devices */
    PlatformDevtreeData data = {
        .fdt = fdt,
        .mpic = mpic,
        .irq_start = irq_start,
        .node = node,
        .pbus = pms->pbus_dev,
    };

    /* Loop through all dynamic sysbus devices and create nodes for them */
    foreach_dynamic_sysbus_device(sysbus_device_create_devtree, &data);

    sbdev = SYS_BUS_DEVICE(object_resolve_path_type("", TYPE_PFLASH_CFI01,
                                                    &ambiguous));
    if (sbdev) {
        assert(!ambiguous);
        create_devtree_flash(sbdev, &data);
    }

    g_free(node);
}

void ppce500_set_tb_freq(uint32_t freq)
{
    CPUState *cs;

    CPU_FOREACH(cs) {
        ppc_tb_t *tb_env = POWERPC_CPU(cs)->env.tb_env;

        if (tb_env) {
            tb_env->tb_freq = freq;
            tb_env->decr_freq = freq;
        }
    }
}

/*
 * QEMU decides how fast the core, the bus and the timebase run, so the
 * values in the device tree have to follow QEMU, not the other way round.
 * A device tree written for the real board, or firmware that computed the
 * clocks from the PLL registers, can carry values that do not match the
 * emulated clocks; the kernel then runs guest time at the wrong speed and
 * all kinds of service timeouts fire prematurely.  Overwrite the clock
 * properties instead of only filling in the missing ones.
 *
 * Firmware also releases the secondary cores through an ePAPR spin table
 * and points the device tree at it.  A directly booted kernel has to do
 * that itself, so describe the spin table QEMU provides.
 */
static void ppce500_fixup_cpus(void *fdt, uint32_t clock_freq,
                               uint32_t tb_freq, uint32_t bus_freq,
                               hwaddr spin_base, unsigned int smp_cpus)
{
    char path[256];
    int node = -1;

    while ((node = fdt_node_offset_by_prop_value(fdt, node, "device_type",
                                                 "cpu", 4)) >= 0) {
        const fdt32_t *reg;
        uint32_t cpu;

        if (fdt_get_path(fdt, node, path, sizeof(path)) < 0) {
            continue;
        }
        qemu_fdt_setprop_cell(fdt, path, "timebase-frequency", tb_freq);
        qemu_fdt_setprop_cell(fdt, path, "clock-frequency", clock_freq);
        qemu_fdt_setprop_cell(fdt, path, "bus-frequency", bus_freq);

        reg = fdt_getprop(fdt, node, "reg", NULL);
        if (!reg) {
            continue;
        }
        cpu = fdt32_to_cpu(*reg);
        if (cpu == 0) {
            continue;
        }
        if (cpu >= smp_cpus) {
            /* No such CPU in this machine, do not let the kernel try. */
            qemu_fdt_setprop_string(fdt, path, "status", "disabled");
            continue;
        }
        qemu_fdt_setprop_string(fdt, path, "enable-method", "spin-table");
        qemu_fdt_setprop_u64(fdt, path, "cpu-release-addr",
                             spin_base + cpu * 0x20);
    }
}

/*
 * The QEMU eTSEC model implements a single queue group, while the P1022
 * device tree describes one queue-group child node per group and Linux
 * enables the MAC through the last group's register block, which we do not
 * model.  Keep only the first group so the guest drives the registers that
 * actually exist.
 *
 * Firmware supplied trees may also carry an all-zero MAC address.  Linux
 * refuses to open such an interface, which leaves the boot hanging in ifup,
 * so derive a locally administered address from the group's unit address.
 */
static void ppce500_fixup_etsec(void *fdt)
{
    int node = -1;

    while ((node = fdt_node_offset_by_compatible(fdt, node,
                                                 "fsl,etsec2")) >= 0) {
        const uint8_t *old;
        const fdt32_t *reg;
        uint8_t mac[6];
        uint32_t group_base = 0;
        bool have_group = false;
        int child, next, len;

        for (child = fdt_first_subnode(fdt, node); child >= 0; child = next) {
            const char *name = fdt_get_name(fdt, child, NULL);

            next = fdt_next_subnode(fdt, child);
            if (!name || !g_str_has_prefix(name, "queue-group@")) {
                continue;
            }
            if (have_group) {
                fdt_del_node(fdt, child);
                continue;
            }
            have_group = true;

            reg = fdt_getprop(fdt, child, "reg", &len);
            if (reg && len >= sizeof(fdt32_t)) {
                group_base = fdt32_to_cpu(reg[0]);
            }
        }

        if (!have_group) {
            continue;
        }

        old = fdt_getprop(fdt, node, "local-mac-address", &len);
        if (old && len == 6 && memcmp(old, "\0\0\0\0\0\0", 6)) {
            continue;
        }

        mac[0] = 0x52;
        mac[1] = 0x54;
        mac[2] = 0x00;
        mac[3] = group_base >> 16;
        mac[4] = group_base >> 8;
        mac[5] = group_base;
        fdt_setprop(fdt, node, "local-mac-address", mac, sizeof(mac));
    }
}

/*
 * Firmware fills in the input clock of the UARTs, and trees meant to be
 * completed by firmware carry zero there.  Linux refuses to register a
 * UART without a clock, which leaves a directly booted kernel without a
 * console.  The emulated UART ignores the divisor, so any rate works.
 */
static void ppce500_fixup_serial(void *fdt, uint32_t freq)
{
    int node = -1;

    while ((node = fdt_node_offset_by_compatible(fdt, node,
                                                 "ns16550")) >= 0) {
        const fdt32_t *clk;
        int len;

        clk = fdt_getprop(fdt, node, "clock-frequency", &len);
        if (clk && len == sizeof(*clk) && fdt32_to_cpu(*clk)) {
            continue;
        }
        fdt_setprop_u32(fdt, node, "clock-frequency", freq);
    }
}

/*
 * The 1588 timer of the QorIQ Frame Manager is not modelled, and the
 * error path of its Linux driver calls a NULL function pointer when the
 * probe fails.  Hide the node from the guest.
 */
static void ppce500_fixup_unmodelled(void *fdt)
{
    int node = -1;

    while ((node = fdt_node_offset_by_compatible(fdt, node,
                                                 "fsl,fman-ptp-timer")) >= 0) {
        fdt_setprop_string(fdt, node, "status", "disabled");
    }
}

/* Whether the devices come from a supplied device tree */
static bool ppce500_populate_from_dtb(MachineState *machine)
{
    PPCE500MachineClass *pmc = PPCE500_MACHINE_GET_CLASS(machine);

    return machine->dtb && pmc->populate_from_dtb;
}

static int ppce500_load_device_tree(PPCE500MachineState *pms,
                                    hwaddr addr,
                                    hwaddr initrd_base,
                                    hwaddr initrd_size,
                                    hwaddr kernel_base,
                                    bool dry_run)
{
    MachineState *machine = MACHINE(pms);
    unsigned int smp_cpus = machine->smp.cpus;
    const PPCE500MachineClass *pmc = PPCE500_MACHINE_GET_CLASS(pms);
    CPUPPCState *env = cpu_env(first_cpu);
    int ret = -1;
    uint64_t mem_reg_property[] = { 0, cpu_to_be64(machine->ram_size) };
    int fdt_size;
    void *fdt;
    uint8_t hypercall[16];
    uint32_t clock_freq, tb_freq;
    int i;
    char compatible_sb[] = "fsl,mpc8544-immr\0simple-bus";
    char *soc;
    char *mpic;
    uint32_t mpic_ph;
    uint32_t msi_ph;
    char *gutil;
    char *pci;
    char *msi;
    uint32_t *pci_map = NULL;
    int len;
    uint32_t pci_ranges[14] =
        {
            0x2000000, 0x0, pmc->pci_mmio_bus_base,
            pmc->pci_mmio_base >> 32, pmc->pci_mmio_base,
            0x0, 0x20000000,

            0x1000000, 0x0, 0x0,
            pmc->pci_pio_base >> 32, pmc->pci_pio_base,
            0x0, 0x10000,
        };
    const char *dtb_file = machine->dtb;
    const char *toplevel_compat = machine->dt_compatible;
    uint8_t rng_seed[32];

    if (dtb_file) {
        char *filename;
        filename = qemu_find_file(QEMU_FILE_TYPE_DTB, dtb_file);
        if (!filename) {
            goto out;
        }

        fdt = load_device_tree(filename, &fdt_size);
        g_free(filename);
        if (!fdt) {
            goto out;
        }

        /*
         * Apply the runtime fixups below to the user-supplied device tree as
         * well.  Otherwise properties such as the memory size, the initrd
         * location and the kernel command line would be patched only in the
         * QEMU-side copy, never in the blob written to guest memory.
         */
        if (fdt_path_offset(fdt, "/memory") < 0) {
            qemu_fdt_add_subnode(fdt, "/memory");
        }
        qemu_fdt_setprop_cells(fdt, "/memory", "reg",
                               0, 0, machine->ram_size >> 32,
                               machine->ram_size);

        if (fdt_path_offset(fdt, "/chosen") < 0) {
            qemu_fdt_add_subnode(fdt, "/chosen");
        }
        if (initrd_size) {
            qemu_fdt_setprop_cell(fdt, "/chosen", "linux,initrd-start",
                                  initrd_base);
            qemu_fdt_setprop_cell(fdt, "/chosen", "linux,initrd-end",
                                  initrd_base + initrd_size);
        }
        if (kernel_base != -1ULL) {
            qemu_fdt_setprop_cells(fdt, "/chosen", "qemu,boot-kernel",
                                   0, 0, 0, 0);
        }
        if (machine->kernel_cmdline && machine->kernel_cmdline[0]) {
            qemu_fdt_setprop_string(fdt, "/chosen", "bootargs",
                                    machine->kernel_cmdline);
        }

        if (kvm_enabled()) {
            clock_freq = kvmppc_get_clockfreq();
            tb_freq = kvmppc_get_tbfreq();
        } else {
            clock_freq = pmc->clock_freq;
            /* Devices from the device tree may have adjusted the timebase */
            tb_freq = POWERPC_CPU(first_cpu)->env.tb_env->tb_freq;
        }
        ppce500_fixup_cpus(fdt, clock_freq, tb_freq, pmc->bus_freq,
                           pmc->spin_base, smp_cpus);
        ppce500_fixup_etsec(fdt);
        ppce500_fixup_serial(fdt, pmc->bus_freq);
        ppce500_fixup_unmodelled(fdt);

        goto done;
    }

    fdt = create_device_tree(&fdt_size);
    if (fdt == NULL) {
        goto out;
    }

    /* Manipulate device tree in memory. */
    qemu_fdt_setprop_cell(fdt, "/", "#address-cells", 2);
    qemu_fdt_setprop_cell(fdt, "/", "#size-cells", 2);

    qemu_fdt_add_subnode(fdt, "/memory");
    qemu_fdt_setprop_string(fdt, "/memory", "device_type", "memory");
    qemu_fdt_setprop(fdt, "/memory", "reg", mem_reg_property,
                     sizeof(mem_reg_property));

    qemu_fdt_add_subnode(fdt, "/chosen");
    if (initrd_size) {
        ret = qemu_fdt_setprop_cell(fdt, "/chosen", "linux,initrd-start",
                                    initrd_base);
        if (ret < 0) {
            fprintf(stderr, "couldn't set /chosen/linux,initrd-start\n");
        }

        ret = qemu_fdt_setprop_cell(fdt, "/chosen", "linux,initrd-end",
                                    (initrd_base + initrd_size));
        if (ret < 0) {
            fprintf(stderr, "couldn't set /chosen/linux,initrd-end\n");
        }

    }

    if (kernel_base != -1ULL) {
        qemu_fdt_setprop_cells(fdt, "/chosen", "qemu,boot-kernel", 0, 0, 0, 0);
    }

    ret = qemu_fdt_setprop_string(fdt, "/chosen", "bootargs",
                                      machine->kernel_cmdline);
    if (ret < 0)
        fprintf(stderr, "couldn't set /chosen/bootargs\n");

    qemu_guest_getrandom_nofail(rng_seed, sizeof(rng_seed));
    qemu_fdt_setprop(fdt, "/chosen", "rng-seed", rng_seed, sizeof(rng_seed));

    if (kvm_enabled()) {
        /* Read out host's frequencies */
        clock_freq = kvmppc_get_clockfreq();
        tb_freq = kvmppc_get_tbfreq();

        /* indicate KVM hypercall interface */
        qemu_fdt_add_subnode(fdt, "/hypervisor");
        qemu_fdt_setprop_string(fdt, "/hypervisor", "compatible",
                                "linux,kvm");
        kvmppc_get_hypercall(env, hypercall, sizeof(hypercall));
        qemu_fdt_setprop(fdt, "/hypervisor", "hcall-instructions",
                         hypercall, sizeof(hypercall));
        /* if KVM supports the idle hcall, set property indicating this */
        if (kvmppc_get_hasidle(env)) {
            qemu_fdt_setprop(fdt, "/hypervisor", "has-idle", NULL, 0);
        }
    } else {
        clock_freq = pmc->clock_freq;
        tb_freq = pmc->tb_freq;
    }

    /* Create CPU nodes */
    qemu_fdt_add_subnode(fdt, "/cpus");
    qemu_fdt_setprop_cell(fdt, "/cpus", "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, "/cpus", "#size-cells", 0);

    /* We need to generate the cpu nodes in reverse order, so Linux can pick
       the first node as boot node and be happy */
    for (i = smp_cpus - 1; i >= 0; i--) {
        CPUState *cpu;
        char *cpu_name;
        uint64_t cpu_release_addr = pmc->spin_base + (i * 0x20);

        cpu = qemu_get_cpu(i);
        if (cpu == NULL) {
            continue;
        }
        env = cpu_env(cpu);

        cpu_name = g_strdup_printf("/cpus/PowerPC,8544@%x", i);
        qemu_fdt_add_subnode(fdt, cpu_name);
        qemu_fdt_setprop_cell(fdt, cpu_name, "clock-frequency", clock_freq);
        qemu_fdt_setprop_cell(fdt, cpu_name, "timebase-frequency", tb_freq);
        qemu_fdt_setprop_string(fdt, cpu_name, "device_type", "cpu");
        qemu_fdt_setprop_cell(fdt, cpu_name, "reg", i);
        qemu_fdt_setprop_cell(fdt, cpu_name, "d-cache-line-size",
                              env->dcache_line_size);
        qemu_fdt_setprop_cell(fdt, cpu_name, "i-cache-line-size",
                              env->icache_line_size);
        qemu_fdt_setprop_cell(fdt, cpu_name, "d-cache-size", 0x8000);
        qemu_fdt_setprop_cell(fdt, cpu_name, "i-cache-size", 0x8000);
        qemu_fdt_setprop_cell(fdt, cpu_name, "bus-frequency", pmc->bus_freq);
        if (cpu->cpu_index) {
            qemu_fdt_setprop_string(fdt, cpu_name, "status", "disabled");
            qemu_fdt_setprop_string(fdt, cpu_name, "enable-method",
                                    "spin-table");
            qemu_fdt_setprop_u64(fdt, cpu_name, "cpu-release-addr",
                                 cpu_release_addr);
        } else {
            qemu_fdt_setprop_string(fdt, cpu_name, "status", "okay");
        }
        g_free(cpu_name);
    }

    qemu_fdt_add_subnode(fdt, "/aliases");
    /* XXX These should go into their respective devices' code */
    soc = g_strdup_printf("/soc@%"PRIx64, pmc->ccsrbar_base);
    qemu_fdt_add_subnode(fdt, soc);
    qemu_fdt_setprop_string(fdt, soc, "device_type", "soc");
    qemu_fdt_setprop(fdt, soc, "compatible", compatible_sb,
                     sizeof(compatible_sb));
    qemu_fdt_setprop_cell(fdt, soc, "#address-cells", 1);
    qemu_fdt_setprop_cell(fdt, soc, "#size-cells", 1);
    qemu_fdt_setprop_cells(fdt, soc, "ranges", 0x0,
                           pmc->ccsrbar_base >> 32, pmc->ccsrbar_base,
                           MPC85XX_CCSRBAR_SIZE);
    /* XXX should contain a reasonable value */
    qemu_fdt_setprop_cell(fdt, soc, "bus-frequency", 0);

    mpic = g_strdup_printf("%s/pic@%llx", soc, MPC8544_MPIC_REGS_OFFSET);
    qemu_fdt_add_subnode(fdt, mpic);
    qemu_fdt_setprop_string(fdt, mpic, "device_type", "open-pic");
    qemu_fdt_setprop_string(fdt, mpic, "compatible", "fsl,mpic");
    qemu_fdt_setprop_cells(fdt, mpic, "reg", MPC8544_MPIC_REGS_OFFSET,
                           0x40000);
    qemu_fdt_setprop_cell(fdt, mpic, "#address-cells", 0);
    qemu_fdt_setprop_cell(fdt, mpic, "#interrupt-cells", 2);
    mpic_ph = qemu_fdt_alloc_phandle(fdt);
    qemu_fdt_setprop_cell(fdt, mpic, "phandle", mpic_ph);
    qemu_fdt_setprop_cell(fdt, mpic, "linux,phandle", mpic_ph);
    qemu_fdt_setprop(fdt, mpic, "interrupt-controller", NULL, 0);

    /*
     * We have to generate ser1 first, because Linux takes the first
     * device it finds in the dt as serial output device. And we generate
     * devices in reverse order to the dt.
     */
    if (serial_hd(1)) {
        dt_serial_create(fdt, MPC8544_SERIAL1_REGS_OFFSET,
                         soc, pmc->clock_freq, mpic, "serial1", 1, false);
    }

    if (serial_hd(0)) {
        dt_serial_create(fdt, MPC8544_SERIAL0_REGS_OFFSET,
                         soc, pmc->clock_freq, mpic, "serial0", 0, true);
    }

    /* i2c */
    dt_i2c_create(fdt, soc, mpic, "i2c");

    dt_rtc_create(fdt, "i2c", "rtc");

    /* sdhc */
    if (pmc->has_esdhc) {
        dt_sdhc_create(fdt, soc, mpic);
    }

    gutil = g_strdup_printf("%s/global-utilities@%llx", soc,
                            MPC8544_UTIL_OFFSET);
    qemu_fdt_add_subnode(fdt, gutil);
    qemu_fdt_setprop_string(fdt, gutil, "compatible", "fsl,mpc8544-guts");
    qemu_fdt_setprop_cells(fdt, gutil, "reg", MPC8544_UTIL_OFFSET, 0x1000);
    qemu_fdt_setprop(fdt, gutil, "fsl,has-rstcr", NULL, 0);
    g_free(gutil);

    msi = g_strdup_printf("/%s/msi@%llx", soc, MPC8544_MSI_REGS_OFFSET);
    qemu_fdt_add_subnode(fdt, msi);
    qemu_fdt_setprop_string(fdt, msi, "compatible", "fsl,mpic-msi");
    qemu_fdt_setprop_cells(fdt, msi, "reg", MPC8544_MSI_REGS_OFFSET, 0x200);
    msi_ph = qemu_fdt_alloc_phandle(fdt);
    qemu_fdt_setprop_cells(fdt, msi, "msi-available-ranges", 0x0, 0x100);
    qemu_fdt_setprop_phandle(fdt, msi, "interrupt-parent", mpic);
    qemu_fdt_setprop_cells(fdt, msi, "interrupts",
        0xe0, 0x0,
        0xe1, 0x0,
        0xe2, 0x0,
        0xe3, 0x0,
        0xe4, 0x0,
        0xe5, 0x0,
        0xe6, 0x0,
        0xe7, 0x0);
    qemu_fdt_setprop_cell(fdt, msi, "phandle", msi_ph);
    qemu_fdt_setprop_cell(fdt, msi, "linux,phandle", msi_ph);
    g_free(msi);

    pci = g_strdup_printf("/pci@%llx",
                          pmc->ccsrbar_base + MPC8544_PCI_REGS_OFFSET);
    qemu_fdt_add_subnode(fdt, pci);
    qemu_fdt_setprop_cell(fdt, pci, "cell-index", 0);
    qemu_fdt_setprop_string(fdt, pci, "compatible", "fsl,mpc8540-pci");
    qemu_fdt_setprop_string(fdt, pci, "device_type", "pci");
    qemu_fdt_setprop_cells(fdt, pci, "interrupt-map-mask", 0xf800, 0x0,
                           0x0, 0x7);
    pci_map = pci_map_create(fdt, qemu_fdt_get_phandle(fdt, mpic),
                             pmc->pci_first_slot, pmc->pci_nr_slots,
                             &len);
    qemu_fdt_setprop(fdt, pci, "interrupt-map", pci_map, len);
    qemu_fdt_setprop_phandle(fdt, pci, "interrupt-parent", mpic);
    qemu_fdt_setprop_cells(fdt, pci, "interrupts", 24, 2);
    qemu_fdt_setprop_cells(fdt, pci, "bus-range", 0, 255);
    for (i = 0; i < 14; i++) {
        pci_ranges[i] = cpu_to_be32(pci_ranges[i]);
    }
    qemu_fdt_setprop_cell(fdt, pci, "fsl,msi", msi_ph);
    qemu_fdt_setprop(fdt, pci, "ranges", pci_ranges, sizeof(pci_ranges));
    qemu_fdt_setprop_cells(fdt, pci, "reg",
                           (pmc->ccsrbar_base + MPC8544_PCI_REGS_OFFSET) >> 32,
                           (pmc->ccsrbar_base + MPC8544_PCI_REGS_OFFSET),
                           0, 0x1000);
    qemu_fdt_setprop_cell(fdt, pci, "clock-frequency", 66666666);
    qemu_fdt_setprop_cell(fdt, pci, "#interrupt-cells", 1);
    qemu_fdt_setprop_cell(fdt, pci, "#size-cells", 2);
    qemu_fdt_setprop_cell(fdt, pci, "#address-cells", 3);
    qemu_fdt_setprop_string(fdt, "/aliases", "pci0", pci);
    g_free(pci);

    if (pmc->has_mpc8xxx_gpio) {
        create_dt_mpc8xxx_gpio(fdt, soc, mpic);
    }
    g_free(soc);

    platform_bus_create_devtree(pms, fdt, mpic);

    g_free(mpic);

    pmc->fixup_devtree(fdt);

    if (toplevel_compat) {
        qemu_fdt_setprop(fdt, "/", "compatible", toplevel_compat,
                         strlen(toplevel_compat) + 1);
    }

done:
    if (!dry_run) {
        physical_memory_write(addr, fdt, fdt_size);

        /* Set machine->fdt for 'dumpdtb' QMP/HMP command */
        g_free(machine->fdt);
        machine->fdt = fdt;
    } else {
        g_free(fdt);
    }
    ret = fdt_size;

out:
    g_free(pci_map);

    return ret;
}

typedef struct DeviceTreeParams {
    PPCE500MachineState *machine;
    hwaddr addr;
    hwaddr initrd_base;
    hwaddr initrd_size;
    hwaddr kernel_base;
    hwaddr kernel_size;
    Notifier notifier;
} DeviceTreeParams;

static void ppce500_reset_device_tree(void *opaque)
{
    DeviceTreeParams *p = opaque;
    MachineState *m = MACHINE(p->machine);
    ppce500_load_device_tree(p->machine, p->addr, p->initrd_base,
                             p->initrd_size, p->kernel_base, false);

    if (p->kernel_base != -1) {
        qemu_fdt_setprop_cells(m->fdt, "/chosen", "qemu,boot-kernel",
                               p->kernel_base >> 32, p->kernel_base,
                               p->kernel_size >> 32, p->kernel_size);
    }

    qemu_fdt_setprop_cells(m->fdt, "/memory", "reg",
                           0, 0,
                           m->ram_size >> 32, m->ram_size);

    /* The values took the place of placeholders of the same size */
    physical_memory_write(p->addr, m->fdt, fdt_totalsize(m->fdt));
}

static void ppce500_init_notify(Notifier *notifier, void *data)
{
    DeviceTreeParams *p = container_of(notifier, DeviceTreeParams, notifier);
    ppce500_reset_device_tree(p);
}

static int ppce500_prep_device_tree(PPCE500MachineState *machine,
                                    hwaddr addr,
                                    hwaddr initrd_base,
                                    hwaddr initrd_size,
                                    hwaddr kernel_base,
                                    hwaddr kernel_size)
{
    DeviceTreeParams *p = g_new(DeviceTreeParams, 1);
    p->machine = machine;
    p->addr = addr;
    p->initrd_base = initrd_base;
    p->initrd_size = initrd_size;
    p->kernel_base = kernel_base;
    p->kernel_size = kernel_size;

    qemu_register_reset_nosnapshotload(ppce500_reset_device_tree, p);
    p->notifier.notify = ppce500_init_notify;
    qemu_add_machine_init_done_notifier(&p->notifier);

    /* Issue the device tree loader once, so that we get the size of the blob */
    return ppce500_load_device_tree(machine, addr, initrd_base, initrd_size,
                                    kernel_base, true);
}

static hwaddr booke206_page_size_to_tlb(uint64_t size)
{
    return 63 - clz64(size / KiB);
}

void booke206_set_tlb(ppcmas_tlb_t *tlb, target_ulong va, hwaddr pa,
                      hwaddr len)
{
    tlb->mas1 = booke206_page_size_to_tlb(len) << MAS1_TSIZE_SHIFT;
    tlb->mas1 |= MAS1_VALID;
    tlb->mas2 = va & TARGET_PAGE_MASK;
    tlb->mas7_3 = pa & TARGET_PAGE_MASK;
    tlb->mas7_3 |= MAS3_UR | MAS3_UW | MAS3_UX | MAS3_SR | MAS3_SW | MAS3_SX;
}

static int booke206_initial_map_tsize(CPUPPCState *env)
{
    struct boot_info *bi = env->load_info;
    hwaddr dt_end;
    int ps;

    /* Our initial TLB entry needs to cover everything from 0 to
       the device tree top */
    dt_end = bi->dt_base + bi->dt_size;
    ps = booke206_page_size_to_tlb(dt_end) + 1;
    if (ps & 1) {
        /* e500v2 can only do even TLB size bits */
        ps++;
    }
    return ps;
}

static uint64_t mmubooke_initial_mapsize(CPUPPCState *env)
{
    int tsize;

    tsize = booke206_initial_map_tsize(env);
    return (1ULL << 10 << tsize);
}

static void ppce500_release_cpu_work(CPUState *cs, run_on_cpu_data data)
{
    CPUPPCState *env = cpu_env(cs);
    ppcmas_tlb_t *tlb = booke206_get_tlbm(env, 1, 0, 0);

    cpu_synchronize_state(cs);
    env->spr[SPR_BOOKE_PIR] = data.host_int;
    booke206_set_tlb(tlb, 0xfffff000, 0xfffff000, 4 * KiB);
    tlb->mas1 |= MAS1_IPROT;
    env->nip = 0xfffffffc;
#ifdef CONFIG_KVM
    env->tlb_dirty = true;
#endif

    cs->halted = 0;
    cs->exception_index = -1;
    cpu_resume(cs);
}

/*
 * A released core starts as out of reset: at the reset vector, with the
 * boot page at the top of the 32 bit address space mapped by TLB1 entry 0.
 */
void ppce500_release_cpu(CPUState *cs, uint32_t pir)
{
    async_run_on_cpu(cs, ppce500_release_cpu_work, RUN_ON_CPU_HOST_INT(pir));
}

static void ppce500_cpu_reset_sec(void *opaque)
{
    PowerPCCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);

    cpu_reset(cs);

    cs->exception_index = EXCP_HLT;
}

/*
 * The SoCs can boot from the SD card behind their eSDHC, which is the first
 * drive not attached to a controller.
 */
static BlockBackend *ppce500_sd_boot_drive(void)
{
    DriveInfo *di = drive_get(IF_NONE, 0, 0);

    return di ? blk_by_legacy_dinfo(di) : NULL;
}

/*
 * They can also boot from the SPI flash of their eSPI controller, whose
 * image starts at offset 0.
 */
static BlockBackend *ppce500_spi_boot_flash(void)
{
    Object *flash = object_resolve_type_unambiguous(TYPE_M25P80, NULL);

    return flash ? blk_by_dev(DEVICE(flash)) : NULL;
}

/*
 * The pre-boot loader (PBL) of the QorIQ SoCs reads its image from sector 8
 * of an SD card or from offset 0 of an SPI flash.  Its commands address the
 * CCSR at its reset address, and the ALTCBAR registers at CCSR offset 0x10.
 */
#define PBL_SD_OFFSET       0x1000
#define PBL_SPI_OFFSET      0

static bool ppce500_has_pbl(BlockBackend *blk, int64_t offset)
{
    uint32_t preamble;

    return blk && blk_pread(blk, offset, 4, &preamble, 0) >= 0 &&
           qoriq_pbl_present(&preamble, sizeof(preamble));
}

static void ppce500_pbl_boot(PowerPCCPU *cpu, BlockBackend *blk,
                             int64_t offset)
{
    Object *law = object_resolve_type_unambiguous("fsl,corenet-law", NULL);
    g_autofree uint8_t *pbl = g_malloc(QORIQ_PBL_MAX_SIZE);
    QorIQPblLayout layout = {
        .rcwsr = 0x0e0100,
        .altcbar = 0x000014,
        .altcbarh = 0x000010,
    };

    if (!law || blk_pread(blk, offset, QORIQ_PBL_MAX_SIZE, pbl, 0) < 0) {
        return;
    }
    /* The LAW registers start the CCSR, which is at its reset address */
    layout.ccsr = sysbus_mmio_get_region(SYS_BUS_DEVICE(law), 0)
                  ->container->addr;
    qoriq_pbl_run(CPU(cpu)->as, pbl, QORIQ_PBL_MAX_SIZE, &layout);

    /* The core starts at the reset vector, in what the PBL set up */
    cpu->env.nip = 0xfffffffc;
}

/*
 * The eSDHC boot of the PQ3 SoCs reads a block of configuration register
 * writes and the firmware from the card, as its "BOOT" signature at 0x40
 * says.
 */
static bool ppce500_has_boot_block(BlockBackend *blk)
{
    uint32_t boot_signature;

    return blk && blk_pread(blk, 0x40, 4, &boot_signature, 0) >= 0 &&
           ntohl(boot_signature) == 0x424f4f54; /* "BOOT" */
}

static void ppce500_boot_block_boot(PowerPCCPU *cpu, BlockBackend *blk)
{
    AddressSpace *as = CPU(cpu)->as;
    ppcmas_tlb_t *tlb = booke206_get_tlbm(&cpu->env, 1, 0, 0);
    uint32_t user_length;
    uint32_t source_address;
    uint32_t target_address;
    uint32_t execution_address;
    uint32_t num_config_entries;
    uint8_t buffer[0x100];

    if (blk_pread(blk, 0x48, 4, &user_length, 0) < 0) {
        return;
    }

    if (blk_pread(blk, 0x50, 4, &source_address, 0) < 0) {
        return;
    }

    if (blk_pread(blk, 0x58, 4, &target_address, 0) < 0) {
        return;
    }

    if (blk_pread(blk, 0x60, 4, &execution_address, 0) < 0) {
        return;
    }

    if (blk_pread(blk, 0x68, 4, &num_config_entries, 0) < 0) {
        return;
    }

    user_length = ntohl(user_length);
    source_address = ntohl(source_address);
    target_address = ntohl(target_address);
    execution_address = ntohl(execution_address);
    num_config_entries = ntohl(num_config_entries);

    for (uint32_t i = 0; i < num_config_entries; i++) {
        uint32_t address;
        uint32_t data;

        if (blk_pread(blk, 0x80 + (8 * i), 4, &address, 0) < 0) {
            continue;
        }

        if (blk_pread(blk, 0x84 + (8 * i), 4, &data, 0) < 0) {
            continue;
        }

        address = ntohl(address);
        data = ntohl(data);
        stl_be_phys(as, address, data);
    }

    for (uint32_t i = 0; i < user_length; i += sizeof(buffer)) {
        if (blk_pread(blk, source_address + i, sizeof(buffer), buffer, 0) < 0) {
            continue;
        }

        for (uint32_t j = 0; j < sizeof(buffer); j++) {
            stb_phys(as, target_address + i + j, buffer[j]);
        }
    }

    cpu->env.nip = execution_address;
    cpu->env.gpr[3] = 0;
    booke206_set_tlb(tlb, 0, 0, 4 * GiB);
}

/*
 * The drive the SoC boots itself from, if any, and where a PBL image would
 * start on it.  The real boards select the drive with their boot location
 * strapping; here it is the first one that carries a PBL image or a boot
 * block: the SD card, then the SPI flash.
 */
static BlockBackend *ppce500_boot_drive(MachineState *machine,
                                        int64_t *pbl_offset)
{
    const struct {
        BlockBackend *blk;
        int64_t pbl_offset;
    } drives[] = {
        { ppce500_sd_boot_drive(), PBL_SD_OFFSET },
        { ppce500_spi_boot_flash(), PBL_SPI_OFFSET },
    };

    if (!ppce500_populate_from_dtb(machine) || machine->kernel_filename) {
        return NULL;
    }

    for (int i = 0; i < ARRAY_SIZE(drives); i++) {
        BlockBackend *blk = drives[i].blk;

        if (ppce500_has_pbl(blk, drives[i].pbl_offset) ||
            ppce500_has_boot_block(blk)) {
            *pbl_offset = drives[i].pbl_offset;
            return blk;
        }
    }

    return NULL;
}

static void ppce500_boot_reset(PPCE500MachineState *pms, PowerPCCPU *cpu)
{
    int64_t pbl_offset;
    BlockBackend *blk = ppce500_boot_drive(MACHINE(pms), &pbl_offset);

    if (!blk) {
        return;
    }

    if (ppce500_has_pbl(blk, pbl_offset)) {
        ppce500_pbl_boot(cpu, blk, pbl_offset);
    } else {
        ppce500_boot_block_boot(cpu, blk);
    }
}

static void ppce500_cpu_reset(void *opaque)
{
    PowerPCCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);
    CPUPPCState *env = &cpu->env;
    struct boot_info *bi = env->load_info;
    uint64_t map_size = mmubooke_initial_mapsize(env);
    ppcmas_tlb_t *tlb = booke206_get_tlbm(env, 1, 0, 0);

    cpu_reset(cs);

    /* Set initial guest state. */
    cs->halted = 0;
    env->gpr[1] = (16 * MiB) - 8;
    if (bi->dt_base) {
        env->gpr[3] = bi->dt_base;
    }
    env->gpr[4] = 0;
    env->gpr[5] = 0;
    env->gpr[6] = EPAPR_MAGIC;
    env->gpr[7] = map_size;
    env->gpr[8] = 0;
    env->gpr[9] = 0;
    env->nip = bi->entry;
    /* create initial mapping */
    booke206_set_tlb(tlb, 0, 0, 4 * GiB);
#ifdef CONFIG_KVM
    env->tlb_dirty = true;
#endif
}

/*
 * The Tabor firmware reads the parameters of the DIMM from an SPD EEPROM on
 * the second I2C controller and cannot size the DRAM without it: it falls
 * back to a 16 MiB window and then crashes while relocating itself.  QEMU
 * knows how large the emulated DIMM is, so describe it to the firmware.
 *
 * The firmware carries Freescale's older DIMM parser, which lays out the
 * timing block one byte earlier than JEDEC does and checks a CRC16 over the
 * first 117 bytes that it expects at offsets 126 and 127.
 */
#define SPD_SIZE        512
#define SPD_CRC_OFFSET  126
#define SPD_CRC_LENGTH  117
#define SPD_DIMM_ADDR   0x51

static uint16_t ppce500_spd_crc16(const uint8_t *data, int len)
{
    uint16_t crc = 0;
    int i, bit;

    for (i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
        }
    }

    return crc;
}

static bool ppce500_build_spd(uint8_t *spd, uint64_t ram_size)
{
    /* SDRAM densities the parser knows, in Mbit */
    static const unsigned density_mbits[] = {
        256, 512, 1024, 2048, 4096, 8192, 16384,
    };
    /* SDRAM device widths, indexed by their code in byte 7 */
    static const unsigned device_width[] = { 4, 8, 16 };
    unsigned density = 0, width = 1, ranks = 1;
    uint64_t best_size = 0;
    unsigned d, w, r;
    uint16_t crc;

    /*
     * Look for the largest single DIMM the parser can describe that still
     * fits into the emulated RAM, so that the firmware never maps memory
     * that QEMU does not have.
     */
    for (d = 0; d < ARRAY_SIZE(density_mbits); d++) {
        for (w = 0; w < ARRAY_SIZE(device_width); w++) {
            unsigned devices = 64 / device_width[w];

            for (r = 1; r <= 4; r++) {
                uint64_t size = (uint64_t)r * devices * density_mbits[d] *
                                128 * 1024;

                if (size > ram_size || size <= best_size) {
                    continue;
                }
                best_size = size;
                density = d;
                width = w;
                ranks = r;
            }
        }
    }
    if (!best_size) {
        return false;
    }

    memset(spd, 0, SPD_SIZE);
    spd[0] = 0x92;              /* bytes in use */
    spd[1] = 0x11;              /* SPD revision 1.1 */
    spd[2] = 0x0b;              /* DDR3 SDRAM */
    spd[3] = 0x02;              /* unbuffered DIMM */
    spd[4] = density;           /* density in the low nibble */
    spd[5] = 0x11;              /* 14 row, 10 column address bits */
    spd[7] = (ranks - 1) << 3 | width;
    spd[8] = 0x03;              /* 64 bit bus, no ECC */
    spd[9] = 0x01;
    spd[10] = 0x08;
    spd[11] = 0x01;
    spd[12] = 0x08;
    spd[13] = 0x0c;             /* CAS latency bitmap */
    spd[14] = 0x3c;
    spd[16] = 0x6c;
    spd[17] = 0x78;
    spd[18] = 0x6c;
    spd[19] = 0x3c;
    spd[20] = 0x6c;
    spd[22] = 0xf0;
    spd[24] = 0x50;
    spd[26] = 0x3c;
    spd[27] = 0x3c;
    spd[29] = 0xf0;
    spd[31] = density;          /* rank density */

    crc = ppce500_spd_crc16(spd, SPD_CRC_LENGTH);
    spd[SPD_CRC_OFFSET] = crc & 0xff;
    spd[SPD_CRC_OFFSET + 1] = crc >> 8;

    return true;
}

/*
 * The T2080RDB carries a DDR3 SO-DIMM, whose SPD its U-Boot reads with the
 * JEDEC layout (unlike the A1222 firmware, see ppce500_build_spd()).
 * Describe a DDR3-1866 module, which matches the DDR clock of the board.
 */
#define DDR3_SPD_SIZE       256

static bool ppce500_build_spd_ddr3_jedec(uint8_t *spd, uint64_t ram_size)
{
    /* Per SDRAM density code 2 to 5 (1 to 8 Gbit): tRFC in units of 125 ps */
    static const uint16_t trfc[] = { 880, 1280, 2080, 2800 };
    unsigned density = 0, width = 0, ranks = 0, rows = 0, cols = 0;
    uint64_t best_size = 0;
    uint16_t crc;

    /* The largest module of x8 or x16 parts that fits into the RAM */
    for (unsigned d = 0; d < ARRAY_SIZE(trfc); d++) {
        for (unsigned w = 1; w <= 2; w++) {
            unsigned devices = 64 >> (w + 2);
            /* 8 banks: density = 2^(3 + rows + cols) * width */
            unsigned bits = 30 + d - 3 - (w + 2);

            for (unsigned r = 1; r <= 2; r++) {
                uint64_t size = (uint64_t)r * devices << (27 + d);

                if (size > ram_size || size <= best_size) {
                    continue;
                }
                best_size = size;
                density = d + 2;
                width = w;
                ranks = r;
                cols = MAX(bits - 16, 10);
                rows = bits - cols;
            }
        }
    }
    if (!best_size) {
        return false;
    }

    memset(spd, 0, DDR3_SPD_SIZE);
    spd[0] = 0x92;              /* CRC over 117 bytes, 176 of 256 in use */
    spd[1] = 0x11;              /* SPD revision 1.1 */
    spd[2] = 0x0b;              /* DDR3 SDRAM */
    spd[3] = 0x03;              /* SO-DIMM */
    spd[4] = density;           /* 8 banks */
    spd[5] = (rows - 12) << 3 | (cols - 9);
    spd[7] = (ranks - 1) << 3 | width;
    spd[8] = 0x03;              /* 64 bit bus, no ECC */
    spd[9] = 0x11;              /* fine timebase 1 ps */
    spd[10] = 1;                /* medium timebase 125 ps */
    spd[11] = 8;
    spd[12] = 9;                /* tCKmin 1.071 ns */
    spd[34] = (uint8_t)-54;
    spd[14] = 0xfc;             /* CL 6 to 14 */
    spd[15] = 0x07;
    spd[16] = 105;              /* tAAmin 13.125 ns */
    spd[17] = 120;              /* tWRmin 15 ns */
    spd[18] = 105;              /* tRCDmin 13.125 ns */
    spd[19] = 48;               /* tRRDmin 6 ns */
    spd[20] = 105;              /* tRPmin 13.125 ns */
    spd[21] = 0x11;             /* tRASmin 34 ns, tRCmin 47.125 ns */
    spd[22] = 0x10;
    spd[23] = 0x79;
    spd[24] = trfc[density - 2] & 0xff;
    spd[25] = trfc[density - 2] >> 8;
    spd[26] = 60;               /* tWTRmin 7.5 ns */
    spd[27] = 60;               /* tRTPmin 7.5 ns */
    spd[28] = 0x01;             /* tFAWmin 35 ns */
    spd[29] = 0x18;
    spd[30] = 0x83;             /* RZQ/6, RZQ/7, DLL off */

    crc = ppce500_spd_crc16(spd, SPD_CRC_LENGTH);
    spd[SPD_CRC_OFFSET] = crc & 0xff;
    spd[SPD_CRC_OFFSET + 1] = crc >> 8;

    return true;
}

/*
 * The T1040D4RDB carries a DDR4 UDIMM, whose JEDEC SPD firmware reads from
 * the first I2C controller.  DDR4 SPDs span two 256 byte pages, but all the
 * data firmware needs and checks lives in the first page, and firmware
 * ignores failures to switch pages.  So an EEPROM with the first page
 * suffices.
 */
#define DDR4_SPD_SIZE       256

static bool ppce500_build_spd_ddr4(uint8_t *spd, uint64_t ram_size)
{
    /* Per SDRAM density code 3 to 6 (2 to 16 Gbit) */
    static const struct {
        unsigned rows;              /* row address bits of x8 and x16 parts */
        uint16_t trfc1, trfc2, trfc4; /* in units of 125 ps */
    } dens[] = {
        { 14, 1280,  880,  720 },
        { 15, 2080, 1280,  880 },
        { 16, 2800, 2080, 1280 },
        { 17, 4400, 2800, 2080 },
    };
    unsigned density = 0, width = 0, ranks = 0;
    uint64_t best_size = 0;
    uint16_t crc;

    /*
     * Pick the largest DIMM that fits into the emulated RAM, so that the
     * firmware never maps memory QEMU does not have.  Prefer few ranks, as
     * the T1040D4RDB firmware only knows timings for ranks of 4 GiB, and
     * x8 parts.
     */
    for (unsigned r = 1; r <= 2; r++) {
        for (unsigned d = 0; d < ARRAY_SIZE(dens); d++) {
            for (unsigned w = 1; w <= 2; w++) {     /* x8, x16 */
                unsigned devices = 64 / (4 << w);
                uint64_t size = (uint64_t)r * devices * (2 * GiB << d) / 8;

                if (size > ram_size || size <= best_size) {
                    continue;
                }
                best_size = size;
                density = d;
                width = w;
                ranks = r;
            }
        }
    }
    if (!best_size) {
        return false;
    }

    memset(spd, 0, DDR4_SPD_SIZE);
    spd[0] = 0x23;              /* 384 bytes used, 512 total */
    spd[1] = 0x11;              /* SPD revision 1.1 */
    spd[2] = 0x0c;              /* DDR4 SDRAM */
    spd[3] = 0x02;              /* UDIMM */
    /* bank groups (x8: 4, x16: 2), 4 banks per group, density */
    spd[4] = (width == 1 ? 2 : 1) << 6 | (3 + density);
    spd[5] = (dens[density].rows - 12) << 3 | 1; /* rows, 10 columns */
    spd[11] = 0x03;             /* 1.2 V */
    spd[12] = (ranks - 1) << 3 | width;
    spd[13] = 0x03;             /* 64 bit bus, no ECC */
    spd[17] = 0x00;             /* MTB 125 ps, FTB 1 ps */
    spd[18] = 10;               /* tCKmin 1.25 ns (DDR4-1600) */
    spd[19] = 13;               /* tCKmax 1.6 ns */
    spd[124] = (uint8_t)-25;
    spd[20] = 0x38;             /* CL 10, 11, 12 */
    spd[24] = 110;              /* tAAmin 13.75 ns */
    spd[25] = 110;              /* tRCDmin 13.75 ns */
    spd[26] = 110;              /* tRPmin 13.75 ns */
    spd[27] = 0x11;             /* upper nibbles of tRCmin and tRASmin */
    spd[28] = 0x18;             /* tRASmin 35 ns */
    spd[29] = 0x86;             /* tRCmin 48.75 ns */
    stw_le_p(&spd[30], dens[density].trfc1);
    stw_le_p(&spd[32], dens[density].trfc2);
    stw_le_p(&spd[34], dens[density].trfc4);
    spd[37] = 200;              /* tFAWmin 25 ns */
    spd[38] = 40;               /* tRRD_Smin 5 ns */
    spd[39] = 48;               /* tRRD_Lmin 6 ns */
    spd[40] = 50;               /* tCCD_Lmin 6.25 ns */
    spd[42] = 120;              /* tWRmin 15 ns */
    spd[44] = 20;               /* tWTR_Smin 2.5 ns */
    spd[45] = 60;               /* tWTR_Lmin 7.5 ns */

    crc = ppce500_spd_crc16(spd, 126);
    stw_le_p(&spd[126], crc);

    spd[128] = 0x11;            /* module height 31 mm */
    spd[129] = 0x11;            /* module thickness */
    crc = ppce500_spd_crc16(&spd[128], 126);
    stw_le_p(&spd[254], crc);

    return true;
}

static I2CBus *ppce500_find_i2c_bus(QDevFdtContext *context, uint32_t addr)
{
    const void *fdt = context->fdt;
    int node = -1;

    while ((node = fdt_node_offset_by_compatible(fdt, node, "fsl-i2c")) >= 0) {
        const struct fdt_property *reg = fdt_get_property(fdt, node, "reg",
                                                          NULL);
        DeviceState *dev;

        if (!reg || be32_to_cpu(reg->len) < 8 ||
            ldl_be_p(reg->data) != addr) {
            continue;
        }
        dev = qdev_fdt_find_device(context, node);
        if (dev) {
            return (I2CBus *)qdev_get_child_bus(dev, "i2c");
        }
    }

    return NULL;
}

static void ppce500_add_spd_eeprom(QDevFdtContext *context, void *opaque)
{
    MachineState *machine = opaque;
    uint8_t spd[SPD_SIZE];
    I2CBus *bus;

    /* The T104xD4RDB boards share the layout of their DDR4 UDIMM slot */
    if (fdt_node_check_compatible(context->fdt, 0, "fsl,T1040D4RDB") == 0 ||
        fdt_node_check_compatible(context->fdt, 0, "fsl,T1042D4RDB") == 0) {
        bus = ppce500_find_i2c_bus(context, 0x118000);
        if (bus && ppce500_build_spd_ddr4(spd, machine->ram_size)) {
            at24c_eeprom_init_rom(bus, SPD_DIMM_ADDR, DDR4_SPD_SIZE, spd,
                                  DDR4_SPD_SIZE);
        }
        return;
    }

    if (fdt_node_check_compatible(context->fdt, 0, "fsl,T2080RDB") == 0) {
        bus = ppce500_find_i2c_bus(context, 0x118000);
        if (bus && ppce500_build_spd_ddr3_jedec(spd, machine->ram_size)) {
            at24c_eeprom_init_rom(bus, SPD_DIMM_ADDR, DDR3_SPD_SIZE, spd,
                                  DDR3_SPD_SIZE);
        }
        return;
    }

    /* The DIMM of the Tabor hangs off the second I2C controller. */
    bus = ppce500_find_i2c_bus(context, 0x3100);
    if (bus && ppce500_build_spd(spd, machine->ram_size)) {
        at24c_eeprom_init_rom(bus, SPD_DIMM_ADDR, SPD_SIZE, spd, SPD_SIZE);
    }
}

/*
 * Whether the core boots from a flash rather than from firmware loaded by
 * QEMU.  Machines described by a device tree boot from whatever the core
 * fetches its first instruction from, so look at the reset vector: it boots
 * from flash when the region there belongs to a flash with a backend.
 */
static bool ppce500_boots_from_flash(MachineState *machine)
{
    MemoryRegionSection section;
    Object *owner;
    bool ret = false;

    if (!ppce500_populate_from_dtb(machine)) {
        return drive_get(IF_PFLASH, 0, 0) != NULL;
    }

    section = memory_region_find(get_system_memory(), 0xfffffffcULL, 4);
    if (!section.mr) {
        return false;
    }
    owner = memory_region_owner(section.mr);
    if (object_dynamic_cast(owner, TYPE_PFLASH_CFI02)) {
        g_autofree char *drive = object_property_get_str(owner, "drive",
                                                         NULL);

        ret = drive && *drive;
    }
    memory_region_unref(section.mr);

    return ret;
}

void ppce500_init(MachineState *machine)
{
    MemoryRegion *address_space_mem = get_system_memory();
    PPCE500MachineState *pms = PPCE500_MACHINE(machine);
    PPCE500MachineClass *pmc = PPCE500_MACHINE_GET_CLASS(machine);
    MachineClass *mc = MACHINE_CLASS(pmc);
    uint64_t loadaddr;
    hwaddr kernel_base = -1LL;
    int64_t pbl_offset;
    int kernel_size = 0;
    hwaddr dt_base = 0;
    hwaddr initrd_base = 0;
    int initrd_size = 0;
    hwaddr cur_base = 0;
    char *filename;
    const char *payload_name;
    bool kernel_as_payload = false;
    hwaddr bios_entry = 0xfffffffc;
    target_long payload_size;
    void *fdt = NULL;
    int dt_size;
    int i;
    unsigned int smp_cpus = machine->smp.cpus;

    /*
     * The e500v1/v2 SoCs described by a device tree have an MPIC 2.0.  Guests
     * enable the error interrupt handling of the MPIC 4.x, which takes the
     * interrupt the PCI error handler of these SoCs wants.
     */
    if (ppce500_populate_from_dtb(machine) &&
        g_str_has_prefix(machine->cpu_type, "e500v")) {
        pmc->mpic_version = OPENPIC_MODEL_FSL_MPIC_20;
    }

    object_property_add_uint32_ptr(OBJECT(sysbus_get_default()), "mpic-version",
                                   &pmc->mpic_version, OBJ_PROP_FLAG_READ);

    for (i = 0; i < smp_cpus; i++) {
        PowerPCCPU *cpu;
        CPUPPCState *env;
        CPUState *cs;

        cpu = POWERPC_CPU(object_new(machine->cpu_type));
        env = &cpu->env;
        cs = CPU(cpu);

        if (env->mmu_model != POWERPC_MMU_BOOKE206) {
            error_report("MMU model %i not supported by this machine",
                         env->mmu_model);
            exit(1);
        }

        /*
         * Secondary CPU starts in halted state for now. Needs to change
         * when implementing non-kernel boot.
         */
        object_property_set_bool(OBJECT(cs), "start-powered-off", i != 0,
                                 &error_abort);
        qdev_realize_and_unref(DEVICE(cs), NULL, &error_fatal);

        env->spr_cb[SPR_BOOKE_PIR].default_value = cs->cpu_index = i;
        /*
         * The threads of a core are consecutive CPUs.  Out of reset, the
         * PIR of a multithreaded core holds the thread in its low three
         * bits and the core above, which Linux renumbers when it starts
         * a thread.
         */
        env->spr_cb[SPR_TIR].default_value = i % machine->smp.threads;
        if (machine->smp.threads > 1) {
            env->spr_cb[SPR_BOOKE_PIR].default_value =
                (i / machine->smp.threads) << 3 | i % machine->smp.threads;
        }
        /* The threads of an e6500 core share its TLB */
        if (i % machine->smp.threads && tcg_enabled()) {
            int first = i - i % machine->smp.threads;

            booke206_share_tlb(cpu, POWERPC_CPU(qemu_get_cpu(first)));
        }
        env->mpic_iack = pmc->ccsrbar_base + MPC8544_MPIC_REGS_OFFSET + 0xa0;

        ppc_booke_timers_init(cpu, pmc->tb_freq, PPC_TIMER_E500);

        /* Register reset handler */
        if (!i) {
            /* Primary CPU */
            qemu_register_reset(ppce500_cpu_reset, cpu);
            env->load_info = &pms->boot_info;
        } else {
            /* Secondary CPUs */
            qemu_register_reset(ppce500_cpu_reset_sec, cpu);
        }
    }

    if (!QEMU_IS_ALIGNED(machine->ram_size, RAM_SIZES_ALIGN)) {
        error_report("RAM size must be multiple of %" PRIu64, RAM_SIZES_ALIGN);
        exit(EXIT_FAILURE);
    }

    /*
     * Register Memory.  With a supplied device tree, RAM may be large enough
     * to reach the windows the SoC decodes at reset (CCSR, boot window).
     * Firmware only maps RAM there once it no longer needs those windows,
     * so let every other region take precedence over RAM.
     */
    memory_region_add_subregion_overlap(address_space_mem, 0, machine->ram,
                                        ppce500_populate_from_dtb(machine) ?
                                        -1 : 0);

    /*
     * The ePAPR spin table releases the secondary cores.  Firmware of a
     * board described by a device tree provides its own, so QEMU only
     * provides it when it plays firmware for a directly booted kernel.
     * The built-in devices always come with it, as U-Boot for this machine
     * relies on it.  It takes precedence over the devices of a board's
     * device tree, such as a NOR flash at its reset location that no
     * firmware moved out of the way.
     */
    if (machine->kernel_filename || !ppce500_populate_from_dtb(machine)) {
        DeviceState *spin = qdev_new("e500-spin");

        sysbus_realize_and_unref(SYS_BUS_DEVICE(spin), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(spin), 0, pmc->spin_base, 1);
    }

    filename = qemu_find_file(QEMU_FILE_TYPE_DTB, machine->dtb);
    if (filename && ppce500_populate_from_dtb(machine)) {
        fdt = load_device_tree(filename, &dt_size);
    }
    g_free(filename);

    if (fdt) {
        DeviceState *dev = qdev_new(TYPE_PLATFORM_BUS_DEVICE);
        SysBusDevice *s = SYS_BUS_DEVICE(dev);
        qdev_prop_set_uint32(dev, "num_irqs", pmc->platform_bus_num_irqs);
        qdev_prop_set_uint32(dev, "mmio_size", pmc->platform_bus_size);
        sysbus_init_mmio(s, address_space_mem);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        pms->pbus_dev = PLATFORM_BUS_DEVICE(dev);

        machine_fdt_populate(s, fdt, ppce500_add_spd_eeprom, machine);
    }

    if (!fdt) {
        PCIBus *pci_bus;
        /*
         * irq num for pin INTA, INTB, INTC and INTD is 1, 2, 3 and
         * 4 respectively
         */
        unsigned int pci_irq_nrs[PCI_NUM_PINS] = {1, 2, 3, 4};
        DeviceState *dev, *mpicdev;
        DriveInfo *dinfo;
        MemoryRegion *ccsr_addr_space;
        SysBusDevice *s;
        I2CBus *i2c;

        dev = qdev_new("e500-ccsr");
        s = SYS_BUS_DEVICE(dev);
        object_property_add_child(OBJECT(machine), "e500-ccsr", OBJECT(dev));
        sysbus_realize_and_unref(s, &error_fatal);
        ccsr_addr_space = sysbus_mmio_get_region(s, 0);
        memory_region_add_subregion(address_space_mem, pmc->ccsrbar_base,
                                    ccsr_addr_space);

        mpicdev = qdev_new("fsl_mpic");
        s = SYS_BUS_DEVICE(mpicdev);
        sysbus_realize_and_unref(s, &error_fatal);
        memory_region_add_subregion(ccsr_addr_space, MPC8544_MPIC_REGS_OFFSET,
                                    sysbus_mmio_get_region(s, 0));

        /* Serial */
        if (serial_hd(0)) {
            serial_mm_init(ccsr_addr_space, MPC8544_SERIAL0_REGS_OFFSET,
                           0, qdev_get_gpio_in(mpicdev, 42), 399193,
                           serial_hd(0), DEVICE_BIG_ENDIAN);
        }

        if (serial_hd(1)) {
            serial_mm_init(ccsr_addr_space, MPC8544_SERIAL1_REGS_OFFSET,
                           0, qdev_get_gpio_in(mpicdev, 42), 399193,
                           serial_hd(1), DEVICE_BIG_ENDIAN);
        }

        /* I2C */
        dev = qdev_new("fsl-i2c");
        s = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(s, &error_fatal);
        sysbus_connect_irq(s, 0, qdev_get_gpio_in(mpicdev, MPC8544_I2C_IRQ));
        memory_region_add_subregion(ccsr_addr_space, MPC8544_I2C_REGS_OFFSET,
                                    sysbus_mmio_get_region(s, 0));
        i2c = I2C_BUS(qdev_get_child_bus(dev, "i2c"));

        i2c_slave_create_simple(i2c, TYPE_DS1338, RTC_REGS_OFFSET);

        /* eSDHC */
        if (pmc->has_esdhc) {
            dev = qdev_new(TYPE_UNIMPLEMENTED_DEVICE);
            qdev_prop_set_string(dev, "name", "esdhc");
            qdev_prop_set_uint64(dev, "size", MPC85XX_ESDHC_REGS_SIZE);
            s = SYS_BUS_DEVICE(dev);
            sysbus_realize_and_unref(s, &error_fatal);
            memory_region_add_subregion(ccsr_addr_space,
                                        MPC85XX_ESDHC_REGS_OFFSET,
                                        sysbus_mmio_get_region(s, 0));

            dev = qdev_new(TYPE_FSL_ESDHC_BE);
            s = SYS_BUS_DEVICE(dev);
            sysbus_realize_and_unref(s, &error_fatal);
            sysbus_connect_irq(s, 0, qdev_get_gpio_in(mpicdev, MPC85XX_ESDHC_IRQ));
            memory_region_add_subregion(ccsr_addr_space, MPC85XX_ESDHC_REGS_OFFSET,
                                        sysbus_mmio_get_region(s, 0));
        }

        /* General Utility device */
        dev = qdev_new("mpc8544-guts");
        s = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(s, &error_fatal);
        memory_region_add_subregion(ccsr_addr_space, MPC8544_UTIL_OFFSET,
                                    sysbus_mmio_get_region(s, 0));

        /* PCI */
        dev = qdev_new("e500-pcihost");
        object_property_add_child(OBJECT(machine), "pci-host", OBJECT(dev));
        qdev_prop_set_uint32(dev, "first_slot", pmc->pci_first_slot);
        qdev_prop_set_uint32(dev, "first_pin_irq", pci_irq_nrs[0]);
        object_property_set_link(OBJECT(dev), "ccsr", OBJECT(ccsr_addr_space),
                                 &error_fatal);
        s = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(s, &error_fatal);
        for (i = 0; i < PCI_NUM_PINS; i++) {
            sysbus_connect_irq(s, i, qdev_get_gpio_in(mpicdev, pci_irq_nrs[i]));
        }

        memory_region_add_subregion(ccsr_addr_space, MPC8544_PCI_REGS_OFFSET,
                                    sysbus_mmio_get_region(s, 0));

        pci_bus = PCI_BUS(qdev_get_child_bus(dev, "pci.0"));
        if (!pci_bus) {
            printf("couldn't create PCI controller!\n");
        }

        if (pci_bus) {
            /* Register network interfaces. */
            pci_init_nic_devices(pci_bus, mc->default_nic);
        }

        if (pmc->has_mpc8xxx_gpio) {
            DeviceState *poweroff_dev;

            dev = qdev_new("mpc8xxx_gpio");
            /*
             * The power-off line is active high, so it must idle low until
             * the guest drives it.
             */
            qdev_prop_set_uint32(dev, "pull-up", ~MPC8XXX_GPIO_PIN0);
            s = SYS_BUS_DEVICE(dev);
            sysbus_realize_and_unref(s, &error_fatal);
            sysbus_connect_irq(s, 0, qdev_get_gpio_in(mpicdev, MPC8XXX_GPIO_IRQ));
            memory_region_add_subregion(ccsr_addr_space, MPC8XXX_GPIO_OFFSET,
                                        sysbus_mmio_get_region(s, 0));

            /* Power Off GPIO at Pin 0 */
            poweroff_dev = sysbus_create_simple("gpio-poweroff", -1, NULL);
            qdev_connect_gpio_out(dev, 0, qdev_get_gpio_in(poweroff_dev, 0));
        }

        /* Platform Bus Device */
        dev = qdev_new(TYPE_PLATFORM_BUS_DEVICE);
        dev->id = g_strdup(TYPE_PLATFORM_BUS_DEVICE);
        qdev_prop_set_uint32(dev, "num_irqs", pmc->platform_bus_num_irqs);
        qdev_prop_set_uint32(dev, "mmio_size", pmc->platform_bus_size);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        pms->pbus_dev = PLATFORM_BUS_DEVICE(dev);

        s = SYS_BUS_DEVICE(pms->pbus_dev);
        for (i = 0; i < pmc->platform_bus_num_irqs; i++) {
            int irqn = pmc->platform_bus_first_irq + i;
            sysbus_connect_irq(s, i, qdev_get_gpio_in(mpicdev, irqn));
        }

        memory_region_add_subregion(address_space_mem,
                                    pmc->platform_bus_base,
                                    &pms->pbus_dev->mmio);

        dinfo = drive_get(IF_PFLASH, 0, 0);
        if (dinfo) {
            BlockBackend *blk = blk_by_legacy_dinfo(dinfo);
            BlockDriverState *bs = blk_bs(blk);
            uint64_t mmio_size = memory_region_size(&pms->pbus_dev->mmio);
            uint64_t size = bdrv_getlength(bs);
            uint32_t sector_len = 64 * KiB;

            if (!is_power_of_2(size)) {
                error_report("Size of pflash file must be a power of two.");
                exit(1);
            }

            if (size > mmio_size) {
                error_report("Size of pflash file must not be bigger than %" PRIu64
                             " bytes.", mmio_size);
                exit(1);
            }

            if (!QEMU_IS_ALIGNED(size, sector_len)) {
                error_report("Size of pflash file must be a multiple of %" PRIu32
                             ".", sector_len);
                exit(1);
            }

            dev = qdev_new(TYPE_PFLASH_CFI01);
            qdev_prop_set_drive(dev, "drive", blk);
            qdev_prop_set_uint32(dev, "num-blocks", size / sector_len);
            qdev_prop_set_uint64(dev, "sector-length", sector_len);
            qdev_prop_set_uint8(dev, "width", 2);
            qdev_prop_set_bit(dev, "big-endian", true);
            qdev_prop_set_uint16(dev, "id0", 0x89);
            qdev_prop_set_uint16(dev, "id1", 0x18);
            qdev_prop_set_uint16(dev, "id2", 0x0000);
            qdev_prop_set_uint16(dev, "id3", 0x0);
            qdev_prop_set_string(dev, "name", "e500.flash");
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

            memory_region_add_subregion(&pms->pbus_dev->mmio, 0,
                                        pflash_cfi01_get_memory(PFLASH_CFI01(dev)));
        }
    }

    if (!ppce500_boots_from_flash(machine) &&
        !ppce500_boot_drive(machine, &pbl_offset)) {
        /*
         * Smart firmware defaults ahead!
         *
         * We follow the following table to select which payload we execute.
         *
         *  -kernel | -bios | payload
         * ---------+-------+---------
         *     N    |   Y   | u-boot
         *     N    |   N   | u-boot
         *     Y    |   Y   | u-boot
         *     Y    |   N   | kernel
         *
         * This ensures backwards compatibility with how we used to expose
         * -kernel to users but allows them to run through u-boot as well.
         */
        if (machine->firmware == NULL) {
            if (machine->kernel_filename) {
                payload_name = machine->kernel_filename;
                kernel_as_payload = true;
            } else {
                payload_name = "u-boot.e500";
            }
        } else {
            payload_name = machine->firmware;
        }

        filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, payload_name);
        if (!filename) {
            error_report("could not find firmware/kernel file '%s'", payload_name);
            exit(1);
        }

        payload_size = load_elf(filename, NULL, NULL, NULL,
                                &bios_entry, &loadaddr, NULL, NULL,
                                ELFDATA2MSB, PPC_ELF_MACHINE, 0, 0);
        if (payload_size < 0) {
            /*
             * Hrm. No ELF image? Try a uImage, maybe someone is giving us an
             * ePAPR compliant kernel
             */
            loadaddr = LOAD_UIMAGE_LOADADDR_INVALID;
            payload_size = load_uimage(filename, &bios_entry, &loadaddr, NULL,
                                       NULL, NULL);
            if (payload_size < 0) {
                error_report("could not load firmware '%s'", filename);
                exit(1);
            }
        }

        g_free(filename);

        if (kernel_as_payload) {
            kernel_base = loadaddr;
            kernel_size = payload_size;
        }

        cur_base = loadaddr + payload_size;
        if (cur_base < 32 * MiB) {
            /* u-boot occupies memory up to 32MB, so load blobs above */
            cur_base = 32 * MiB;
        }

        /* Load bare kernel only if no bios/u-boot has been provided */
        if (machine->kernel_filename && !kernel_as_payload) {
            kernel_base = cur_base;
            kernel_size = load_image_targphys(machine->kernel_filename,
                                              cur_base,
                                              machine->ram_size - cur_base,
                                              &error_fatal);
            cur_base += kernel_size;
        }

        /* Load initrd. */
        if (machine->initrd_filename) {
            initrd_base = (cur_base + INITRD_LOAD_PAD) & ~INITRD_PAD_MASK;
            initrd_size = load_image_targphys(machine->initrd_filename, initrd_base,
                                              machine->ram_size - initrd_base,
                                              &error_fatal);
            cur_base = initrd_base + initrd_size;
        }

        /*
         * Reserve space for dtb behind the kernel image because Linux has a bug
         * where it can only handle the dtb if it's within the first 64MB of where
         * <kernel> starts. dtb cannot not reach initrd_base because INITRD_LOAD_PAD
         * ensures enough space between kernel and initrd.  The kernel may
         * follow the firmware that boots it.
         */
        if (kernel_base != -1ULL) {
            dt_base = kernel_base + kernel_size;
        } else {
            dt_base = loadaddr + payload_size;
        }
        dt_base = (dt_base + DTC_LOAD_PAD) & ~DTC_PAD_MASK;
        if (dt_base + DTB_MAX_SIZE > machine->ram_size) {
                error_report("not enough memory for device tree");
                exit(1);
        }

        dt_size = ppce500_prep_device_tree(pms, dt_base,
                                           initrd_base, initrd_size,
                                           kernel_base, kernel_size);
        if (dt_size < 0) {
            error_report("couldn't load device tree");
            exit(1);
        }
        assert(dt_size < DTB_MAX_SIZE);
    }

    pms->boot_info.entry = bios_entry;
    pms->boot_info.dt_base = dt_base;
    pms->boot_info.dt_size = dt_size;
}

static void ppce500_reset(MachineState *ms, ResetType type)
{
    PPCE500MachineState *pms = PPCE500_MACHINE(ms);
    PowerPCCPU *cpu = POWERPC_CPU(first_cpu);

    qemu_devices_reset(type);

    ppce500_boot_reset(pms, cpu);
}

/*
 * A supplied device tree describes the cores of the board, so unless -smp
 * says otherwise, create as many CPUs as it lists.  The "reg" property of
 * a CPU node lists the threads of a multithreaded core, such as the two of
 * an e6500, each of which becomes a CPU of its own.
 */
static void ppce500_fixup_smp(MachineState *machine)
{
    MachineClass *mc = MACHINE_GET_CLASS(machine);
    g_autofree char *filename = NULL;
    g_autofree void *fdt = NULL;
    unsigned int n = 0, threads = 0;
    int size, cpus, node, addr_cells;

    if (!ppce500_populate_from_dtb(machine)) {
        return;
    }
    filename = qemu_find_file(QEMU_FILE_TYPE_DTB, machine->dtb);
    if (filename) {
        fdt = load_device_tree(filename, &size);
    }
    if (!fdt) {
        /* ppce500_init() reports the missing device tree */
        return;
    }

    cpus = fdt_path_offset(fdt, "/cpus");
    if (cpus < 0) {
        return;
    }
    addr_cells = fdt_address_cells(fdt, cpus);
    fdt_for_each_subnode(node, fdt, cpus) {
        const char *type = fdt_getprop(fdt, node, "device_type", NULL);
        unsigned int t = 1;
        int len;

        if (!type || strcmp(type, "cpu")) {
            continue;
        }
        if (fdt_getprop(fdt, node, "reg", &len) && addr_cells > 0 &&
            len >= addr_cells * 4) {
            t = len / (addr_cells * 4);
        }
        if (threads && t != threads) {
            error_report("The device tree describes cores with %u and %u "
                         "threads", threads, t);
            exit(1);
        }
        threads = t;
        n++;
    }
    if (!n) {
        return;
    }
    if (n * threads > mc->max_cpus) {
        error_report("The device tree describes %u CPUs, but the machine "
                     "supports at most %d", n * threads, mc->max_cpus);
        exit(1);
    }

    machine->smp.cpus = n * threads;
    machine->smp.max_cpus = n * threads;
    machine->smp.sockets = 1;
    machine->smp.cores = n;
    machine->smp.threads = threads;
}

/* The QorIQ blocks of the SoC act on the e500 cores */
static uint32_t ppce500_get_pvr(Object *obj)
{
    return cpu_env(first_cpu)->spr[SPR_PVR];
}

static uint32_t ppce500_get_svr(Object *obj)
{
    return cpu_env(first_cpu)->spr[SPR_E500_SVR];
}

static void ppce500_set_svr(Object *obj, uint32_t svr)
{
    CPUState *cs;

    CPU_FOREACH(cs) {
        cpu_env(cs)->spr[SPR_E500_SVR] = svr;
    }
}

static void ppce500_set_timer_freq(Object *obj, uint64_t hz)
{
    ppce500_set_tb_freq(hz);
}

static void ppce500_hold_timers(Object *obj, uint32_t cpu_mask)
{
    ppc_timebase_freeze(cpu_mask);
}

static void ppce500_release_core(Object *obj, CPUState *cs, uint32_t pir)
{
    ppce500_release_cpu(cs, pir);
}

static void ppce500_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);
    QorIQPlatformClass *qpc = QORIQ_PLATFORM_CLASS(klass);

    mc->fixup_smp = ppce500_fixup_smp;
    mc->reset = ppce500_reset;
    qpc->get_pvr = ppce500_get_pvr;
    qpc->get_svr = ppce500_get_svr;
    qpc->set_svr = ppce500_set_svr;
    qpc->set_timer_freq = ppce500_set_timer_freq;
    qpc->hold_timers = ppce500_hold_timers;
    qpc->release_core = ppce500_release_core;
}

static const TypeInfo ppce500_info = {
    .name          = TYPE_PPCE500_MACHINE,
    .parent        = TYPE_MACHINE,
    .abstract      = true,
    .instance_size = sizeof(PPCE500MachineState),
    .class_size    = sizeof(PPCE500MachineClass),
    .class_init    = ppce500_class_init,
    .interfaces    = (const InterfaceInfo[]) {
        { TYPE_QORIQ_PLATFORM },
        { }
    },
};

static void e500_register_types(void)
{
    type_register_static(&ppce500_info);
}

type_init(e500_register_types)
