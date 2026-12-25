/*
 * Arm machine populated from a device tree
 *
 * The machine creates the cores, the RAM and the devices that the device
 * tree given with -dtb describes, so that a tree written for a real board
 * makes QEMU emulate that board as far as QEMU models its devices.  The
 * kernel given with -kernel then boots on it with the same tree, as QEMU
 * provides PSCI for it.
 *
 * Alternatively, the machine boots the firmware of the board: TF-A BL31,
 * given with -bios, which runs the BL33 given with -kernel, e.g. U-Boot.
 * QEMU plays BL2 then, which loads both and tells BL31 about them.
 *
 * Without either, the SoC boots itself from its flash as the real one
 * does: QEMU plays the pre-boot loader, which typically copies BL2 to the
 * on-chip RAM, and the boot core starts where the loader points it to.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <libfdt.h>
#include "elf.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/arm/boot.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/platform-bus.h"
#include "hw/core/qdev-dt-interface.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/qoriq.h"
#include "hw/core/sysbus.h"
#include "hw/intc/arm_gic.h"
#include "hw/misc/qoriq.h"
#include "system/reset.h"
#include "system/device_tree.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/arm-powerctl.h"

#define TYPE_ARM_DTB_MACHINE MACHINE_TYPE_NAME("arm-dtb")
OBJECT_DECLARE_SIMPLE_TYPE(ArmDtbMachineState, ARM_DTB_MACHINE)

#define ARM_DTB_MAX_CPUS     16
#define ARM_DTB_MAX_BANKS    4

typedef struct ArmDtbBank {
    hwaddr base;
    uint64_t size;
} ArmDtbBank;

struct ArmDtbMachineState {
    MachineState parent_obj;

    void *fdt;
    int fdt_size;
    ArmDtbBank banks[ARM_DTB_MAX_BANKS];
    unsigned int num_banks;
    MemoryRegion ram_alias[ARM_DTB_MAX_BANKS];
    MemoryRegion ocram;
    const struct ArmDtbSoc *soc;
    struct arm_boot_info binfo;
    /* The rate of the counter of the cores, 0 for the default */
    uint64_t timer_freq;
    /* Firmware boot: entry of BL31 and the parameters BL2 passes it */
    uint64_t bl31_entry;
    hwaddr bl_params;
};

/* The device tree */

static void *arm_dtb_load_fdt(MachineState *machine, int *size)
{
    g_autofree char *filename = NULL;

    if (!machine->dtb) {
        return NULL;
    }
    filename = qemu_find_file(QEMU_FILE_TYPE_DTB, machine->dtb);
    return filename ? load_device_tree(filename, size) : NULL;
}

static bool arm_dtb_is_cpu(const void *fdt, int node)
{
    const char *type = fdt_getprop(fdt, node, "device_type", NULL);

    return type && !strcmp(type, "cpu");
}

/* Take the number of cores from the device tree, unless -smp is given */
static void arm_dtb_fixup_smp(MachineState *machine)
{
    g_autofree void *fdt = NULL;
    unsigned int n = 0;
    int size, cpus, node;

    fdt = arm_dtb_load_fdt(machine, &size);
    cpus = fdt ? fdt_path_offset(fdt, "/cpus") : -1;
    if (cpus < 0) {
        /* arm_dtb_init() reports the missing device tree */
        return;
    }
    fdt_for_each_subnode(node, fdt, cpus) {
        n += arm_dtb_is_cpu(fdt, node);
    }
    if (!n) {
        return;
    }
    if (n > ARM_DTB_MAX_CPUS) {
        error_report("The device tree describes %u CPUs, but the machine "
                     "supports at most %d", n, ARM_DTB_MAX_CPUS);
        exit(1);
    }

    machine->smp.cpus = n;
    machine->smp.max_cpus = n;
    machine->smp.sockets = 1;
    machine->smp.cores = n;
    machine->smp.threads = 1;
}

/* The cores */

