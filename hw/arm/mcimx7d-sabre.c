/*
 * Copyright (c) 2018, Impinj, Inc.
 *
 * MCIMX7D_SABRE Board System emulation.
 *
 * Author: Andrey Smirnov <andrew.smirnov@gmail.com>
 *
 * This code is licensed under the GPL, version 2 or later.
 * See the file `COPYING' in the top level directory.
 *
 * It (partially) emulates a mcimx7d_sabre board, with a Freescale
 * i.MX7 SoC
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "hw/arm/fsl-imx7.h"
#include "hw/arm/boot.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "qemu/error-report.h"
#include "system/qtest.h"

#define TYPE_MCIMX7D_SABRE_MACHINE MACHINE_TYPE_NAME("mcimx7d-sabre")
OBJECT_DECLARE_SIMPLE_TYPE(Mcimx7dSabreMachineState,
                           MCIMX7D_SABRE_MACHINE)

struct Mcimx7dSabreMachineState {
    MachineState parent;

    struct arm_boot_info bootinfo;
    uint8_t boot_mode;
};

/*
 * Loads the image specified via -bios into the boot ROM region. Without
 * -kernel, the CPU then starts executing it at address 0, just like on real
 * hardware.
 */
static void mcimx7d_sabre_load_vbootrom(FslIMX7State *soc,
                                        const char *bios_name, Error **errp)
{
    g_autofree char *filename = NULL;

    filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, bios_name);
    if (!filename) {
        error_setg(errp, "Could not find vbootrom image '%s'", bios_name);
        return;
    }

    if (load_image_mr(filename, &soc->rom) < 0) {
        error_setg(errp, "Failed to load vbootrom image '%s'", bios_name);
    }
}

static void mcimx7d_sabre_init(MachineState *machine)
{
    Mcimx7dSabreMachineState *msms = MCIMX7D_SABRE_MACHINE(machine);
    FslIMX7State *s;
    int i;

    if (machine->ram_size > FSL_IMX7_MMDC_SIZE) {
        error_report("RAM size " RAM_ADDR_FMT " above max supported (%08x)",
                     machine->ram_size, FSL_IMX7_MMDC_SIZE);
        exit(1);
    }

    msms->bootinfo.loader_start = FSL_IMX7_MMDC_ADDR;
    msms->bootinfo.board_id = -1;
    msms->bootinfo.ram_size = machine->ram_size;
    msms->bootinfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;

    s = FSL_IMX7(object_new(TYPE_FSL_IMX7));
    object_property_add_child(OBJECT(machine), "soc", OBJECT(s));
    object_property_set_bool(OBJECT(s), "fec2-phy-connected", false,
                             &error_fatal);
    /* Boot from the SD card slot (USDHC1), see SRC_SBMR1/2 */
    object_property_set_uint(OBJECT(&s->src), "boot-cfg", 0x1000,
                             &error_fatal);
    object_property_set_uint(OBJECT(&s->src), "boot-mode", msms->boot_mode,
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s), &error_fatal);

    memory_region_add_subregion(get_system_memory(), FSL_IMX7_MMDC_ADDR,
                                machine->ram);

    for (i = 0; i < FSL_IMX7_NUM_USDHCS; i++) {
        BusState *bus;
        DeviceState *carddev;
        DriveInfo *di;
        BlockBackend *blk;

        di = drive_get(IF_SD, 0, i);
        blk = di ? blk_by_legacy_dinfo(di) : NULL;
        bus = qdev_get_child_bus(DEVICE(&s->usdhc[i]), "sd-bus");
        carddev = qdev_new(TYPE_SD_CARD);
        qdev_prop_set_drive_err(carddev, "drive", blk, &error_fatal);
        qdev_realize_and_unref(carddev, bus, &error_fatal);
    }

    if (machine->firmware) {
        mcimx7d_sabre_load_vbootrom(s, machine->firmware, &error_fatal);
    }

    if (!qtest_enabled()) {
        arm_load_kernel(&s->cpu[0], machine, &msms->bootinfo);
    }
}

static void mcimx7d_sabre_machine_init(MachineClass *mc)
{
    mc->desc = "Freescale i.MX7 DUAL SABRE (Cortex-A7)";
    mc->init = mcimx7d_sabre_init;
    mc->max_cpus = FSL_IMX7_NUM_CPUS;
    mc->default_cpus = FSL_IMX7_NUM_CPUS;
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "mcimx7d-sabre.ram";
    mc->auto_create_sdcard = true;
}

static void mcimx7d_sabre_instance_init(Object *obj)
{
    Mcimx7dSabreMachineState *msms = MCIMX7D_SABRE_MACHINE(obj);

    msms->boot_mode = 2;
    object_property_add_uint8_ptr(obj, "boot-mode", &msms->boot_mode,
                                  OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "boot-mode",
                                    "BOOT_MODE[1:0] pins: 0 = boot from fuses, "
                                    "1 = serial downloader, 2 = internal boot");
}

static void mcimx7d_sabre_class_init(ObjectClass *oc, const void *data)
{
    mcimx7d_sabre_machine_init(MACHINE_CLASS(oc));
}

static const TypeInfo mcimx7d_sabre_machine_types[] = {
    {
        .name = TYPE_MCIMX7D_SABRE_MACHINE,
        .parent = TYPE_MACHINE,
        .class_init = mcimx7d_sabre_class_init,
        .instance_init = mcimx7d_sabre_instance_init,
        .instance_size = sizeof(Mcimx7dSabreMachineState),
    },
};

DEFINE_TYPES(mcimx7d_sabre_machine_types)
