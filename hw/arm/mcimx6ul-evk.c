/*
 * Copyright (c) 2018 Jean-Christophe Dubois <jcd@tribudubois.net>
 *
 * MCIMX6UL_EVK Board System emulation.
 *
 * This code is licensed under the GPL, version 2 or later.
 * See the file `COPYING' in the top level directory.
 *
 * It (partially) emulates a mcimx6ul_evk board, with a Freescale
 * i.MX6ul SoC
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "hw/arm/fsl-imx6ul.h"
#include "hw/arm/boot.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "qemu/error-report.h"
#include "system/qtest.h"

#define TYPE_MCIMX6UL_EVK_MACHINE MACHINE_TYPE_NAME("mcimx6ul-evk")
OBJECT_DECLARE_SIMPLE_TYPE(Mcimx6ulEvkMachineState, MCIMX6UL_EVK_MACHINE)

struct Mcimx6ulEvkMachineState {
    MachineState parent;

    uint8_t boot_mode;
};

/*
 * Loads the image specified via -bios into the boot ROM region. Without
 * -kernel, the CPU then starts executing it at address 0, just like on real
 * hardware.
 */
static void mcimx6ul_evk_load_vbootrom(FslIMX6ULState *soc,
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

static void mcimx6ul_evk_init(MachineState *machine)
{
    Mcimx6ulEvkMachineState *mms = MCIMX6UL_EVK_MACHINE(machine);
    static struct arm_boot_info boot_info;
    FslIMX6ULState *s;
    int i;

    if (machine->ram_size > FSL_IMX6UL_MMDC_SIZE) {
        error_report("RAM size " RAM_ADDR_FMT " above max supported (%08x)",
                     machine->ram_size, FSL_IMX6UL_MMDC_SIZE);
        exit(1);
    }

    boot_info = (struct arm_boot_info) {
        .loader_start = FSL_IMX6UL_MMDC_ADDR,
        .board_id = -1,
        .ram_size = machine->ram_size,
        .psci_conduit = QEMU_PSCI_CONDUIT_SMC,
    };

    s = FSL_IMX6UL(object_new(TYPE_FSL_IMX6UL));
    object_property_add_child(OBJECT(machine), "soc", OBJECT(s));
    object_property_set_uint(OBJECT(s), "fec1-phy-num", 2, &error_fatal);
    object_property_set_uint(OBJECT(s), "fec2-phy-num", 1, &error_fatal);
    object_property_set_bool(OBJECT(s), "fec1-phy-connected", false,
                             &error_fatal);
    object_property_set_uint(OBJECT(s), "ram-size", machine->ram_size,
                             &error_fatal);
    /* Boot from the SD card slot (USDHC2), see SRC_SBMR1/2 */
    object_property_set_uint(OBJECT(&s->src), "boot-cfg", 0x0840,
                             &error_fatal);
    object_property_set_uint(OBJECT(&s->src), "boot-mode", mms->boot_mode,
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s), &error_fatal);

    memory_region_add_subregion(get_system_memory(), FSL_IMX6UL_MMDC_ADDR,
                                machine->ram);

    for (i = 0; i < FSL_IMX6UL_NUM_USDHCS; i++) {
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
        mcimx6ul_evk_load_vbootrom(s, machine->firmware, &error_fatal);
    }

    if (!qtest_enabled()) {
        arm_load_kernel(&s->cpu, machine, &boot_info);
    }
}

static void mcimx6ul_evk_machine_init(MachineClass *mc)
{
    mc->desc = "Freescale i.MX6UL Evaluation Kit (Cortex-A7)";
    mc->init = mcimx6ul_evk_init;
    mc->max_cpus = FSL_IMX6UL_NUM_CPUS;
    mc->default_ram_size = 512 * MiB;
    mc->default_ram_id = "mcimx6ul-evk.ram";
    mc->auto_create_sdcard = true;
}

static void mcimx6ul_evk_instance_init(Object *obj)
{
    Mcimx6ulEvkMachineState *mms = MCIMX6UL_EVK_MACHINE(obj);

    mms->boot_mode = 2;
    object_property_add_uint8_ptr(obj, "boot-mode", &mms->boot_mode,
                                  OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "boot-mode",
                                    "BOOT_MODE[1:0] pins: 0 = boot from fuses, "
                                    "1 = serial downloader, 2 = internal boot");
}

static void mcimx6ul_evk_class_init(ObjectClass *oc, const void *data)
{
    mcimx6ul_evk_machine_init(MACHINE_CLASS(oc));
}

static const TypeInfo mcimx6ul_evk_machine_types[] = {
    {
        .name = TYPE_MCIMX6UL_EVK_MACHINE,
        .parent = TYPE_MACHINE,
        .class_init = mcimx6ul_evk_class_init,
        .instance_init = mcimx6ul_evk_instance_init,
        .instance_size = sizeof(Mcimx6ulEvkMachineState),
    },
};

DEFINE_TYPES(mcimx6ul_evk_machine_types)