/* The QEMU type of a core, e.g. "cortex-a53-arm-cpu" for "arm,cortex-a53" */
static const char *arm_dtb_cpu_type(const void *fdt, int node)
{
    int count = fdt_stringlist_count(fdt, node, "compatible");

    for (int i = 0; i < count; i++) {
        const char *compat = fdt_stringlist_get(fdt, node, "compatible", i,
                                                NULL);
        g_autofree char *type = NULL;
        ObjectClass *oc;

        if (!compat || !g_str_has_prefix(compat, "arm,")) {
            continue;
        }
        type = g_strdup_printf(ARM_CPU_TYPE_NAME("%s"), compat + 4);
        oc = object_class_by_name(type);
        if (oc && object_class_dynamic_cast(oc, TYPE_ARM_CPU)) {
            return object_class_get_name(oc);
        }
    }

    return NULL;
}

/* Whether QEMU boots a kernel itself, rather than the board's firmware */
static bool arm_dtb_boots_kernel(MachineState *machine)
{
    return machine->kernel_filename && !machine->firmware;
}

static void arm_dtb_create_cpus(MachineState *machine, const void *fdt)
{
    ArmDtbMachineState *s = ARM_DTB_MACHINE(machine);
    int cpus = fdt_path_offset(fdt, "/cpus");
    unsigned int n = 0;
    int node;

    if (cpus < 0) {
        error_report("The device tree describes no CPUs");
        exit(1);
    }

    fdt_for_each_subnode(node, fdt, cpus) {
        const char *type;
        const fdt32_t *reg;
        uint64_t affinity;
        Object *cpu;
        int len;

        if (!arm_dtb_is_cpu(fdt, node) || n >= machine->smp.cpus) {
            continue;
        }

        type = arm_dtb_cpu_type(fdt, node);
        if (!type) {
            error_report("%s: CPU type %s not supported",
                         fdt_get_name(fdt, node, NULL),
                         (const char *)fdt_getprop(fdt, node, "compatible",
                                                   NULL));
            exit(1);
        }

        /* The ID of a core in "reg" is its affinity */
        reg = fdt_getprop(fdt, node, "reg", &len);
        affinity = n;
        if (reg && len == 4) {
            affinity = fdt32_to_cpu(reg[0]);
        } else if (reg && len == 8) {
            affinity = fdt64_to_cpu(*(const fdt64_t *)reg);
        }

        cpu = object_new(type);
        object_property_set_int(cpu, "mp-affinity", affinity, &error_abort);
        if (s->timer_freq) {
            object_property_set_uint(cpu, "cntfrq", s->timer_freq,
                                     &error_abort);
        }
        if (!arm_dtb_boots_kernel(machine)) {
            /*
             * The firmware starts at EL3 on the boot core, and releases
             * the others.
             */
            object_property_set_uint(cpu, "rvbar", s->bl31_entry,
                                     &error_abort);
            object_property_set_bool(cpu, "start-powered-off", n > 0,
                                     &error_abort);
        } else if (object_property_find(cpu, "has_el3")) {
            /*
             * QEMU plays the secure firmware for a directly booted kernel,
             * which it enters at EL2.
             */
            object_property_set_bool(cpu, "has_el3", false, &error_abort);
        }
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        object_unref(cpu);
        n++;
    }

    if (n < machine->smp.cpus) {
        error_report("The device tree describes %u CPUs, not %u", n,
                     machine->smp.cpus);
        exit(1);
    }
}

/* The RAM: the banks of the memory nodes, filled in turn */

static void arm_dtb_find_banks(ArmDtbMachineState *s, const void *fdt)
{
    int ac = fdt_address_cells(fdt, 0);
    int sc = fdt_size_cells(fdt, 0);
    int node;

    fdt_for_each_subnode(node, fdt, 0) {
        const char *type = fdt_getprop(fdt, node, "device_type", NULL);
        const fdt32_t *reg;
        int len;

        if (!type || strcmp(type, "memory")) {
            continue;
        }
        reg = fdt_getprop(fdt, node, "reg", &len);
        len /= sizeof(fdt32_t);
        for (int i = 0; reg && i + ac + sc <= len; i += ac + sc) {
            ArmDtbBank bank = { 0, 0 };

            for (int j = 0; j < ac; j++) {
                bank.base = bank.base << 32 | fdt32_to_cpu(reg[i + j]);
            }
            for (int j = 0; j < sc; j++) {
                bank.size = bank.size << 32 | fdt32_to_cpu(reg[i + ac + j]);
            }
            if (bank.size && s->num_banks < ARM_DTB_MAX_BANKS) {
                s->banks[s->num_banks++] = bank;
            }
        }
    }
}

