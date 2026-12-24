#ifndef QDEV_DT_INTERFACE_H
#define QDEV_DT_INTERFACE_H

#include "qom/object.h"
#include "hw/core/qdev.h"
#include "hw/core/sysbus.h"

#define TYPE_DEVICE_DT_IF "device-dt-interface"
typedef struct DeviceDeviceTreeIfClass DeviceDeviceTreeIfClass;
DECLARE_CLASS_CHECKERS(DeviceDeviceTreeIfClass, DEVICE_DT_IF, TYPE_DEVICE_DT_IF)
#define DEVICE_DT_IF(obj) \
     INTERFACE_CHECK(DeviceDeviceTreeIf, (obj), TYPE_DEVICE_DT_IF)

/**
 * QDevFdtContext:
 * @fdt: the device tree the devices are created from
 * @device_map: the device created for each node, keyed by node offset
 * @root: the device whose first region is the address space of the root
 */
struct QDevFdtContext {
    const void *fdt;
    GHashTable *device_map;
    SysBusDevice *root;
};
typedef struct QDevFdtContext QDevFdtContext;

typedef void (*DeviceHandleDeviceTreeNode)(DeviceState *dev, int node,
                                           QDevFdtContext *context);
typedef bool (*DeviceWireDeviceTreeInterrupts)(DeviceState *dev, int node,
                                               QDevFdtContext *context);
typedef int (*DeviceGetDeviceTreeInterruptInput)(DeviceState *dev,
                                                 const uint32_t *spec,
                                                 int cells);

/**
 * DeviceDeviceTreeIfClass:
 * @handle_device_tree_node_pre: called after a device was created from
 * its node, before it is realized.  Sets up what depends on the node,
 * e.g. properties or the regions the node maps.
 * @handle_device_tree_node_post: called once the device is realized and
 * mapped, and the devices of the child nodes exist.
 * @wire_interrupts: called once all devices of the tree exist, for devices
 * whose interrupts the "interrupts" property does not describe, e.g. PCI
 * hosts with an "interrupt-map".  Returns whether it wired them, which
 * skips the generic wiring.
 * @get_interrupt_input: for interrupt controllers whose interrupt specifiers
 * are more than the number of an input, e.g. the Arm GIC.  Returns the GPIO
 * input that the specifier @spec of @cells cells denotes, or a negative
 * value.  Without it, the first cell of a specifier numbers the input.
 *
 * Optional interface for devices that need more than the generic handling
 * of a device tree node.
 */
struct DeviceDeviceTreeIfClass {
    InterfaceClass parent_class;

    DeviceHandleDeviceTreeNode handle_device_tree_node_pre;
    DeviceHandleDeviceTreeNode handle_device_tree_node_post;
    DeviceWireDeviceTreeInterrupts wire_interrupts;
    DeviceGetDeviceTreeInterruptInput get_interrupt_input;
};

void qdev_handle_device_tree_node_pre(DeviceState *dev, int node,
                                      QDevFdtContext *context);
void qdev_handle_device_tree_node_post(DeviceState *dev, int node,
                                       QDevFdtContext *context);

/**
 * qdev_fdt_name_device: Name a device after its device tree node.
 * @dev: device that was created from @node
 * @fdt: the whole device tree blob
 * @node: node of the device in the device tree blob
 *
 * Gives @dev an id and a QOM path derived from the node name, and
 * remembers the node path, so that properties can be set for the device
 * from the command line with "-object id=<name>,...".  A name that is
 * already taken is not used; the device then stays anonymous.
 */
void qdev_fdt_name_device(DeviceState *dev, const void *fdt, int node);

/**
 * QDevFdtBusOps:
 * @bus_type: the type of bus whose children the device tree describes
 * @device_type: the type the devices on the bus derive from
 * @place: called before a device is realized on the bus, to set its
 * address on the bus from its node
 * @plug: called after a device was realized on the bus, e.g. to connect
 * its chip select
 *
 * How the children of a node go onto a bus other than the memory mapped
 * one, registered by the integration of the bus with
 * qdev_fdt_register_bus_ops().
 */
typedef struct QDevFdtBusOps {
    const char *bus_type;
    const char *device_type;
    void (*place)(DeviceState *dev, BusState *bus, int node,
                  QDevFdtContext *context);
    void (*plug)(DeviceState *dev, BusState *bus, int node,
                 QDevFdtContext *context);
} QDevFdtBusOps;

void qdev_fdt_register_bus_ops(const QDevFdtBusOps *ops);

/**
 * MachineFdtPopulateHook:
 * @context: device tree context, with the populated devices in @device_map
 * @opaque: the pointer passed to machine_fdt_populate()
 *
 * Called after all devices of a device tree have been created, to let the
 * machine add devices that the tree does not describe.
 */
typedef void (*MachineFdtPopulateHook)(QDevFdtContext *context, void *opaque);

/**
 * machine_fdt_populate: Create the devices a device tree describes.
 * @sbd: the device whose first region is the address space of the root
 * @fdt: the device tree
 * @hook: optional, called once all devices exist and are wired
 * @opaque: passed to @hook
 */
void machine_fdt_populate(SysBusDevice *sbd, const void *fdt,
                          MachineFdtPopulateHook hook, void *opaque);

/**
 * qdev_fdt_find_device: The device created for a node, or %NULL.
 */
DeviceState *qdev_fdt_find_device(QDevFdtContext *context, int node);

/**
 * qdev_fdt_get_interrupt_input: The GPIO input of the interrupt controller
 * @pic that the interrupt specifier @spec of @cells cells denotes, or a
 * negative value.
 */
int qdev_fdt_get_interrupt_input(DeviceState *pic, const uint32_t *spec,
                                 int cells);

/**
 * qdev_fdt_get_cells: The value of a "#...-cells" property of @node, or 0.
 */
int qdev_fdt_get_cells(const void *fdt, int node, const char *name);

/**
 * qdev_fdt_get_phandle_node: The node the cell @index of property @name
 * refers to as a phandle, or a negative value.
 */
int qdev_fdt_get_phandle_node(const void *fdt, int node, const char *name,
                              int index);

/**
 * qdev_fdt_get_interrupt_parent: The interrupt controller node of @node,
 * from the "interrupt-parent" of @node or of its closest ancestor that has
 * one, or a negative value.
 */
int qdev_fdt_get_interrupt_parent(const void *fdt, int node);

int qdev_fdt_get_num_regs(const void *fdt, int node);

uint64_t qdev_fdt_get_reg_addr(const void *fdt, int node, int i);

uint64_t qemu_fdt_get_reg_size(const void *fdt, int node, int i);

int qemu_fdt_get_num_ranges(const void *fdt, int node);

uint64_t qemu_fdt_get_range_size(const void *fdt, int node, int i);

#endif
