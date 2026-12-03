/*
 * qdev lifecycle: realize and unrealize order, buses and their children,
 * unparenting and finalization
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/rcu.h"
#include "qom/object.h"

/*
 * A host device without a bus that owns a bus, and leaf devices that plug
 * into the bus.  Every device has a number to tell it apart in the log.
 */
#define TYPE_LC_BUS "lc-bus"
#define TYPE_LC_DEV "lc-dev"
#define TYPE_LC_HOST "lc-host"
#define TYPE_LC_LEAF "lc-leaf"
#define TYPE_LC_NOHOTPLUG "lc-nohotplug"
#define TYPE_LC_UPPER_BUS "LC-Upper-Bus"

typedef struct LcDev {
    DeviceState parent_obj;
    uint32_t num;
    bool fail;
    BusState bus;       /* only used by lc-host */
} LcDev;

#define LC_DEV(obj) OBJECT_CHECK(LcDev, (obj), TYPE_LC_DEV)

/* RCU callbacks finalize devices on another thread */
static GString *lc_log;
static GMutex lc_log_lock;

static void lc_logf(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

static void lc_logf(const char *fmt, ...)
{
    va_list ap;

    g_mutex_lock(&lc_log_lock);
    if (lc_log->len) {
        g_string_append_c(lc_log, ' ');
    }
    va_start(ap, fmt);
    g_string_append_vprintf(lc_log, fmt, ap);
    va_end(ap);
    g_mutex_unlock(&lc_log_lock);
}

static char *lc_take_log(void)
{
    char *s;

    g_mutex_lock(&lc_log_lock);
    s = g_strdup(lc_log->str);
    g_string_truncate(lc_log, 0);
    g_mutex_unlock(&lc_log_lock);
    return s;
}

/* Whether the words of @sub appear in @log in this order */
static bool lc_log_has_sequence(const char *log, const char *sub)
{
    g_auto(GStrv) words = g_strsplit(log, " ", -1);
    g_auto(GStrv) want = g_strsplit(sub, " ", -1);
    int i = 0;

    for (int j = 0; words[j] && want[i]; j++) {
        if (!strcmp(words[j], want[i])) {
            i++;
        }
    }
    return !want[i];
}

static void lc_bus_realize(BusState *bus, Error **errp)
{
    lc_logf("bus-realize(%s)", bus->name);
}

static void lc_bus_unrealize(BusState *bus)
{
    lc_logf("bus-unrealize(%s)", bus->name);
}

static void lc_bus_finalize(Object *obj)
{
    lc_logf("bus-fin(%s)", BUS(obj)->name);
}

static void lc_bus_class_init(ObjectClass *oc, const void *data)
{
    BusClass *bc = BUS_CLASS(oc);

    bc->realize = lc_bus_realize;
    bc->unrealize = lc_bus_unrealize;
}

static void lc_realize(DeviceState *dev, Error **errp)
{
    LcDev *d = LC_DEV(dev);

    if (d->fail) {
        lc_logf("realize-fail(%u)", d->num);
        error_setg(errp, "lc-dev %u fails", d->num);
        return;
    }
    lc_logf("realize(%u)", d->num);
}

static void lc_unrealize(DeviceState *dev)
{
    lc_logf("unrealize(%u)", LC_DEV(dev)->num);
}

static void lc_dev_finalize(Object *obj)
{
    lc_logf("fin(%u)", LC_DEV(obj)->num);
}

static const Property lc_props[] = {
    DEFINE_PROP_UINT32("num", LcDev, num, 0),
    DEFINE_PROP_BOOL("fail", LcDev, fail, false),
};

static void lc_reset(DeviceState *dev)
{
    lc_logf("reset(%u%s)", LC_DEV(dev)->num,
            dev->parent_bus && bus_is_in_reset(dev->parent_bus) ? ",bus" : "");
}

static void lc_dev_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = lc_realize;
    dc->unrealize = lc_unrealize;
    device_class_set_legacy_reset(dc, lc_reset);
    device_class_set_props(dc, lc_props);
}

static void lc_host_init(Object *obj)
{
    LcDev *d = LC_DEV(obj);

    qbus_init(&d->bus, sizeof(d->bus), TYPE_LC_BUS, DEVICE(obj), "lc.0");
}

