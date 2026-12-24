/*
 * Device creation from a flattened device tree
 *
 * The walker creates a device for every node whose "compatible" names a
 * device type, places it on the bus its parent provides (memory mapped
 * through "reg" and "ranges", or on a bus such as I2C or SPI whose
 * placement the bus integration registers), walks the children of the
 * node, and finally wires the interrupts and GPIO lines between the
 * devices.  Devices refine this through the DeviceDeviceTreeIf hooks.
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-dt-interface.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "qapi/error.h"
#include "qemu/id.h"
#include "qemu/log.h"
#include "qemu/module.h"

#include <libfdt.h>

/* Property access */

int qdev_fdt_get_cells(const void *fdt, int node, const char *name)
{
    const fdt32_t *prop;
    int len;

    if (node < 0) {
        return 0;
    }

    prop = fdt_getprop(fdt, node, name, &len);
    if (!prop || len != sizeof(fdt32_t)) {
        return 0;
    }

    return fdt32_to_cpu(*prop);
}

int qdev_fdt_get_phandle_node(const void *fdt, int node, const char *name,
                              int index)
{
    const fdt32_t *prop;
    int len;

    prop = fdt_getprop(fdt, node, name, &len);
    if (!prop || len < (index + 1) * (int)sizeof(fdt32_t)) {
        return -1;
    }

    return fdt_node_offset_by_phandle(fdt, fdt32_to_cpu(prop[index]));
}

int qdev_fdt_get_interrupt_parent(const void *fdt, int node)
{
    int parent = node;

    while (parent >= 0 && !fdt_getprop(fdt, parent, "interrupt-parent",
                                       NULL)) {
        parent = parent ? fdt_parent_offset(fdt, parent) : -1;
    }

    if (parent < 0) {
        return -1;
    }

    return qdev_fdt_get_phandle_node(fdt, parent, "interrupt-parent", 0);
}

DeviceState *qdev_fdt_find_device(QDevFdtContext *context, int node)
{
    if (node < 0) {
        return NULL;
    }

    return g_hash_table_lookup(context->device_map, GINT_TO_POINTER(node));
}

/* Hooks */

void qdev_fdt_name_device(DeviceState *dev, const void *fdt, int node)
{
    char path[512];
    const char *node_name;
    char *id;

    node_name = fdt_get_name(fdt, node, NULL);
    if (node_name) {
        id = qdev_cmdline_props_sanitize(node_name);
        if (id_wellformed(id) &&
            object_property_try_add_child(machine_get_container("peripheral"),
                                          id, OBJECT(dev), NULL)) {
            dev->id = id;
        } else {
            g_free(id);
        }
    }

    if (fdt_get_path(fdt, node, path, sizeof(path)) == 0) {
        qdev_cmdline_props_register(dev, path);
    }
}

static DeviceDeviceTreeIfClass *qdev_fdt_get_class(DeviceState *dev)
{
    if (!object_dynamic_cast(OBJECT(dev), TYPE_DEVICE_DT_IF)) {
        return NULL;
    }

    return DEVICE_DT_IF_GET_CLASS(dev);
}

void qdev_handle_device_tree_node_pre(DeviceState *dev, int node,
                                      QDevFdtContext *context)
{
    DeviceDeviceTreeIfClass *dt = qdev_fdt_get_class(dev);

    if (dt && dt->handle_device_tree_node_pre) {
        dt->handle_device_tree_node_pre(dev, node, context);
    }
}

void qdev_handle_device_tree_node_post(DeviceState *dev, int node,
                                       QDevFdtContext *context)
{
    DeviceDeviceTreeIfClass *dt = qdev_fdt_get_class(dev);

    if (dt && dt->handle_device_tree_node_post) {
        dt->handle_device_tree_node_post(dev, node, context);
    }
}

/* Bus integrations */

static GSList *qdev_fdt_bus_ops;

void qdev_fdt_register_bus_ops(const QDevFdtBusOps *ops)
{
    qdev_fdt_bus_ops = g_slist_prepend(qdev_fdt_bus_ops, (gpointer)ops);
}

