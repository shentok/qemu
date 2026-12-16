/*
 * NXP i.MX 8MM Evaluation Kit System Emulation
 *
 * Copyright (c) 2025, NXP Semiconductors
 * Author: Gaurav Sharma <gaurav.sharma_7@nxp.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "system/address-spaces.h"
#include "hw/arm/boot.h"
#include "hw/arm/fsl-imx8mm.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "system/kvm.h"
#include "system/qtest.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include <libfdt.h>

#define TYPE_IMX8MM_EVK_MACHINE MACHINE_TYPE_NAME("imx8mm-evk")
OBJECT_DECLARE_SIMPLE_TYPE(Imx8mmEvkMachineState, IMX8MM_EVK_MACHINE)

struct Imx8mmEvkMachineState {
    MachineState parent;

    struct arm_boot_info bootinfo;
    uint8_t boot_mode;
    char *usdhc_cd_gpio[FSL_IMX8MM_NUM_USDHCS];
};

static void imx8mm_evk_modify_dtb(const struct arm_boot_info *info, void *fdt)
{
    int i, offset;

    /* Temporarily disable following nodes until they are implemented */
    const char *nodes_to_remove[] = {
        "nxp,imx8mm-fspi",
        "fsl,imx8mm-mipi-csi",
        "fsl,imx8mm-mipi-dsim"
    };

    for (i = 0; i < ARRAY_SIZE(nodes_to_remove); i++) {
        const char *dev_str = nodes_to_remove[i];

        offset = fdt_node_offset_by_compatible(fdt, -1, dev_str);
        while (offset >= 0) {
            fdt_nop_node(fdt, offset);
            offset = fdt_node_offset_by_compatible(fdt, offset, dev_str);
        }
    }

    /* Remove cpu-idle-states property from CPU nodes */
    offset = fdt_node_offset_by_compatible(fdt, -1, "arm,cortex-a53");
    while (offset >= 0) {
        fdt_nop_property(fdt, offset, "cpu-idle-states");
        offset = fdt_node_offset_by_compatible(fdt, offset, "arm,cortex-a53");
    }

    if (kvm_enabled()) {
        /* Use system counter frequency from host CPU to fix time in guest */
        offset = fdt_node_offset_by_compatible(fdt, -1, "arm,armv8-timer");
        while (offset >= 0) {
            fdt_nop_property(fdt, offset, "clock-frequency");
            offset = fdt_node_offset_by_compatible(fdt, offset, "arm,armv8-timer");
        }
    }
}

static void imx8mm_evk_init(MachineState *machine)
{
    Imx8mmEvkMachineState *ims = IMX8MM_EVK_MACHINE(machine);
    FslImx8mmState *s;

    if (machine->ram_size > FSL_IMX8MM_RAM_SIZE_MAX) {
        error_report("RAM size " RAM_ADDR_FMT " above max supported (%08" PRIx64 ")",
                     machine->ram_size, FSL_IMX8MM_RAM_SIZE_MAX);
        exit(1);
    }

    ims->bootinfo.loader_start = FSL_IMX8MM_RAM_START;
    ims->bootinfo.board_id = -1;
    ims->bootinfo.ram_size = machine->ram_size;
    ims->bootinfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    ims->bootinfo.modify_dtb = imx8mm_evk_modify_dtb;

    s = FSL_IMX8MM(object_new(TYPE_FSL_IMX8MM));
    object_property_add_child(OBJECT(machine), "soc", OBJECT(s));
    object_property_set_uint(OBJECT(&s->src), "boot-mode", ims->boot_mode,
                             &error_fatal);
    if (machine->firmware) {
        object_property_set_str(OBJECT(s), "boot-rom-path",
                                machine->firmware, &error_fatal);
    }
    object_property_set_uint(OBJECT(s), "fec1-phy-num", 1, &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s), &error_fatal);

    for (int i = 0; i < FSL_IMX8MM_NUM_USDHCS; i++) {
        const char *spec = ims->usdhc_cd_gpio[i];
        unsigned int ctrl, line;
        int len = 0;

        if (!spec || !spec[0]) {
            continue;
        }
        if (sscanf(spec, "gpio%u:%u%n", &ctrl, &line, &len) != 2 || spec[len]
            || ctrl < 1 || ctrl > FSL_IMX8MM_NUM_GPIOS || line > 31) {
            error_report("usdhc%d-cd-gpio: expected \"gpio<1..%d>:<0..31>\", "
                         "got \"%s\"", i + 1, FSL_IMX8MM_NUM_GPIOS, spec);
            exit(1);
        }
        qdev_connect_gpio_out_named(DEVICE(&s->usdhc[i]), "card-inserted", 0,
                                    qdev_get_gpio_in(DEVICE(&s->gpio[ctrl - 1]),
                                                     line));
    }

    memory_region_add_subregion(get_system_memory(), FSL_IMX8MM_RAM_START,
                                machine->ram);

    for (int i = 0; i < FSL_IMX8MM_NUM_USDHCS; i++) {
        BusState *bus;
        DeviceState *carddev;
        BlockBackend *blk;
        DriveInfo *di = drive_get(IF_SD, i, 0);

        if (!di) {
            continue;
        }

        blk = blk_by_legacy_dinfo(di);
        bus = qdev_get_child_bus(DEVICE(&s->usdhc[i]), "sd-bus");
        /* USDHC3 is wired to the on-board eMMC on the EVK */
        carddev = qdev_new(i == 2 ? TYPE_EMMC : TYPE_SD_CARD);
        qdev_prop_set_drive_err(carddev, "drive", blk, &error_fatal);
        qdev_realize_and_unref(carddev, bus, &error_fatal);
    }

    if (!qtest_enabled()) {
        arm_load_kernel(&s->cpu[0], machine, &ims->bootinfo);
    }
}