static void lc_leaf_class_init(ObjectClass *oc, const void *data)
{
    DEVICE_CLASS(oc)->bus_type = TYPE_LC_BUS;
}

static void lc_nohotplug_class_init(ObjectClass *oc, const void *data)
{
    DEVICE_CLASS(oc)->hotpluggable = false;
}

static const TypeInfo lc_types[] = {
    {
        .name = TYPE_LC_BUS,
        .parent = TYPE_BUS,
        .instance_size = sizeof(BusState),
        .instance_finalize = lc_bus_finalize,
        .class_init = lc_bus_class_init,
    },
    {
        .name = TYPE_LC_UPPER_BUS,
        .parent = TYPE_BUS,
        .instance_size = sizeof(BusState),
    },
    {
        .name = TYPE_LC_DEV,
        .parent = TYPE_DEVICE,
        .abstract = true,
        .instance_size = sizeof(LcDev),
        .instance_finalize = lc_dev_finalize,
        .class_init = lc_dev_class_init,
    },
    {
        .name = TYPE_LC_HOST,
        .parent = TYPE_LC_DEV,
        .instance_init = lc_host_init,
    },
    {
        .name = TYPE_LC_LEAF,
        .parent = TYPE_LC_DEV,
        .class_init = lc_leaf_class_init,
    },
    {
        .name = TYPE_LC_NOHOTPLUG,
        .parent = TYPE_LC_LEAF,
        .class_init = lc_nohotplug_class_init,
    },
};

static DeviceState *lc_new(const char *type, uint32_t num)
{
    DeviceState *dev = DEVICE(object_new(type));

    qdev_prop_set_uint32(dev, "num", num);
    return dev;
}

/*
 * Each test leaves a host realized under /machine/unattached with three
 * leaves 1, 2, 3 plugged in, in that order.
 */
static DeviceState *lc_host_with_leaves(BusState **bus)
{
    DeviceState *host = lc_new(TYPE_LC_HOST, 0);

    qdev_realize_and_unref(host, NULL, &error_abort);
    *bus = qdev_get_child_bus(host, "lc.0");
    g_assert(*bus == &LC_DEV(host)->bus);
    for (int i = 1; i <= 3; i++) {
        qdev_realize_and_unref(lc_new(TYPE_LC_LEAF, i), *bus, &error_abort);
    }
    return host;
}

/* The child buses are realized after the device itself */
static void test_realize_order(void)
{
    g_autofree char *log = NULL;
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);

    log = lc_take_log();
    g_assert_cmpstr(log, ==,
                    "realize(0) bus-realize(lc.0) realize(1) realize(2) "
                    "realize(3)");
    g_assert(host->realized);
    g_assert(bus->realized);
    object_unparent(OBJECT(host));
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

/*
 * Unrealizing a device unrealizes its buses first; a bus unrealizes its
 * children in the order of the children list, which is newest first.
 * Nothing is unparented.
 */
static void test_unrealize_order(void)
{
    g_autofree char *log = NULL;
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);

    g_string_truncate(lc_log, 0);
    qdev_unrealize(host);
    log = lc_take_log();
    g_assert_cmpstr(log, ==,
                    "unrealize(3) unrealize(2) unrealize(1) "
                    "bus-unrealize(lc.0) unrealize(0)");
    g_assert(!host->realized);
    g_assert(!bus->realized);
    g_assert_cmpint(bus->num_children, ==, 3);
    object_unparent(OBJECT(host));
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

/*
 * Unparenting a device unrealizes it, then unparents its buses, which
 * unparent their children.  A device plugged into a bus is held by the bus
 * until an RCU grace period has passed.
 */
static void test_unparent_order(void)
{
    g_autofree char *log = NULL;
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);

    g_string_truncate(lc_log, 0);
    object_unparent(OBJECT(host));
    drain_call_rcu();
    log = lc_take_log();
    /*
     * The host and the bus go away when unparented, the leaves when the
     * grace period has passed, in the order they left the bus.  The RCU
     * thread may finalize them before the host.
     */
    g_assert(g_str_has_prefix(log, "unrealize(3) unrealize(2) unrealize(1) "
                                   "bus-unrealize(lc.0) unrealize(0) "));
    g_assert(lc_log_has_sequence(log, "bus-fin(lc.0) fin(0)"));
    g_assert(lc_log_has_sequence(log, "unrealize(0) fin(3) fin(2) fin(1)"));
    g_assert_cmpuint(strlen(log), ==,
                     strlen("unrealize(3) unrealize(2) unrealize(1) "
                            "bus-unrealize(lc.0) unrealize(0) "
                            "bus-fin(lc.0) fin(0) fin(3) fin(2) fin(1)"));
}