static const QDevFdtBusOps *qdev_fdt_find_bus_ops(BusState *bus)
{
    for (GSList *l = qdev_fdt_bus_ops; l; l = l->next) {
        const QDevFdtBusOps *ops = l->data;

        if (object_dynamic_cast(OBJECT(bus), ops->bus_type)) {
            return ops;
        }
    }

    return NULL;
}

/* Device creation */

/*
 * Create the device for @node: the first "compatible" string, from the
 * most to the least specific, that names a device type which can sit on
 * the bus of the parent.
 */
static DeviceState *qdev_fdt_create(QDevFdtContext *context, int node,
                                    const char *base_type)
{
    const void *fdt = context->fdt;
    int count = fdt_stringlist_count(fdt, node, "compatible");
    DeviceState *dev;

    if (count <= 0) {
        return NULL;
    }

    for (int i = 0; i < count; i++) {
        const char *name = fdt_stringlist_get(fdt, node, "compatible", i,
                                              NULL);
        ObjectClass *oc = name ? module_object_class_by_name(name) : NULL;

        if (oc && !object_class_is_abstract(oc) &&
            object_class_dynamic_cast(oc, base_type)) {
            dev = qdev_new(name);
            qdev_fdt_name_device(dev, fdt, node);
            qdev_handle_device_tree_node_pre(dev, node, context);
            return dev;
        }
    }

    qemu_log_mask(LOG_UNIMP, "Unimplemented device type %s\n",
                  fdt_stringlist_get(fdt, node, "compatible", 0, NULL));
    return NULL;
}

static void qdev_fdt_populate_children(DeviceState *dev, int node,
                                       QDevFdtContext *context);

/* Walk the children of a device, then let it see that they exist */
static void qdev_fdt_finish(DeviceState *dev, int node,
                            QDevFdtContext *context)
{
    qdev_fdt_populate_children(dev, node, context);
    qdev_handle_device_tree_node_post(dev, node, context);
}

/* Children on a bus such as I2C or SPI */
static void qdev_fdt_populate_bus(BusState *bus, const QDevFdtBusOps *ops,
                                  int parent, QDevFdtContext *context)
{
    int child;

    fdt_for_each_subnode(child, context->fdt, parent) {
        DeviceState *dev = qdev_fdt_create(context, child, ops->device_type);

        if (!dev) {
            continue;
        }

        if (ops->place) {
            ops->place(dev, bus, child, context);
        }
        qdev_realize_and_unref(dev, bus, &error_fatal);
        if (ops->plug) {
            ops->plug(dev, bus, child, context);
        }

        g_hash_table_insert(context->device_map, GINT_TO_POINTER(child), dev);
        qdev_fdt_finish(dev, child, context);
    }
}

/* Memory mapped children */

static hwaddr sysbus_fdt_get_range_parent_addr(const void *fdt, int node,
                                               int i)
{
    int parent = fdt_parent_offset(fdt, node);
    int address_cells_child = 4 * fdt_address_cells(fdt, node);
    int size_cells_child = 4 * fdt_size_cells(fdt, node);
    int address_cells_parent = 4 * fdt_address_cells(fdt, parent);
    int entry_size = address_cells_parent + address_cells_child + size_cells_child;
    const struct fdt_property *ranges = fdt_get_property(fdt, node, "ranges", NULL);

    if (!ranges) {
        return 0;
    }

    assert(be32_to_cpu(ranges->len) % entry_size == 0);
    assert(entry_size * i < be32_to_cpu(ranges->len));

    switch (address_cells_parent) {
    case 4:
        return ldl_be_p(&ranges->data[entry_size * i + address_cells_child]);

    case 8:
        return ldq_be_p(&ranges->data[entry_size * i + address_cells_child]);
    }

    return 0;
}

/*
 * Busses with several "ranges" entries (e.g. the chip selects of a flash
 * controller) map each entry to a region of their own, and their children
 * address a range by the leading cells of "reg".  Find the range covering
 * the child address and make the address relative to its region.  Busses
 * with a single range keep mapping their children into their first region.
 */