static void arm_dtb_map_ram(ArmDtbMachineState *s, MachineState *machine)
{
    uint64_t offset = 0;

    if (!s->num_banks) {
        error_report("The device tree describes no memory");
        exit(1);
    }

    for (unsigned int i = 0; i < s->num_banks && offset < machine->ram_size;
         i++) {
        uint64_t size = MIN(s->banks[i].size, machine->ram_size - offset);
        g_autofree char *name = g_strdup_printf("ram%u", i);

        memory_region_init_alias(&s->ram_alias[i], OBJECT(s), name,
                                 machine->ram, offset, size);
        memory_region_add_subregion(get_system_memory(), s->banks[i].base,
                                    &s->ram_alias[i]);
        s->banks[i].size = size;
        offset += size;
    }

    if (offset < machine->ram_size) {
        error_report("The device tree describes room for %" PRIu64 " MiB "
                     "of RAM, not %" PRIu64 " MiB", offset / MiB,
                     (uint64_t)machine->ram_size / MiB);
        exit(1);
    }
}

static void arm_dtb_fixup_dtb(void *fdt);

/* Describe the RAM to the kernel as it is mapped */
static void arm_dtb_modify_dtb(const struct arm_boot_info *info, void *fdt)
{
    ArmDtbMachineState *s = container_of(info, ArmDtbMachineState, binfo);
    int ac = fdt_address_cells(fdt, 0);
    int sc = fdt_size_cells(fdt, 0);
    char **paths = qemu_fdt_node_unit_path(fdt, "memory", &error_fatal);

    for (int i = 0; paths[i]; i++) {
        qemu_fdt_nop_node(fdt, paths[i]);
    }
    g_strfreev(paths);

    for (unsigned int i = 0; i < s->num_banks && s->ram_alias[i].size; i++) {
        g_autofree char *name = g_strdup_printf("/memory@%" HWADDR_PRIx,
                                                s->banks[i].base);

        qemu_fdt_add_subnode(fdt, name);
        qemu_fdt_setprop_string(fdt, name, "device_type", "memory");
        qemu_fdt_setprop_sized_cells(fdt, name, "reg", ac, s->banks[i].base,
                                     sc, s->banks[i].size);
    }

    arm_dtb_fixup_dtb(fdt);
}

/*
 * QEMU plays the firmware for a directly booted kernel, so it fixes up the
 * device tree as the firmware of the board would, and as the emulation
 * needs:
 *
 * - The firmware tells the kernel how to start the secondary cores, which
 *   is through the PSCI that QEMU provides.
 * - The emulated timer does not suffer from the erratum A-008585 of the
 *   Layerscape SoCs, whose workaround reads the counter until two reads
 *   agree, which they rarely do under emulation.
 */
static void arm_dtb_fixup_dtb(void *fdt)
{
    int cpus = fdt_path_offset(fdt, "/cpus");
    int node;

    if (cpus >= 0) {
        fdt_for_each_subnode(node, fdt, cpus) {
            if (arm_dtb_is_cpu(fdt, node) &&
                !fdt_getprop(fdt, node, "enable-method", NULL)) {
                fdt_setprop_string(fdt, node, "enable-method", "psci");
            }
        }
    }

    node = -1;
    while ((node = fdt_node_offset_by_compatible(fdt, node,
                                                 "arm,armv8-timer")) >= 0) {
        fdt_delprop(fdt, node, "fsl,erratum-a008585");
    }
}

static void *arm_dtb_get_dtb(const struct arm_boot_info *info, int *size)
{
    ArmDtbMachineState *s = container_of(info, ArmDtbMachineState, binfo);

    *size = s->fdt_size;
    return g_memdup2(s->fdt, s->fdt_size);
}

/*
 * The outputs of the GIC go to the cores rather than to an interrupt
 * controller: the IRQ, FIQ, virtual IRQ and virtual FIQ of each core, in
 * blocks of one line per core.  The maintenance interrupt of each core,
 * which "interrupts" describes, goes back to the GIC as a PPI of the core.
 */