/*
 * Bus children are named child[N] after a counter that only grows; the
 * link holds no reference, the bus holds one of its own.
 */
static void test_bus_child_index(void)
{
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);
    Object *leaf;
    DeviceState *dev;
    BusChild *kid;
    int n = 0;

    g_assert_cmpint(bus->num_children, ==, 3);
    g_assert_cmpint(bus->max_index, ==, 3);
    leaf = object_property_get_link(OBJECT(bus), "child[0]", &error_abort);
    g_assert_cmpuint(LC_DEV(leaf)->num, ==, 1);
    g_assert(DEVICE(leaf)->parent_bus == bus);
    /* The parent's child<> property and the bus */
    g_assert_cmpuint(leaf->ref, ==, 2);

    object_ref(leaf);
    object_unparent(leaf);
    drain_call_rcu();
    g_assert_cmpuint(leaf->ref, ==, 1);
    g_assert_null(DEVICE(leaf)->parent_bus);
    g_assert_null(object_property_find(OBJECT(bus), "child[0]"));
    g_assert_cmpint(bus->num_children, ==, 2);
    object_unref(leaf);

    dev = lc_new(TYPE_LC_LEAF, 4);
    qdev_realize_and_unref(dev, bus, &error_abort);
    g_assert(object_property_get_link(OBJECT(bus), "child[3]", &error_abort)
             == OBJECT(dev));
    g_assert_cmpint(bus->max_index, ==, 4);

    QTAILQ_FOREACH(kid, &bus->children, sibling) {
        static const uint32_t order[] = { 4, 3, 2 };
        static const int index[] = { 3, 2, 1 };

        g_assert_cmpuint(LC_DEV(kid->child)->num, ==, order[n]);
        g_assert_cmpint(kid->index, ==, index[n]);
        n++;
    }
    g_assert_cmpint(n, ==, 3);

    object_unparent(OBJECT(host));
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