static MemoryRegion *sysbus_fdt_translate_reg(SysBusDevice *sbd,
                                              const void *fdt, int parent,
                                              uint64_t *addr)
{
    int num_ranges = qemu_fdt_get_num_ranges(fdt, parent);
    int address_cells = fdt_address_cells(fdt, parent);
    int address_cells_grandparent =
        fdt_address_cells(fdt, fdt_parent_offset(fdt, parent));
    int entry_size = 4 * (address_cells + address_cells_grandparent +
                          fdt_size_cells(fdt, parent));
    const struct fdt_property *ranges;

    if (num_ranges < 2 || address_cells < 1 || address_cells > 2) {
        return NULL;
    }

    ranges = fdt_get_property(fdt, parent, "ranges", NULL);

    for (int i = 0; i < num_ranges && i < QDEV_MAX_MMIO; i++) {
        const void *entry = &ranges->data[entry_size * i];
        uint64_t base = address_cells == 2 ? ldq_be_p(entry) : ldl_be_p(entry);
        uint64_t size = qemu_fdt_get_range_size(fdt, parent, i);
        MemoryRegion *mr = sysbus_mmio_get_region(sbd, i);

        if (mr && *addr >= base && *addr - base < size) {
            *addr -= base;
            return mr;
        }
    }

    return NULL;
}

/* A device's regions: one per "ranges" entry first, then one per "reg" */
static MemoryRegion *sysbus_fdt_get_region(SysBusDevice *sbd, const void *fdt,
                                           int node, int i)
{
    int num_ranges = qemu_fdt_get_num_ranges(fdt, node);

    return sysbus_mmio_get_region(sbd, MAX(num_ranges, 0) + i);
}

/* Map the windows a device opens to its children through "ranges" */
static void sysbus_fdt_map_ranges(SysBusDevice *parent, SysBusDevice *s,
                                  const void *fdt, int node)
{
    int num_ranges = qemu_fdt_get_num_ranges(fdt, node);

    for (int i = 0; i < num_ranges; i++) {
        MemoryRegion *child_mr = sysbus_mmio_get_region(s, i);
        uint64_t size;

        if (!child_mr) {
            continue;
        }

        size = qemu_fdt_get_range_size(fdt, node, i);
        assert(size);
        memory_region_set_size(child_mr, size);
        memory_region_add_subregion(sysbus_mmio_get_region(parent, 0),
                                    sysbus_fdt_get_range_parent_addr(fdt,
                                                                     node, i),
                                    child_mr);
    }
}

/* Map the register windows of a device through "reg" */
static void sysbus_fdt_map_regs(SysBusDevice *parent, SysBusDevice *s,
                                const void *fdt, int parent_node, int node)
{
    int num_regs = qdev_fdt_get_num_regs(fdt, node);

    for (int i = 0; i < num_regs; i++) {
        uint64_t addr = qdev_fdt_get_reg_addr(fdt, node, i);
        uint64_t size = qemu_fdt_get_reg_size(fdt, node, i);
        MemoryRegion *mr = sysbus_fdt_translate_reg(parent, fdt, parent_node,
                                                    &addr);
        MemoryRegion *child_mr = sysbus_fdt_get_region(s, fdt, node, i);
        MemoryRegionSection section;

        /*
         * A bus node may describe its own register block with "reg" in
         * addition to "ranges" (e.g. the QorIQ CCSR), which the device
         * modelling the bus need not provide a region for.
         */
        if (!child_mr) {
            continue;
        }

        if (!mr) {
            mr = sysbus_mmio_get_region(parent, 0);
        }

        /*
         * Map the registers into a region that already covers all of them,
         * e.g. that of the bus window they are in.  A region that merely
         * overlaps them, such as a smaller device that empty bus windows
         * leave visible, must not take them in.
         */
        section = memory_region_find(mr, addr, size);
        memory_region_set_size(child_mr, size);

        if (section.mr && int128_eq(section.size, int128_make64(size))) {
            memory_region_add_subregion(section.mr,
                                        section.offset_within_region,
                                        child_mr);
        } else {
            memory_region_add_subregion(mr, addr, child_mr);
        }
        if (section.mr) {
            memory_region_unref(section.mr);
        }
    }
}

