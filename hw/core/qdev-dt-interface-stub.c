#include "qemu/osdep.h"
#include "hw/core/qdev-dt-interface.h"

void qdev_handle_device_tree_node_pre(DeviceState *dev, int node,
                                      QDevFdtContext *context)
{
    g_assert_not_reached();
}

void qdev_handle_device_tree_node_post(DeviceState *dev, int node,
                                       QDevFdtContext *context)
{
    g_assert_not_reached();
}

void qdev_fdt_name_device(DeviceState *dev, const void *fdt, int node)
{
    g_assert_not_reached();
}

/* Bus integrations register themselves whether or not FDT is available */
void qdev_fdt_register_bus_ops(const QDevFdtBusOps *ops)
{
}

void machine_fdt_populate(SysBusDevice *sbd, const void *fdt,
                          MachineFdtPopulateHook hook, void *opaque)
{
    g_assert_not_reached();
}

DeviceState *qdev_fdt_find_device(QDevFdtContext *context, int node)
{
    g_assert_not_reached();
}

int qdev_fdt_get_cells(const void *fdt, int node, const char *name)
{
    g_assert_not_reached();
}

int qdev_fdt_get_phandle_node(const void *fdt, int node, const char *name,
                              int index)
{
    g_assert_not_reached();
}

int qdev_fdt_get_interrupt_parent(const void *fdt, int node)
{
    g_assert_not_reached();
}

int qdev_fdt_get_num_regs(const void *fdt, int node)
{
    g_assert_not_reached();
}

uint64_t qdev_fdt_get_reg_addr(const void *fdt, int node, int i)
{
    g_assert_not_reached();
}

uint64_t qemu_fdt_get_reg_size(const void *fdt, int node, int i)
{
    g_assert_not_reached();
}

int qemu_fdt_get_num_ranges(const void *fdt, int node)
{
    g_assert_not_reached();
}

uint64_t qemu_fdt_get_range_size(const void *fdt, int node, int i)
{
    g_assert_not_reached();
}

int qdev_fdt_get_interrupt_input(DeviceState *pic, const uint32_t *spec,
                                 int cells)
{
    g_assert_not_reached();
}

static const TypeInfo types[] = {
    {
        .name       = TYPE_DEVICE_DT_IF,
        .parent     = TYPE_INTERFACE,
        .class_size = sizeof(DeviceDeviceTreeIfClass),
    },
};

DEFINE_TYPES(types)