/* Moving a device to another bus re-links it under a new index */
static void test_change_bus(void)
{
    BusState *bus1, *bus2;
    DeviceState *host1 = lc_host_with_leaves(&bus1);
    DeviceState *host2 = lc_host_with_leaves(&bus2);
    Object *leaf = object_property_get_link(OBJECT(bus1), "child[1]",
                                            &error_abort);

    qdev_set_parent_bus(DEVICE(leaf), bus2, &error_abort);
    drain_call_rcu();
    g_assert(DEVICE(leaf)->parent_bus == bus2);
    g_assert_null(object_property_find(OBJECT(bus1), "child[1]"));
    g_assert(object_property_get_link(OBJECT(bus2), "child[3]", &error_abort)
             == leaf);
    g_assert_cmpint(bus1->num_children, ==, 2);
    g_assert_cmpint(bus2->num_children, ==, 4);
    g_assert_cmpuint(leaf->ref, ==, 2);

    object_unparent(OBJECT(host1));
    object_unparent(OBJECT(host2));
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

/*
 * A device that fails to realize is not unrealized; qdev_realize removes
 * it from the bus and from /machine/unattached again.
 */
static void test_realize_failure(void)
{
    g_autofree char *log = NULL;
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);
    DeviceState *dev = lc_new(TYPE_LC_LEAF, 9);
    Error *err = NULL;

    qdev_prop_set_bit(dev, "fail", true);
    g_string_truncate(lc_log, 0);
    g_assert(!qdev_realize(dev, bus, &err));
    error_free_or_abort(&err);
    g_assert(!dev->realized);
    g_assert_null(dev->parent_bus);
    g_assert_null(OBJECT(dev)->parent);
    g_assert_cmpint(bus->num_children, ==, 3);
    drain_call_rcu();
    g_assert_cmpuint(OBJECT(dev)->ref, ==, 1);
    log = lc_take_log();
    g_assert_cmpstr(log, ==, "realize-fail(9)");
    object_unref(dev);
    log = lc_take_log();
    g_assert_cmpstr(log, ==, "fin(9)");

    object_unparent(OBJECT(host));
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

/* A hotplugged device must be of a hotpluggable class */
static void test_not_hotpluggable(void)
{
    g_autofree char *log = NULL;
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);
    DeviceState *dev = lc_new(TYPE_LC_NOHOTPLUG, 9);
    Error *err = NULL;

    dev->hotplugged = true;
    g_string_truncate(lc_log, 0);
    g_assert(!qdev_realize_and_unref(dev, bus, &err));
    error_free_or_abort(&err);
    g_assert_cmpint(bus->num_children, ==, 3);
    drain_call_rcu();
    log = lc_take_log();
    g_assert_cmpstr(log, ==, "fin(9)");

    object_unparent(OBJECT(host));
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

/*
 * A bus is named after its parent's id and the number of the parent's
 * buses, or else after its lowercase type and a counter of the class.
 * It is a child of its parent, which holds the only reference.
 */
static void test_bus_naming(void)
{
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);
    DeviceState *host2 = lc_new(TYPE_LC_HOST, 7);
    BusState *by_id, *by_type1, *by_type2, *b;
    int n = 0;

    g_assert_cmpstr(bus->name, ==, "lc.0");
    g_assert(bus->parent == host);
    g_assert_cmpint(host->num_child_bus, ==, 1);

    host->id = g_strdup("hst");
    by_id = qbus_new(TYPE_LC_BUS, host, NULL);
    g_assert_cmpstr(by_id->name, ==, "hst.1");
    g_assert_cmpint(host->num_child_bus, ==, 2);
    g_assert(OBJECT(by_id)->parent == OBJECT(host));
    g_assert(object_resolve_path_component(OBJECT(host), "hst.1") ==
             OBJECT(by_id));
    g_assert_cmpuint(OBJECT(by_id)->ref, ==, 1);
    g_assert(qdev_get_child_bus(host, "hst.1") == by_id);

    by_type1 = qbus_new(TYPE_LC_UPPER_BUS, host2, NULL);
    by_type2 = qbus_new(TYPE_LC_UPPER_BUS, host2, NULL);
    g_assert_cmpstr(by_type1->name, ==, "lc-upper-bus.0");
    g_assert_cmpstr(by_type2->name, ==, "lc-upper-bus.1");
    g_assert_cmpint(host2->num_child_bus, ==, 3);

    /* Newest first */
    QLIST_FOREACH(b, &host2->child_bus, sibling) {
        BusState *order[] = { by_type2, by_type1, &LC_DEV(host2)->bus };

        g_assert(b == order[n++]);
    }
    g_assert_cmpint(n, ==, 3);

    object_unparent(OBJECT(by_type1));
    g_assert_cmpint(host2->num_child_bus, ==, 2);
    g_assert(QLIST_FIRST(&host2->child_bus) == by_type2);
    g_assert(QLIST_NEXT(by_type2, sibling) == &LC_DEV(host2)->bus);
    g_assert_null(qdev_get_child_bus(host2, "lc-upper-bus.0"));

    object_unparent(OBJECT(host));
    object_unref(host2);
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

static int lc_walk_pre_dev(DeviceState *dev, void *opaque)
{
    uint32_t num = LC_DEV(dev)->num;

    lc_logf("pre-dev(%u)", num);
    return num == *(uint32_t *)opaque ? -1 : num == 2 ? 1 : 0;
}

static int lc_walk_post_dev(DeviceState *dev, void *opaque)
{
    lc_logf("post-dev(%u)", LC_DEV(dev)->num);
    return 0;
}

static int lc_walk_pre_bus(BusState *bus, void *opaque)
{
    lc_logf("pre-bus(%s)", bus->name);
    return 0;
}

static int lc_walk_post_bus(BusState *bus, void *opaque)
{
    lc_logf("post-bus(%s)", bus->name);
    return 0;
}

/*
 * qbus_walk_children visits the children in list order; a positive value
 * skips the rest of a device, a negative one stops the walk.
 */
static void test_bus_walk(void)
{
    g_autofree char *log1 = NULL;
    g_autofree char *log2 = NULL;
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);
    uint32_t stop = 0;

    g_string_truncate(lc_log, 0);
    g_assert_cmpint(qbus_walk_children(bus, lc_walk_pre_dev, lc_walk_pre_bus,
                                       lc_walk_post_dev, lc_walk_post_bus,
                                       &stop), ==, 0);
    log1 = lc_take_log();
    g_assert_cmpstr(log1, ==,
                    "pre-bus(lc.0) pre-dev(3) post-dev(3) pre-dev(2) "
                    "pre-dev(1) post-dev(1) post-bus(lc.0)");

    stop = 2;
    g_assert_cmpint(qbus_walk_children(bus, lc_walk_pre_dev, lc_walk_pre_bus,
                                       lc_walk_post_dev, lc_walk_post_bus,
                                       &stop), ==, -1);
    log2 = lc_take_log();
    g_assert_cmpstr(log2, ==, "pre-bus(lc.0) pre-dev(3) post-dev(3) pre-dev(2)");

    object_unparent(OBJECT(host));
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

/* Resetting a bus resets its children in list order */
static void test_bus_reset(void)
{
    g_autofree char *log = NULL;
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);

    g_string_truncate(lc_log, 0);
    g_assert(!bus_is_in_reset(bus));
    bus_cold_reset(bus);
    g_assert(!bus_is_in_reset(bus));
    log = lc_take_log();
    g_assert_cmpstr(log, ==, "reset(3,bus) reset(2,bus) reset(1,bus)");

    object_unparent(OBJECT(host));
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

/*
 * Every bus has a "realized" property and a hotplug-handler link; the
 * firmware path of a device on the bus is its type by default.
 */
static void test_bus_properties(void)
{
    BusState *bus;
    DeviceState *host = lc_host_with_leaves(&bus);
    ObjectProperty *prop;
    Object *leaf = object_property_get_link(OBJECT(bus), "child[0]",
                                            &error_abort);
    g_autofree char *path = NULL;

    g_assert(object_property_get_bool(OBJECT(bus), "realized", &error_abort));
    prop = object_property_find(OBJECT(bus), QDEV_HOTPLUG_HANDLER_PROPERTY);
    g_assert(prop);
    g_assert_cmpstr(prop->type, ==, "link<" TYPE_HOTPLUG_HANDLER ">");
    g_assert_null(bus->hotplug_handler);
    g_assert(!qbus_is_hotpluggable(bus));

    path = BUS_GET_CLASS(bus)->get_fw_dev_path(DEVICE(leaf));
    g_assert_cmpstr(path, ==, TYPE_LC_LEAF);

    qbus_unrealize(bus);
    g_assert(!bus->realized);
    g_assert(!object_property_get_bool(OBJECT(bus), "realized", &error_abort));
    g_assert(qbus_realize(bus, &error_abort));
    g_assert(bus->realized);

    object_unparent(OBJECT(host));
    drain_call_rcu();
    g_string_truncate(lc_log, 0);
}

int main(int argc, char **argv)
{
    Object *machine;

    g_test_init(&argc, &argv, NULL);

    lc_log = g_string_new(NULL);
    module_call_init(MODULE_INIT_QOM);
    type_register_static_array(lc_types, ARRAY_SIZE(lc_types));

    /* A stand-in for the machine and its "unattached" container */
    machine = object_property_add_new_container(object_get_root(), "machine");
    object_property_add_new_container(machine, "unattached");

    g_test_add_func("/qdev/lifecycle/realize-order", test_realize_order);
    g_test_add_func("/qdev/lifecycle/unrealize-order", test_unrealize_order);
    g_test_add_func("/qdev/lifecycle/unparent-order", test_unparent_order);
    g_test_add_func("/qdev/lifecycle/bus-child-index", test_bus_child_index);
    g_test_add_func("/qdev/lifecycle/change-bus", test_change_bus);
    g_test_add_func("/qdev/lifecycle/realize-failure", test_realize_failure);
    g_test_add_func("/qdev/lifecycle/not-hotpluggable",
                    test_not_hotpluggable);
    g_test_add_func("/qdev/lifecycle/bus-naming", test_bus_naming);
    g_test_add_func("/qdev/lifecycle/bus-walk", test_bus_walk);
    g_test_add_func("/qdev/lifecycle/bus-reset", test_bus_reset);
    g_test_add_func("/qdev/lifecycle/bus-properties", test_bus_properties);

    return g_test_run();
}
