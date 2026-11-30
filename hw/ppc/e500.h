#ifndef PPCE500_H
#define PPCE500_H

#include "hw/core/boards.h"
#include "hw/core/platform-bus.h"
#include "qom/object.h"

#define PLATFORM_CLK_FREQ_HZ (400 * 1000 * 1000)

/* Let the cores' time base and decrementer tick at freq */
void ppce500_set_tb_freq(uint32_t freq);

struct boot_info {
    uint32_t dt_base;
    uint32_t dt_size;
    uint32_t entry;
};

struct PPCE500MachineState {
    MachineState parent_obj;

    /* points to instance of TYPE_PLATFORM_BUS_DEVICE if
     * board supports dynamic sysbus devices
     */
    PlatformBusDevice *pbus_dev;
    struct boot_info boot_info;
};

struct PPCE500MachineClass {
    MachineClass parent_class;

    /* required -- must at least add toplevel board compatible */
    void (*fixup_devtree)(void *fdt);

    int pci_first_slot;
    int pci_nr_slots;

    uint32_t mpic_version;
    /*
     * Whether a supplied device tree describes the whole machine, so that
     * the devices are created from it instead of the built-in ones
     */
    bool populate_from_dtb;
    bool has_mpc8xxx_gpio;
    bool has_esdhc;
    hwaddr platform_bus_base;
    hwaddr platform_bus_size;
    int platform_bus_first_irq;
    int platform_bus_num_irqs;
    hwaddr ccsrbar_base;
    hwaddr pci_pio_base;
    hwaddr pci_mmio_base;
    hwaddr pci_mmio_bus_base;
    hwaddr spin_base;
    uint32_t clock_freq;
    uint32_t bus_freq;
    uint32_t tb_freq;
};

void ppce500_init(MachineState *machine);

/* Start a held secondary core at the reset vector, with PIR pir */
void ppce500_release_cpu(CPUState *cs, uint32_t pir);

/* Latch word @word of the reset configuration word, as the PBL does */
void ppce500_guts_load_rcw(unsigned int word, uint32_t value);

#define TYPE_PPCE500_MACHINE      "ppce500-base-machine"
OBJECT_DECLARE_TYPE(PPCE500MachineState, PPCE500MachineClass, PPCE500_MACHINE)

#endif