static void arm_dtb_wire_gic(DeviceState *gic, int node,
                             QDevFdtContext *context)
{
    static const int lines[] = { ARM_CPU_IRQ, ARM_CPU_FIQ, ARM_CPU_VIRQ,
                                 ARM_CPU_VFIQ };
    SysBusDevice *sbd = SYS_BUS_DEVICE(gic);
    const fdt32_t *interrupts;
    uint32_t num_cpu = object_property_get_uint(OBJECT(gic), "num-cpu",
                                                &error_abort);
    uint32_t num_irq = object_property_get_uint(OBJECT(gic), "num-irq",
                                                &error_abort);
    int len;
    CPUState *cs;

    interrupts = fdt_getprop(context->fdt, node, "interrupts", &len);

    CPU_FOREACH(cs) {
        int n = cs->cpu_index;

        if (n >= num_cpu) {
            break;
        }
        for (int i = 0; i < ARRAY_SIZE(lines); i++) {
            sysbus_connect_irq(sbd, i * num_cpu + n,
                               qdev_get_gpio_in(DEVICE(cs), lines[i]));
        }
        if (interrupts && len >= 3 * sizeof(fdt32_t) &&
            fdt32_to_cpu(interrupts[0]) == 1) {
            uint32_t ppi = fdt32_to_cpu(interrupts[1]);

            sysbus_connect_irq(sbd, 4 * num_cpu + n,
                               qdev_get_gpio_in(gic, num_irq - GIC_INTERNAL +
                                                n * GIC_INTERNAL +
                                                GIC_NR_SGIS + ppi));
        }
    }
}

/* The timers of the cores, which the "arm,armv8-timer" node wires */
static void arm_dtb_wire_timers(QDevFdtContext *context)
{
    /* Secure EL1, non-secure EL1, virtual and hypervisor timer */
    static const int timers[] = { GTIMER_SEC, GTIMER_PHYS, GTIMER_VIRT,
                                  GTIMER_HYP };
    const void *fdt = context->fdt;
    int node = fdt_node_offset_by_compatible(fdt, -1, "arm,armv8-timer");
    const fdt32_t *interrupts;
    DeviceState *gic;
    int domain, cells, len;

    if (node < 0) {
        return;
    }
    domain = qdev_fdt_get_interrupt_parent(fdt, node);
    gic = qdev_fdt_find_device(context, domain);
    cells = qdev_fdt_get_cells(fdt, domain, "#interrupt-cells");
    if (!gic || !object_dynamic_cast(OBJECT(gic), TYPE_ARM_GIC) ||
        cells != 3) {
        qemu_log_mask(LOG_UNIMP, "timer: interrupt controller not "
                      "modelled\n");
        return;
    }

    interrupts = fdt_getprop(fdt, node, "interrupts", &len);
    len /= sizeof(fdt32_t);
    for (int i = 0; i < ARRAY_SIZE(timers) && (i + 1) * 3 <= len; i++) {
        uint32_t type = fdt32_to_cpu(interrupts[i * 3]);
        uint32_t ppi = fdt32_to_cpu(interrupts[i * 3 + 1]);
        uint32_t num_irq = object_property_get_uint(OBJECT(gic), "num-irq",
                                                    &error_abort);
        CPUState *cs;

        if (type != 1 || ppi >= GIC_INTERNAL - GIC_NR_SGIS) {
            continue;
        }
        /* After the SPIs, the GIC has the PPIs of each core */
        CPU_FOREACH(cs) {
            qdev_connect_gpio_out(DEVICE(cs), timers[i],
                                  qdev_get_gpio_in(gic, num_irq - GIC_INTERNAL +
                                                   cs->cpu_index *
                                                   GIC_INTERNAL +
                                                   GIC_NR_SGIS + ppi));
        }
    }
}

/*
 * The cores come once the devices exist, as the clocking of the SoC sets
 * the rate of their counter, which is fixed when they are created.  Then
 * they get their interrupts.
 */
static void arm_dtb_populated(QDevFdtContext *context, void *opaque)
{
    MachineState *machine = opaque;
    GHashTableIter it;
    gpointer key, value;

    arm_dtb_create_cpus(machine, context->fdt);

    g_hash_table_iter_init(&it, context->device_map);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        if (object_dynamic_cast(value, TYPE_ARM_GIC)) {
            arm_dtb_wire_gic(value, GPOINTER_TO_INT(key), context);
        }
    }
    arm_dtb_wire_timers(context);
}

/*
 * Firmware boot: QEMU plays BL2, which loads BL31 and BL33 and passes BL31
 * a list of the images it loaded, as TF-A defines it, in x0.  The entry of
 * BL31 also carries the DRAM regions in arg3, as NXP's BL31 expects them.
 */