typedef struct QDevFdtChild {
    int node;
    SysBusDevice *dev;
} QDevFdtChild;

/*
 * Memory mapped children are created in two passes, so that the windows
 * all of them open through "ranges" exist before any register window is
 * mapped into them.
 */
static void qdev_fdt_populate_sysbus(SysBusDevice *sbd, int parent,
                                     QDevFdtContext *context)
{
    const void *fdt = context->fdt;
    g_autoptr(GArray) children = g_array_new(false, false,
                                             sizeof(QDevFdtChild));
    int child;

    fdt_for_each_subnode(child, fdt, parent) {
        DeviceState *dev = qdev_fdt_create(context, child,
                                           TYPE_SYS_BUS_DEVICE);
        QDevFdtChild entry;

        if (!dev) {
            continue;
        }

        entry = (QDevFdtChild) { child, SYS_BUS_DEVICE(dev) };
        sysbus_realize_and_unref(entry.dev, &error_fatal);
        sysbus_fdt_map_ranges(sbd, entry.dev, fdt, child);
        g_hash_table_insert(context->device_map, GINT_TO_POINTER(child), dev);
        g_array_append_val(children, entry);
    }

    for (guint i = 0; i < children->len; i++) {
        QDevFdtChild *entry = &g_array_index(children, QDevFdtChild, i);

        sysbus_fdt_map_regs(sbd, entry->dev, fdt, parent, entry->node);
        qdev_fdt_finish(DEVICE(entry->dev), entry->node, context);
    }
}

/*
 * The children of a node sit on the bus the device of the node provides:
 * an I2C or SPI bus for instance, or the memory windows it opens through
 * "ranges" (e.g. the CCSR or a local bus controller).  Devices providing
 * a bus the device tree does not populate, such as PCI, get no children.
 */
static void qdev_fdt_populate_children(DeviceState *dev, int node,
                                       QDevFdtContext *context)
{
    BusState *bus;

    QLIST_FOREACH(bus, &dev->child_bus, sibling) {
        const QDevFdtBusOps *ops = qdev_fdt_find_bus_ops(bus);

        if (ops) {
            qdev_fdt_populate_bus(bus, ops, node, context);
            return;
        }
    }

    if (QLIST_EMPTY(&dev->child_bus) &&
        object_dynamic_cast(OBJECT(dev), TYPE_SYS_BUS_DEVICE) &&
        fdt_getprop(context->fdt, node, "ranges", NULL)) {
        qdev_fdt_populate_sysbus(SYS_BUS_DEVICE(dev), node, context);
    }
}

/* Interrupts */

/*
 * Some bindings describe the interrupt lines in a child node instead of the
 * device node itself (e.g. eTSEC uses a "queue-group" child).  Fall back to
 * the first such child so the generic DT walker can still wire the IRQs.
 */
static int qdev_fdt_get_irq_node(const void *fdt, int node)
{
    int child;

    if (fdt_get_property(fdt, node, "interrupts", NULL)) {
        return node;
    }

    for (child = fdt_first_subnode(fdt, node); child >= 0;
         child = fdt_next_subnode(fdt, child)) {
        const char *name = fdt_get_name(fdt, child, NULL);

        if (name && g_str_has_prefix(name, "queue-group@") &&
            fdt_get_property(fdt, child, "interrupts", NULL)) {
            return child;
        }
    }

    return -1;
}

static NamedGPIOList *qdev_fdt_gpio_list(DeviceState *dev, const char *name)
{
    NamedGPIOList *ngl;

    QLIST_FOREACH(ngl, &dev->gpios, node) {
        if (g_strcmp0(name, ngl->name) == 0) {
            return ngl;
        }
    }

    return NULL;
}

static bool qdev_fdt_has_gpio_in(DeviceState *dev, const char *name, int n)
{
    NamedGPIOList *ngl = qdev_fdt_gpio_list(dev, name);

    return ngl && n >= 0 && n < ngl->num_in;
}

static bool qdev_fdt_has_gpio_out(DeviceState *dev, const char *name, int n)
{
    NamedGPIOList *ngl = qdev_fdt_gpio_list(dev, name);

    return ngl && n >= 0 && n < ngl->num_out;
}