static const char *imx8mm_evk_get_default_cpu_type(const MachineState *ms)
{
    if (kvm_enabled()) {
        return ARM_CPU_TYPE_NAME("host");
    }

    return ARM_CPU_TYPE_NAME("cortex-a53");
}

static void imx8mm_evk_machine_init(MachineClass *mc)
{
    mc->desc = "NXP i.MX 8MM EVK Board";
    mc->init = imx8mm_evk_init;
    mc->default_cpus = FSL_IMX8MM_NUM_CPUS + FSL_IMX8MM_NUM_CM4;
    mc->min_cpus = FSL_IMX8MM_NUM_CPUS + FSL_IMX8MM_NUM_CM4;
    mc->max_cpus = FSL_IMX8MM_NUM_CPUS + FSL_IMX8MM_NUM_CM4;
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "imx8mm-evk.ram";
    mc->get_default_cpu_type = imx8mm_evk_get_default_cpu_type;
}

static void imx8mm_evk_get_cd_gpio(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    char **spec = opaque;
    const char *str = *spec ? *spec : "";

    visit_type_str(v, name, (char **)&str, errp);
}

static void imx8mm_evk_set_cd_gpio(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    char **spec = opaque;
    char *str;

    if (!visit_type_str(v, name, &str, errp)) {
        return;
    }
    g_free(*spec);
    *spec = str;
}

static void imx8mm_evk_instance_init(Object *obj)
{
    Imx8mmEvkMachineState *ims = IMX8MM_EVK_MACHINE(obj);

    for (int i = 0; i < FSL_IMX8MM_NUM_USDHCS; i++) {
        g_autofree char *name = g_strdup_printf("usdhc%d-cd-gpio", i + 1);
        g_autofree char *desc = g_strdup_printf(
            "GPIO input which is high while a card is inserted into USDHC%d, "
            "e.g. \"gpio2:18\". Empty: not connected", i + 1);

        object_property_add(obj, name, "str", &str_type_info,
                            imx8mm_evk_get_cd_gpio, imx8mm_evk_set_cd_gpio,
                            NULL, &ims->usdhc_cd_gpio[i]);
        object_property_set_description(obj, name, desc);
    }
    /*
     * SD2_DATA3 is routed to GPIO2_IO18 on the EVK, where NXP's U-Boot SPL
     * detects the card. USDHC1 and USDHC3 are non-removable there.
     */
    ims->usdhc_cd_gpio[1] = g_strdup("gpio2:18");

    object_property_add_uint8_ptr(obj, "boot-mode", &ims->boot_mode,
                                  OBJ_PROP_FLAG_READWRITE);
}

static void imx8mm_evk_class_init(ObjectClass *oc, const void *data)
{
    imx8mm_evk_machine_init(MACHINE_CLASS(oc));
}

static const TypeInfo imx8mm_evk_machine_types[] = {
    {
        .name = TYPE_IMX8MM_EVK_MACHINE,
        .parent = TYPE_MACHINE,
        .class_init = imx8mm_evk_class_init,
        .instance_init = imx8mm_evk_instance_init,
        .instance_size = sizeof(Imx8mmEvkMachineState),
    },
};

DEFINE_TYPES(imx8mm_evk_machine_types)