#define TFA_PARAM_EP            0x01
#define TFA_PARAM_BL_PARAMS     0x05
#define TFA_VERSION_2           0x02
#define TFA_EP_SECURE           0x0
#define TFA_EP_NON_SECURE       0x1
#define TFA_BL31_IMAGE_ID       3
#define TFA_BL33_IMAGE_ID       5
#define TFA_NUM_DRAM_REGIONS    3
/* AArch64 EL2h with all exceptions masked */
#define TFA_SPSR_EL2H           0x3c9

typedef struct QEMU_PACKED TfaParamHeader {
    uint8_t type;
    uint8_t version;
    uint16_t size;
    uint32_t attr;
} TfaParamHeader;

typedef struct QEMU_PACKED TfaEntryPointInfo {
    TfaParamHeader h;
    uint64_t pc;
    uint32_t spsr;
    uint32_t pad;
    uint64_t args[8];
} TfaEntryPointInfo;

typedef struct QEMU_PACKED TfaParamsNode {
    uint32_t image_id;
    uint32_t pad;
    uint64_t image_info;
    uint64_t ep_info;
    uint64_t next;
} TfaParamsNode;

typedef struct QEMU_PACKED TfaParams {
    TfaParamHeader h;
    uint64_t head;
} TfaParams;

typedef struct QEMU_PACKED TfaDramRegions {
    uint64_t num_regions;
    uint64_t total_size;
    struct {
        uint64_t addr;
        uint64_t size;
    } region[TFA_NUM_DRAM_REGIONS];
} TfaDramRegions;

typedef struct QEMU_PACKED TfaBl2Handoff {
    TfaParams params;
    TfaParamsNode node[2];
    TfaEntryPointInfo ep[2];
    TfaDramRegions dram;
} TfaBl2Handoff;

/* Where NXP's BL2 loads BL33 (BL33_BASE), relative to the RAM */
#define ARM_DTB_BL33_OFFSET     (32 * MiB)

static uint64_t arm_dtb_load_elf(const char *filename, const char *what)
{
    uint64_t entry;

    if (load_elf(filename, NULL, NULL, NULL, &entry, NULL, NULL, NULL,
                 ELFDATA2LSB, EM_AARCH64, 0, 0) < 0) {
        error_report("Could not load %s ELF image '%s'", what, filename);
        exit(1);
    }
    return entry;
}

/*
 * BL33 is an ELF image or a raw one, such as u-boot.bin, which carries the
 * device tree of U-Boot the ELF image lacks.
 */
static uint64_t arm_dtb_load_bl33(ArmDtbMachineState *s, const char *filename)
{
    hwaddr addr = s->banks[0].base + ARM_DTB_BL33_OFFSET;
    uint64_t entry;

    if (load_elf(filename, NULL, NULL, NULL, &entry, NULL, NULL, NULL,
                 ELFDATA2LSB, EM_AARCH64, 0, 0) >= 0) {
        return entry;
    }
    if (load_image_targphys(filename, addr,
                            s->banks[0].size - ARM_DTB_BL33_OFFSET,
                            NULL) < 0) {
        error_report("Could not load BL33 image '%s'", filename);
        exit(1);
    }
    return addr;
}

static void arm_dtb_set_ep(TfaEntryPointInfo *ep, uint32_t attr, uint64_t pc,
                           uint32_t spsr)
{
    ep->h = (TfaParamHeader) {
        .type = TFA_PARAM_EP,
        .version = TFA_VERSION_2,
        .size = cpu_to_le16(sizeof(*ep)),
        .attr = cpu_to_le32(attr),
    };
    ep->pc = cpu_to_le64(pc);
    ep->spsr = cpu_to_le32(spsr);
}