/* Connect interrupt output @n of @dev, a sysbus IRQ or a GPIO output */
static void qdev_fdt_connect_irq(DeviceState *dev, int n, qemu_irq irq)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_SYS_BUS_DEVICE)) {
        if (sysbus_has_irq(SYS_BUS_DEVICE(dev), n)) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), n, irq);
        }
    } else if (qdev_fdt_has_gpio_out(dev, NULL, n)) {
        qdev_connect_gpio_out(dev, n, irq);
    }
}

int qdev_fdt_get_interrupt_input(DeviceState *pic, const uint32_t *spec,
                                 int cells)
{
    DeviceDeviceTreeIfClass *dt = qdev_fdt_get_class(pic);

    if (dt && dt->get_interrupt_input) {
        return dt->get_interrupt_input(pic, spec, cells);
    }
    return cells >= 1 && spec[0] <= INT_MAX ? spec[0] : -1;
}

static void qdev_fdt_wire_device_interrupts(DeviceState *dev, int node,
                                            QDevFdtContext *context)
{
    const void *fdt = context->fdt;
    DeviceDeviceTreeIfClass *dt = qdev_fdt_get_class(dev);
    const fdt32_t *interrupts;
    g_autofree uint32_t *spec = NULL;
    DeviceState *pic;
    int irq_node, domain, cells, len;

    if (dt && dt->wire_interrupts && dt->wire_interrupts(dev, node, context)) {
        return;
    }

    irq_node = qdev_fdt_get_irq_node(fdt, node);
    if (irq_node < 0) {
        return;
    }

    interrupts = fdt_getprop(fdt, irq_node, "interrupts", &len);
    domain = qdev_fdt_get_interrupt_parent(fdt, irq_node);
    cells = qdev_fdt_get_cells(fdt, domain, "#interrupt-cells");
    pic = qdev_fdt_find_device(context, domain);
    if (!pic || cells < 1) {
        qemu_log_mask(LOG_UNIMP, "%s: interrupt controller not modelled\n",
                      fdt_get_name(fdt, node, NULL));
        return;
    }

    spec = g_new(uint32_t, cells);
    len /= sizeof(fdt32_t);
    for (int i = 0; i + cells <= len; i += cells) {
        int n;

        for (int j = 0; j < cells; j++) {
            spec[j] = fdt32_to_cpu(interrupts[i + j]);
        }
        n = qdev_fdt_get_interrupt_input(pic, spec, cells);
        if (!qdev_fdt_has_gpio_in(pic, NULL, n)) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: no interrupt %" PRIu32 "\n",
                          fdt_get_name(fdt, node, NULL), spec[0]);
            continue;
        }
        qdev_fdt_connect_irq(dev, i / cells, qdev_get_gpio_in(pic, n));
    }
}

/* GPIO lines */

/*
 * Connect the lines of a "gpios" or "<name>-gpios" property.  Entry @i
 * names a pin of a GPIO controller, which drives input @i of the consumer
 * (named <name>, or unnamed for "gpios").  If the consumer also drives the
 * line, i.e. has output @i named <name>-out (or unnamed for "gpios"), that
 * output drives the pin of the controller as an input, which models lines
 * both sides drive such as the data line of a bit-banged I2C bus.
 */
