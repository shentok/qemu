/*
 * Arm machine populated from a device tree
 *
 * The machine creates the cores, the RAM and the devices that the device
 * tree given with -dtb describes, so that a tree written for a real board
 * makes QEMU emulate that board as far as QEMU models its devices.  The
 * kernel given with -kernel then boots on it with the same tree, as QEMU
 * provides PSCI for it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <libfdt.h>
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/arm/boot.h"
#include "hw/core/boards.h"
#include "hw/core/platform-bus.h"
#include "hw/core/qdev-dt-interface.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/intc/arm_gic.h"
#include "hw/misc/qoriq.h"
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
    struct arm_boot_info binfo;
    /* The rate of the counter of the cores, 0 for the default */
    uint64_t timer_freq;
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
        /*
         * QEMU plays the secure firmware for a directly booted kernel,
         * which it enters at EL2.
         */
        if (object_property_find(cpu, "has_el3")) {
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

    s->binfo.ram_size = s->banks[0].size;
    s->binfo.loader_start = s->banks[0].base;
    s->binfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    s->binfo.get_dtb = arm_dtb_get_dtb;
    s->binfo.modify_dtb = arm_dtb_modify_dtb;
    arm_load_kernel(ARM_CPU(first_cpu), machine, &s->binfo);
}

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