/* The hand-off goes to the start of the RAM, which BL31 copies at once */
static void arm_dtb_load_firmware(ArmDtbMachineState *s,
                                  MachineState *machine)
{
    g_autofree char *bios = qemu_find_file(QEMU_FILE_TYPE_BIOS,
                                           machine->firmware);
    TfaBl2Handoff h = { };
    hwaddr base = s->banks[0].base;
    uint64_t total = 0;

    if (!machine->kernel_filename) {
        error_report("Booting TF-A BL31 needs the BL33 image (-kernel)");
        exit(1);
    }
    s->bl31_entry = arm_dtb_load_elf(bios ? bios : machine->firmware,
                                     "BL31");
    s->bl_params = base;

    h.params.h = (TfaParamHeader) {
        .type = TFA_PARAM_BL_PARAMS,
        .version = TFA_VERSION_2,
        .size = cpu_to_le16(sizeof(h.params)),
    };
    h.params.head = cpu_to_le64(base + offsetof(TfaBl2Handoff, node[0]));

    h.node[0].image_id = cpu_to_le32(TFA_BL31_IMAGE_ID);
    h.node[0].ep_info = cpu_to_le64(base + offsetof(TfaBl2Handoff, ep[0]));
    h.node[0].next = cpu_to_le64(base + offsetof(TfaBl2Handoff, node[1]));
    arm_dtb_set_ep(&h.ep[0], TFA_EP_SECURE, s->bl31_entry, 0);
    h.ep[0].args[3] = cpu_to_le64(base + offsetof(TfaBl2Handoff, dram));

    h.node[1].image_id = cpu_to_le32(TFA_BL33_IMAGE_ID);
    h.node[1].ep_info = cpu_to_le64(base + offsetof(TfaBl2Handoff, ep[1]));
    arm_dtb_set_ep(&h.ep[1], TFA_EP_NON_SECURE,
                   arm_dtb_load_bl33(s, machine->kernel_filename),
                   TFA_SPSR_EL2H);

    for (unsigned int i = 0; i < s->num_banks && i < TFA_NUM_DRAM_REGIONS &&
                             s->ram_alias[i].size; i++) {
        h.dram.region[i].addr = cpu_to_le64(s->banks[i].base);
        h.dram.region[i].size = cpu_to_le64(s->banks[i].size);
        h.dram.num_regions = cpu_to_le64(i + 1);
        total += s->banks[i].size;
    }
    h.dram.total_size = cpu_to_le64(total);

    rom_add_blob_fixed("bl2-handoff", &h, sizeof(h), base);
}

/* BL31 starts on the boot core with the hand-off in x0 */
static void arm_dtb_reset_boot_core(void *opaque)
{
    ArmDtbMachineState *s = opaque;
    CPUState *cs = first_cpu;

    cpu_reset(cs);
    cpu_set_pc(cs, s->bl31_entry);
    ARM_CPU(cs)->env.xregs[0] = s->bl_params;
}

/* The QorIQ blocks of the Layerscape SoCs act on the Cortex-A cores */
static void arm_dtb_set_timer_freq(Object *obj, uint64_t hz)
{
    ARM_DTB_MACHINE(obj)->timer_freq = hz;
}

/*
 * A released core starts at EL3 where the boot location pointer of the
 * SCFG points to, or at its reset vector without an SCFG.
 */
static void arm_dtb_release_core(Object *obj, CPUState *cs, uint32_t pir)
{
    Object *scfg = object_resolve_type_unambiguous("layerscape-scfg", NULL);
    ARMCPU *cpu = ARM_CPU(cs);
    uint64_t entry;

    entry = scfg ? object_property_get_uint(scfg, "boot-location",
                                            &error_abort)
                 : object_property_get_uint(OBJECT(cs), "rvbar",
                                            &error_abort);
    arm_set_cpu_on(arm_cpu_mp_affinity(cpu), entry, 0, 3, true);
}

/*
 * What device trees don't describe of a SoC, as it is the firmware's: the
 * on-chip RAM, where TF-A keeps the state of the cores, for example, and
 * how the SoC boots from its flash.
 */
typedef struct ArmDtbSoc {
    const char *compatible;
    hwaddr ocram_base;
    uint64_t ocram_size;
    /* Where the pre-boot loader reads its image from, and writes to */
    hwaddr pbl_source;
    QorIQPblLayout pbl;
} ArmDtbSoc;

static const ArmDtbSoc arm_dtb_socs[] = {
    {
        /* Booting from the IFC NOR flash, whose chip select 0 is there */
        .compatible = "fsl,ls1043a",
        .ocram_base = 0x10000000,
        .ocram_size = 128 * KiB,
        .pbl_source = 0x60000000,
        .pbl = {
            .ccsr = 0x01000000,
            .rcwsr = 0xee0100,
            .altcbar = 0x570158,
            .altcbar_shift = 16,
        },
    },
};