static void qdev_fdt_wire_gpio_property(DeviceState *dev, int node,
                                        const char *prop, const char *name,
                                        QDevFdtContext *context)
{
    const void *fdt = context->fdt;
    g_autofree char *out_name = name ? g_strdup_printf("%s-out", name) : NULL;
    const fdt32_t *cells;
    int len;

    cells = fdt_getprop(fdt, node, prop, &len);
    len /= sizeof(fdt32_t);

    for (int ofs = 0, i = 0; ofs < len; i++) {
        int domain = fdt_node_offset_by_phandle(fdt, fdt32_to_cpu(cells[ofs]));
        int gpio_cells = qdev_fdt_get_cells(fdt, domain, "#gpio-cells");
        DeviceState *gpio = qdev_fdt_find_device(context, domain);
        uint32_t pin;

        if (domain < 0 || gpio_cells < 1 || ofs + 1 + gpio_cells > len) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: invalid %s\n",
                          fdt_get_name(fdt, node, NULL), prop);
            return;
        }
        pin = fdt32_to_cpu(cells[ofs + 1]);
        ofs += 1 + gpio_cells;

        if (!gpio) {
            qemu_log_mask(LOG_UNIMP, "%s: GPIO controller not modelled\n",
                          fdt_get_name(fdt, node, NULL));
            continue;
        }

        if (qdev_fdt_has_gpio_out(gpio, NULL, pin) &&
            qdev_fdt_has_gpio_in(dev, name, i)) {
            qdev_connect_gpio_out(gpio, pin,
                                  qdev_get_gpio_in_named(dev, name, i));
        }
        if (qdev_fdt_has_gpio_in(gpio, NULL, pin) &&
            qdev_fdt_has_gpio_out(dev, out_name, i)) {
            qdev_connect_gpio_out_named(dev, out_name, i,
                                        qdev_get_gpio_in(gpio, pin));
        }
    }
}

static void qdev_fdt_wire_device_gpios(DeviceState *dev, int node,
                                       QDevFdtContext *context)
{
    const void *fdt = context->fdt;
    int prop;

    fdt_for_each_property_offset(prop, fdt, node) {
        const char *pname;
        g_autofree char *name = NULL;

        fdt_getprop_by_offset(fdt, prop, &pname, NULL);
        if (!pname) {
            continue;
        }
        if (g_str_has_suffix(pname, "-gpios")) {
            name = g_strndup(pname, strlen(pname) - strlen("-gpios"));
        } else if (strcmp(pname, "gpios") != 0) {
            continue;
        }

        qdev_fdt_wire_gpio_property(dev, node, pname, name, context);
    }
}

static void qdev_fdt_wire(QDevFdtContext *context)
{
    gpointer key, value;
    GHashTableIter it;

    g_hash_table_iter_init(&it, context->device_map);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        qdev_fdt_wire_device_interrupts(value, GPOINTER_TO_INT(key), context);
        qdev_fdt_wire_device_gpios(value, GPOINTER_TO_INT(key), context);
    }
}

void machine_fdt_populate(SysBusDevice *sbd, const void *fdt,
                          MachineFdtPopulateHook hook, void *opaque)
{
    QDevFdtContext context = {
        .fdt = fdt,
        .device_map = g_hash_table_new(NULL, NULL),
        .root = sbd,
    };

    qdev_fdt_populate_sysbus(sbd, 0, &context);
    qdev_fdt_wire(&context);

    if (hook) {
        hook(&context, opaque);
    }

    g_hash_table_destroy(context.device_map);
}

/* "reg" and "ranges" */

/*
 * Some bindings describe a device's register window in a child node
 * instead of a "reg" property on the device node itself (e.g. eTSEC
 * uses a "queue-group" child).  Fall back to the first such child so
 * the generic DT walker can still map the device's MMIO region.
 */
static int qdev_fdt_get_reg_node(const void *fdt, int node)
{
    const struct fdt_property *reg = fdt_get_property(fdt, node, "reg", NULL);
    int child;

    if (reg) {
        return node;
    }

    for (child = fdt_first_subnode(fdt, node); child >= 0;
         child = fdt_next_subnode(fdt, child)) {
        const char *name = fdt_get_name(fdt, child, NULL);

        if (name && g_str_has_prefix(name, "queue-group@") &&
            fdt_get_property(fdt, child, "reg", NULL)) {
            return child;
        }
    }

    return -1;
}

int qdev_fdt_get_num_regs(const void *fdt, int node)
{
    int reg_node = qdev_fdt_get_reg_node(fdt, node);
    const struct fdt_property *reg;
    int parent;
    int address_cells;
    int size_cells;
    int entry_size;
    int reg_len;

    if (reg_node < 0) {
        return 0;
    }

    reg = fdt_get_property(fdt, reg_node, "reg", NULL);
    parent = fdt_parent_offset(fdt, reg_node);
    address_cells = fdt_address_cells(fdt, parent);
    size_cells = fdt_size_cells(fdt, parent);
    entry_size = 4 * (address_cells + size_cells);

    reg_len = be32_to_cpu(reg->len);

    if (entry_size == 0 || reg_len % entry_size != 0) {
        return -1;
    }

    return reg_len / entry_size;
}