static void arm_dtb_find_soc(ArmDtbMachineState *s)
{
    for (int i = 0; i < ARRAY_SIZE(arm_dtb_socs); i++) {
        if (fdt_node_check_compatible(s->fdt, 0,
                                      arm_dtb_socs[i].compatible) == 0) {
            s->soc = &arm_dtb_socs[i];
            return;
        }
    }
}

static void arm_dtb_map_ocram(ArmDtbMachineState *s)
{
    if (s->soc) {
        memory_region_init_ram(&s->ocram, NULL, "ocram", s->soc->ocram_size,
                               &error_fatal);
        memory_region_add_subregion(get_system_memory(), s->soc->ocram_base,
                                    &s->ocram);
    }
}

/*
 * The boot core starts where the pre-boot loader points the SCFG's boot
 * location pointer to.
 */
static void arm_dtb_reset_flash_boot(void *opaque)
{
    ArmDtbMachineState *s = opaque;
    g_autofree uint8_t *pbl = g_malloc(QORIQ_PBL_MAX_SIZE);
    Object *scfg = object_resolve_type_unambiguous("layerscape-scfg", NULL);
    CPUState *cs = first_cpu;

    address_space_read(&address_space_memory, s->soc->pbl_source,
                       MEMTXATTRS_UNSPECIFIED, pbl, QORIQ_PBL_MAX_SIZE);
    qoriq_pbl_run(&address_space_memory, pbl, QORIQ_PBL_MAX_SIZE,
                  &s->soc->pbl);

    cpu_reset(cs);
    cpu_set_pc(cs, object_property_get_uint(scfg, "boot-location",
                                            &error_abort));
}

static void arm_dtb_check_flash_boot(ArmDtbMachineState *s,
                                     MachineState *machine)
{
    uint32_t preamble;

    if (!s->soc || !s->soc->pbl_source ||
        !object_resolve_type_unambiguous("layerscape-scfg", NULL)) {
        error_report("The %s machine boots a kernel (-kernel) or TF-A "
                     "(-bios) on this SoC",
                     MACHINE_GET_CLASS(machine)->name);
        exit(1);
    }
    if (address_space_read(&address_space_memory, s->soc->pbl_source,
                           MEMTXATTRS_UNSPECIFIED, &preamble,
                           sizeof(preamble)) != MEMTX_OK ||
        !qoriq_pbl_present(&preamble, sizeof(preamble))) {
        error_report("The boot flash at 0x%" HWADDR_PRIx " holds no PBL "
                     "image; give it one, or boot a kernel (-kernel) or "
                     "TF-A (-bios)", s->soc->pbl_source);
        exit(1);
    }
    qemu_register_reset(arm_dtb_reset_flash_boot, s);
}

static void arm_dtb_init(MachineState *machine)
{
    ArmDtbMachineState *s = ARM_DTB_MACHINE(machine);
    DeviceState *dev;
    SysBusDevice *root;

    s->fdt = arm_dtb_load_fdt(machine, &s->fdt_size);
    if (!s->fdt) {
        error_report("The %s machine needs a device tree (-dtb)",
                     MACHINE_GET_CLASS(machine)->name);
        exit(1);
    }

    arm_dtb_find_banks(s, s->fdt);
    arm_dtb_map_ram(s, machine);
    arm_dtb_find_soc(s);
    arm_dtb_map_ocram(s);
    if (machine->firmware) {
        arm_dtb_load_firmware(s, machine);
    }

    /*
     * The devices are mapped into the system address space, which a
     * platform bus without room for dynamic devices stands for; it needs
     * at least one interrupt line, which nothing uses.
     */
    dev = qdev_new(TYPE_PLATFORM_BUS_DEVICE);
    root = SYS_BUS_DEVICE(dev);
    qdev_prop_set_uint32(dev, "num_irqs", 1);
    qdev_prop_set_uint32(dev, "mmio_size", 0);
    sysbus_init_mmio(root, get_system_memory());
    sysbus_realize_and_unref(root, &error_fatal);
    machine_fdt_populate(root, s->fdt, arm_dtb_populated, machine);

    if (machine->firmware) {
        qemu_register_reset(arm_dtb_reset_boot_core, s);
        return;
    }
    if (!machine->kernel_filename) {
        arm_dtb_check_flash_boot(s, machine);
        return;
    }

    s->binfo.ram_size = s->banks[0].size;
    s->binfo.loader_start = s->banks[0].base;
    s->binfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    s->binfo.get_dtb = arm_dtb_get_dtb;
    s->binfo.modify_dtb = arm_dtb_modify_dtb;
    arm_load_kernel(ARM_CPU(first_cpu), machine, &s->binfo);
}

/* The boot window of the IFC is where e500 cores start, not Arm ones */
static GlobalProperty arm_dtb_compat[] = {
    { "fsl,ifc", "boot-window", "off" },
};

static void arm_dtb_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    QorIQPlatformClass *qpc = QORIQ_PLATFORM_CLASS(oc);

    mc->desc = "Arm machine populated from a device tree (-dtb)";
    mc->init = arm_dtb_init;
    mc->fixup_smp = arm_dtb_fixup_smp;
    mc->max_cpus = ARM_DTB_MAX_CPUS;
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "ram";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");
    mc->minimum_page_bits = 12;
    compat_props_add(mc->compat_props, arm_dtb_compat,
                     G_N_ELEMENTS(arm_dtb_compat));
    qpc->set_timer_freq = arm_dtb_set_timer_freq;
    qpc->release_core = arm_dtb_release_core;
}

/*
 * The GIC-400, a GICv2 with the virtualization extensions.  Its interrupt
 * specifiers name the type (SPI or PPI), the number and the trigger.
 */

#define GIC400_NUM_IRQ      256
#define GIC_SPEC_SPI        0
#define GIC_SPEC_PPI        1

static void gic400_handle_device_tree_node_pre(DeviceState *dev, int node,
                                               QDevFdtContext *context)
{
    MachineState *machine = MACHINE(qdev_get_machine());

    qdev_prop_set_uint32(dev, "num-cpu", machine->smp.cpus);
    qdev_prop_set_uint32(dev, "num-irq", GIC400_NUM_IRQ);
    qdev_prop_set_uint32(dev, "revision", 2);
    qdev_prop_set_bit(dev, "has-virtualization-extensions", true);
    /* The secure firmware needs the security extensions */
    qdev_prop_set_bit(dev, "has-security-extensions",
                      !arm_dtb_boots_kernel(machine));
}

/* The PPIs of the first core follow the SPIs */
static int gic400_get_interrupt_input(DeviceState *dev, const uint32_t *spec,
                                      int cells)
{
    uint32_t num_irq = object_property_get_uint(OBJECT(dev), "num-irq",
                                                &error_abort);

    if (cells != 3) {
        return -1;
    }
    switch (spec[0]) {
    case GIC_SPEC_SPI:
        return spec[1] < num_irq - GIC_INTERNAL ? spec[1] : -1;
    case GIC_SPEC_PPI:
        return spec[1] < GIC_INTERNAL - GIC_NR_SGIS ?
               num_irq - GIC_INTERNAL + GIC_NR_SGIS + spec[1] : -1;
    default:
        return -1;
    }
}

/*
 * The outputs of the GIC go to the cores, which the machine wires once it
 * created them (see arm_dtb_wire_gic()), rather than to the interrupt
 * controller its "interrupts" names.
 */
static bool gic400_wire_interrupts(DeviceState *dev, int node,
                                   QDevFdtContext *context)
{
    return true;
}

static void gic400_class_init(ObjectClass *oc, const void *data)
{
    DeviceDeviceTreeIfClass *dt = DEVICE_DT_IF_CLASS(oc);

    dt->handle_device_tree_node_pre = gic400_handle_device_tree_node_pre;
    dt->get_interrupt_input = gic400_get_interrupt_input;
    dt->wire_interrupts = gic400_wire_interrupts;
}

static const TypeInfo arm_dtb_types[] = {
    {
        .name          = TYPE_ARM_DTB_MACHINE,
        .parent        = TYPE_MACHINE,
        .instance_size = sizeof(ArmDtbMachineState),
        .class_init    = arm_dtb_machine_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { TYPE_QORIQ_PLATFORM },
            { }
        },
    },
    {
        .name          = "arm,gic-400",
        .parent        = TYPE_ARM_GIC,
        .class_init    = gic400_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { TYPE_DEVICE_DT_IF },
            { }
        },
    },
};

DEFINE_TYPES(arm_dtb_types)