uint64_t qdev_fdt_get_reg_addr(const void *fdt, int node, int i)
{
    int reg_node = qdev_fdt_get_reg_node(fdt, node);
    const struct fdt_property *reg;
    int parent;
    int address_cells;
    int size_cells;
    int entry_size;
    int num_regs = qdev_fdt_get_num_regs(fdt, node);

    if (num_regs < 0 || i >= num_regs) {
        return -1;
    }

    reg = fdt_get_property(fdt, reg_node, "reg", NULL);
    parent = fdt_parent_offset(fdt, reg_node);
    address_cells = fdt_address_cells(fdt, parent);
    size_cells = fdt_size_cells(fdt, parent);
    entry_size = 4 * (address_cells + size_cells);

    assert(reg);

    switch (address_cells) {
    case 1:
        return ldl_be_p(&reg->data[entry_size * i]);
    case 2:
        return ldq_be_p(&reg->data[entry_size * i]);
    }

    return -1;
}

uint64_t qemu_fdt_get_reg_size(const void *fdt, int node, int i)
{
    int reg_node = qdev_fdt_get_reg_node(fdt, node);
    const struct fdt_property *reg;
    int parent;
    int address_cells;
    int size_cells;
    int entry_size;
    int num_regs = qdev_fdt_get_num_regs(fdt, node);

    if (num_regs < 0 || i >= num_regs) {
        return -1;
    }

    reg = fdt_get_property(fdt, reg_node, "reg", NULL);
    parent = fdt_parent_offset(fdt, reg_node);
    address_cells = 4 * fdt_address_cells(fdt, parent);
    size_cells = 4 * fdt_size_cells(fdt, parent);
    entry_size = address_cells + size_cells;

    assert(reg);

    switch (size_cells) {
    case 4:
        return ldl_be_p(&reg->data[entry_size * i + address_cells]);
    case 8:
        return ldq_be_p(&reg->data[entry_size * i + address_cells]);
    }

    return -1;
}

int qemu_fdt_get_num_ranges(const void *fdt, int node)
{
    int num_ranges = -1;
    const struct fdt_property *ranges;

    ranges = fdt_get_property(fdt, node, "ranges", NULL);

    if (ranges) {
        int parent = fdt_parent_offset(fdt, node);
        int ranges_len = be32_to_cpu(ranges->len);
        int entry_size =
            fdt_address_cells(fdt, parent) +
            fdt_address_cells(fdt, node) +
            fdt_size_cells(fdt, node);
        entry_size *= 4;

        if (ranges_len % entry_size == 0) {
            num_ranges = ranges_len / entry_size;
        }
    }

    return num_ranges;
}

uint64_t qemu_fdt_get_range_size(const void *fdt, int node, int i)
{
    int parent = fdt_parent_offset(fdt, node);
    int address_cells_child = 4 * fdt_address_cells(fdt, node);
    int size_cells_child = 4 * fdt_size_cells(fdt, node);
    int address_cells_parent = 4 * fdt_address_cells(fdt, parent);
    int entry_size = address_cells_parent + address_cells_child + size_cells_child;
    const struct fdt_property *ranges = fdt_get_property(fdt, node, "ranges", NULL);

    if (!ranges) {
        return 0;
    }

    assert(be32_to_cpu(ranges->len) % entry_size == 0);
    assert(entry_size * i < be32_to_cpu(ranges->len));

    switch (size_cells_child) {
    case 4:
        return ldl_be_p(&ranges->data[entry_size * i + address_cells_child + address_cells_parent]);

    case 8:
        return ldq_be_p(&ranges->data[entry_size * i + address_cells_child + address_cells_parent]);
    }

    return 0;
}

static const TypeInfo types[] = {
    {
        .name       = TYPE_DEVICE_DT_IF,
        .parent     = TYPE_INTERFACE,
        .class_size = sizeof(DeviceDeviceTreeIfClass),
    },
};

DEFINE_TYPES(types)
