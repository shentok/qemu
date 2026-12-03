/*
 * QOM object lifecycle: class and instance initialization order,
 * finalization order, reference counting and property ownership
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

#include "qapi/error.h"
#include "qom/object.h"
#include "qemu/module.h"

/*
 * Three types, lc-a <- lc-b <- lc-c, log what happens to them.  lc-a has a
 * class_base_init, lc-b implements the interface lc-if, and lc-c adds a
 * class property with a default.
 */
#define TYPE_LC_A "lc-a"
#define TYPE_LC_B "lc-b"
#define TYPE_LC_C "lc-c"
#define TYPE_LC_IF "lc-if"
#define TYPE_LC_LEAF "lc-leaf"

typedef struct LcObject {
    Object parent_obj;
    uint32_t val;
    uint32_t val_at_init;
    Object *strong;
    Object *weak;
    Object embedded;
} LcObject;

#define LC_OBJECT(obj) OBJECT_CHECK(LcObject, (obj), TYPE_LC_A)

static GString *lc_log;

static void lc_logf(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

static void lc_logf(const char *fmt, ...)
{
    va_list ap;

    if (lc_log->len) {
        g_string_append_c(lc_log, ' ');
    }
    va_start(ap, fmt);
    g_string_append_vprintf(lc_log, fmt, ap);
    va_end(ap);
}

/* The log so far, which is then cleared */
static char *lc_take_log(void)
{
    char *s = g_strdup(lc_log->str);

    g_string_truncate(lc_log, 0);
    return s;
}

static const char *lc_obj_name(Object *obj)
{
    return object_get_typename(obj);
}

static void lc_a_class_base_init(ObjectClass *oc, const void *data)
{
    lc_logf("base(%s)", object_class_get_name(oc));
}

static void lc_class_init(ObjectClass *oc, const void *data)
{
    lc_logf("class(%s)", object_class_get_name(oc));
}

static int lc_class_release_count;

static void lc_class_prop_release(Object *obj, const char *name, void *opaque)
{
    lc_class_release_count++;
}

static void lc_c_class_init(ObjectClass *oc, const void *data)
{
    ObjectProperty *op;

    lc_class_init(oc, data);
    op = object_class_property_add_uint32_ptr(oc, "val",
                                              offsetof(LcObject, val),
                                              OBJ_PROP_FLAG_READWRITE);
    object_property_set_default_uint(op, 42);
    object_class_property_add(oc, "counted", "int", NULL, NULL, NULL,
                              lc_class_prop_release, NULL);
}

static void lc_a_init(Object *obj)
{
    lc_logf("init-a(%s)", lc_obj_name(obj));
    LC_OBJECT(obj)->val_at_init = LC_OBJECT(obj)->val;
}

static void lc_b_init(Object *obj)
{
    lc_logf("init-b");
}

static void lc_c_init(Object *obj)
{
    lc_logf("init-c");
}

static void lc_a_post_init(Object *obj)
{
    lc_logf("post-a");
}

static void lc_c_post_init(Object *obj)
{
    lc_logf("post-c");
}

static void lc_a_finalize(Object *obj)
{
    lc_logf("fin-a(%s)", lc_obj_name(obj));
}

static void lc_b_finalize(Object *obj)
{
    lc_logf("fin-b");
}

static void lc_c_finalize(Object *obj)
{
    lc_logf("fin-c");
}

static void lc_unparent(Object *obj)
{
    lc_logf("unparent(%s)", lc_obj_name(obj));
}

static void lc_a_class_init(ObjectClass *oc, const void *data)
{
    lc_class_init(oc, data);
    oc->unparent = lc_unparent;
}

static void lc_leaf_finalize(Object *obj)
{
    lc_logf("fin-leaf");
}

static void lc_leaf_class_init(ObjectClass *oc, const void *data)
{
    oc->unparent = lc_unparent;
}

static const TypeInfo lc_types[] = {
    {
        .name = TYPE_LC_LEAF,
        .parent = TYPE_OBJECT,
        .instance_finalize = lc_leaf_finalize,
        .class_init = lc_leaf_class_init,
    },
    {
        .name = TYPE_LC_IF,
        .parent = TYPE_INTERFACE,
        .class_size = sizeof(InterfaceClass),
    },
    {
        .name = TYPE_LC_A,
        .parent = TYPE_OBJECT,
        .instance_size = sizeof(LcObject),
        .instance_init = lc_a_init,
        .instance_post_init = lc_a_post_init,
        .instance_finalize = lc_a_finalize,
        .class_init = lc_a_class_init,
        .class_base_init = lc_a_class_base_init,
    },
    {
        .name = TYPE_LC_B,
        .parent = TYPE_LC_A,
        .instance_init = lc_b_init,
        .instance_finalize = lc_b_finalize,
        .class_init = lc_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { TYPE_LC_IF },
            { }
        },
    },
    {
        .name = TYPE_LC_C,
        .parent = TYPE_LC_B,
        .instance_init = lc_c_init,
        .instance_post_init = lc_c_post_init,
        .instance_finalize = lc_c_finalize,
        .class_init = lc_c_class_init,
    },
};

/*
 * Classes are initialized parent first; each class gets the class_base_init
 * of its ancestors before its own class_init.
 */
static void test_class_init_order(void)
{
    g_autofree char *log = NULL;

    object_class_by_name(TYPE_LC_C);
    log = lc_take_log();
    g_assert_cmpstr(log, ==,
                    "class(lc-a) base(lc-b) class(lc-b) base(lc-c) class(lc-c)");

    /* Once */
    object_class_by_name(TYPE_LC_C);
    g_assert_cmpstr(lc_log->str, ==, "");
}

/*
 * instance_init runs parent first, after class property defaults are
 * applied; instance_post_init runs parent first after all instance_init.
 */
static void test_instance_init_order(void)
{
    g_autofree char *log = NULL;
    Object *obj;

    object_class_by_name(TYPE_LC_C);
    g_string_truncate(lc_log, 0);
    obj = object_new(TYPE_LC_C);
    log = lc_take_log();
    g_assert_cmpstr(log, ==, "init-a(lc-c) init-b init-c post-a post-c");
    g_assert_cmpuint(LC_OBJECT(obj)->val_at_init, ==, 42);
    g_assert_cmpuint(obj->ref, ==, 1);
    g_assert_null(obj->parent);
    object_unref(obj);
    g_string_truncate(lc_log, 0);
}

/* instance_finalize runs child type first */
static void test_finalize_order(void)
{
    g_autofree char *log = NULL;
    Object *obj = object_new(TYPE_LC_C);

    g_string_truncate(lc_log, 0);
    object_unref(obj);
    log = lc_take_log();
    g_assert_cmpstr(log, ==, "fin-c fin-b fin-a(lc-c)");
}

/*
 * Children are unparented and finalized before the parent's
 * instance_finalize; an embedded child holds no reference of its own.
 */
static void test_children_finalized_first(void)
{
    g_autofree char *log = NULL;
    Object *parent = object_new(TYPE_LC_B);
    Object *child = object_new(TYPE_LC_A);
    LcObject *lp = LC_OBJECT(parent);

    object_property_add_child(parent, "heap", child);
    g_assert_cmpuint(child->ref, ==, 2);
    g_assert(child->parent == parent);
    object_unref(child);

    object_initialize_child(parent, "embedded", &lp->embedded, TYPE_LC_LEAF);
    g_assert_cmpuint(lp->embedded.ref, ==, 1);
    g_assert(lp->embedded.parent == parent);

    g_string_truncate(lc_log, 0);
    object_unref(parent);
    log = lc_take_log();
    /* The order of the two children is unspecified */
    g_assert(g_str_has_suffix(log, " fin-b fin-a(lc-b)"));
    g_assert(!strcmp(log, "unparent(lc-a) fin-a(lc-a) "
                          "unparent(lc-leaf) fin-leaf fin-b fin-a(lc-b)") ||
             !strcmp(log, "unparent(lc-leaf) fin-leaf "
                          "unparent(lc-a) fin-a(lc-a) fin-b fin-a(lc-b)"));
}

/* object_unparent releases the parent's reference and calls the hook */
static void test_unparent(void)
{
    g_autofree char *log = NULL;
    Object *parent = object_new(TYPE_LC_A);
    Object *child = object_new(TYPE_LC_A);

    object_property_add_child(parent, "child", child);
    g_string_truncate(lc_log, 0);
    object_unparent(child);
    g_assert_null(child->parent);
    g_assert_cmpuint(child->ref, ==, 1);
    g_assert_null(object_property_find(parent, "child"));
    log = lc_take_log();
    g_assert_cmpstr(log, ==, "unparent(lc-a)");
    object_unref(child);
    object_unref(parent);
    g_string_truncate(lc_log, 0);
}

/* A class property's release runs once per finalized instance */
static void test_class_property_release(void)
{
    Object *a = object_new(TYPE_LC_C);
    Object *b = object_new(TYPE_LC_C);

    lc_class_release_count = 0;
    object_unref(a);
    g_assert_cmpint(lc_class_release_count, ==, 1);
    object_unref(b);
    g_assert_cmpint(lc_class_release_count, ==, 2);
    g_string_truncate(lc_log, 0);
}

static int lc_release_count;

static void lc_prop_release(Object *obj, const char *name, void *opaque)
{
    g_assert_cmpstr(name, ==, opaque);
    lc_release_count++;
}

/* An instance property's release runs once, on deletion or finalization */
static void test_instance_property_release(void)
{
    Object *obj = object_new(TYPE_LC_A);

    lc_release_count = 0;
    object_property_add(obj, "p1", "int", NULL, NULL, NULL,
                        lc_prop_release, (void *)"p1");
    object_property_add(obj, "p2", "int", NULL, NULL, NULL,
                        lc_prop_release, (void *)"p2");
    object_property_del(obj, "p1");
    g_assert_cmpint(lc_release_count, ==, 1);
    g_assert_null(object_property_find(obj, "p1"));
    object_unref(obj);
    g_assert_cmpint(lc_release_count, ==, 2);
    g_string_truncate(lc_log, 0);
}

/* An instance property may not shadow a class property */
static void test_property_shadowing(void)
{
    Object *obj = object_new(TYPE_LC_C);
    Error *err = NULL;

    g_assert_null(object_property_try_add(obj, "val", "int", NULL, NULL, NULL,
                                          NULL, NULL, &err));
    g_assert_nonnull(err);
    error_free(err);
    object_unref(obj);
    g_string_truncate(lc_log, 0);
}

/* "name[*]" picks the first free index */
static void test_property_auto_index(void)
{
    Object *obj = object_new(TYPE_LC_A);
    ObjectProperty *op;

    for (int i = 0; i < 3; i++) {
        g_autofree char *want = g_strdup_printf("p[%d]", i);

        op = object_property_add(obj, "p[*]", "int", NULL, NULL, NULL,
                                 NULL, NULL);
        g_assert_cmpstr(op->name, ==, want);
    }
    object_property_del(obj, "p[1]");
    op = object_property_add(obj, "p[*]", "int", NULL, NULL, NULL, NULL, NULL);
    g_assert_cmpstr(op->name, ==, "p[1]");
    object_unref(obj);
    g_string_truncate(lc_log, 0);
}

/* A strong link holds a reference on its target, a weak one does not */
static void test_link_refcount(void)
{
    Object *obj = object_new(TYPE_LC_A);
    Object *target = object_new(TYPE_LC_A);
    LcObject *lo = LC_OBJECT(obj);

    object_property_add_link(obj, "strong", TYPE_LC_A, &lo->strong,
                             object_property_allow_set_link,
                             OBJ_PROP_LINK_STRONG);
    object_property_add_link(obj, "weak", TYPE_LC_A, &lo->weak,
                             object_property_allow_set_link, 0);
    object_property_add_child(object_get_root(), "lc-target", target);
    g_assert_cmpuint(target->ref, ==, 2);

    object_property_set_link(obj, "weak", target, &error_abort);
    g_assert(lo->weak == target);
    g_assert_cmpuint(target->ref, ==, 2);

    object_property_set_link(obj, "strong", target, &error_abort);
    g_assert(lo->strong == target);
    g_assert_cmpuint(target->ref, ==, 3);
    object_property_set_link(obj, "strong", NULL, &error_abort);
    g_assert_null(lo->strong);
    g_assert_cmpuint(target->ref, ==, 2);

    /* Finalizing the holder drops the strong reference */
    object_property_set_link(obj, "strong", target, &error_abort);
    g_assert_cmpuint(target->ref, ==, 3);
    object_unref(obj);
    g_assert_cmpuint(target->ref, ==, 2);

    object_unparent(target);
    object_unref(target);
    g_string_truncate(lc_log, 0);
}

/*
 * A cast to an interface returns the interface class of the type, which is
 * not the type's class and differs between types.
 */
static void test_interface_cast(void)
{
    ObjectClass *b = object_class_by_name(TYPE_LC_B);
    ObjectClass *c = object_class_by_name(TYPE_LC_C);
    ObjectClass *a = object_class_by_name(TYPE_LC_A);
    ObjectClass *bi = object_class_dynamic_cast(b, TYPE_LC_IF);
    ObjectClass *ci = object_class_dynamic_cast(c, TYPE_LC_IF);
    Object *obj = object_new(TYPE_LC_C);

    g_assert_nonnull(bi);
    g_assert_nonnull(ci);
    g_assert(bi != b && ci != c && bi != ci);
    g_assert_null(object_class_dynamic_cast(a, TYPE_LC_IF));
    g_assert(object_class_dynamic_cast(c, TYPE_LC_A) == c);
    g_assert_null(object_class_dynamic_cast(a, TYPE_LC_C));
    g_assert(object_dynamic_cast(obj, TYPE_LC_IF) == obj);
    object_unref(obj);
    g_string_truncate(lc_log, 0);
}

/*
 * Iteration visits instance properties, then class properties from the
 * type's own class up to the root.
 */
static void test_property_iteration_order(void)
{
    Object *obj = object_new(TYPE_LC_C);
    ObjectPropertyIterator iter;
    ObjectProperty *prop;
    int inst = -1, val = -1, type = -1, n = 0;

    object_property_add(obj, "inst", "int", NULL, NULL, NULL, NULL, NULL);
    object_property_iter_init(&iter, obj);
    while ((prop = object_property_iter_next(&iter))) {
        if (!strcmp(prop->name, "inst")) {
            inst = n;
        } else if (!strcmp(prop->name, "val")) {
            val = n;
        } else if (!strcmp(prop->name, "type")) {
            type = n;
        }
        n++;
    }
    g_assert_cmpint(inst, >=, 0);
    g_assert_cmpint(inst, <, val);
    g_assert_cmpint(val, <, type);
    object_unref(obj);
    g_string_truncate(lc_log, 0);
}

static int lc_collect_child(Object *child, void *opaque)
{
    GPtrArray *names = opaque;

    const char *name = object_get_canonical_path_component(child);

    g_ptr_array_add(names, g_strdup(name));
    return 0;
}

/*
 * Children are visited in the order of a GHashTable of their names, and
 * so released when their parent is finalized.  Boards make that order
 * guest-visible, for example in the ACPI CEDT, which lists the CXL host
 * bridges in the order they are found.
 */
static void test_child_order(void)
{
    g_autoptr(GHashTable) replay =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_autoptr(GPtrArray) expected = g_ptr_array_new();
    g_autoptr(GPtrArray) visited = g_ptr_array_new_with_free_func(g_free);
    Object *parent = object_new(TYPE_LC_A);
    ObjectPropertyIterator iter;
    ObjectProperty *prop;
    GHashTableIter hiter;
    gpointer key;
    int i;

    for (i = 0; i < 24; i++) {
        g_autofree char *name = g_strdup_printf("child%d", i);
        Object *child = object_new(TYPE_LC_LEAF);

        object_property_add_child(parent, name, child);
        object_unref(child);
        g_hash_table_add(replay, g_steal_pointer(&name));
    }
    for (i = 3; i < 9; i++) {
        g_autofree char *name = g_strdup_printf("child%d", i);

        object_property_del(parent, name);
        g_hash_table_remove(replay, name);
    }

    g_hash_table_iter_init(&hiter, replay);
    while (g_hash_table_iter_next(&hiter, &key, NULL)) {
        g_ptr_array_add(expected, key);
    }
    g_assert_cmpuint(expected->len, ==, 18);

    object_child_foreach(parent, lc_collect_child, visited);
    g_assert_cmpuint(visited->len, ==, expected->len);
    for (i = 0; i < expected->len; i++) {
        g_assert_cmpstr(visited->pdata[i], ==, expected->pdata[i]);
    }

    /* The property iterator walks the same table first */
    object_property_iter_init(&iter, parent);
    for (i = 0; i < expected->len; i++) {
        prop = object_property_iter_next(&iter);
        g_assert_cmpstr(prop->name, ==, expected->pdata[i]);
    }

    object_unref(parent);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    lc_log = g_string_new(NULL);
    module_call_init(MODULE_INIT_QOM);
    type_register_static_array(lc_types, ARRAY_SIZE(lc_types));

    /* Must run first: it observes the lazy class initialization */
    g_test_add_func("/qom/lifecycle/class-init-order", test_class_init_order);
    g_test_add_func("/qom/lifecycle/instance-init-order",
                    test_instance_init_order);
    g_test_add_func("/qom/lifecycle/finalize-order", test_finalize_order);
    g_test_add_func("/qom/lifecycle/children-finalized-first",
                    test_children_finalized_first);
    g_test_add_func("/qom/lifecycle/unparent", test_unparent);
    g_test_add_func("/qom/lifecycle/class-property-release",
                    test_class_property_release);
    g_test_add_func("/qom/lifecycle/instance-property-release",
                    test_instance_property_release);
    g_test_add_func("/qom/lifecycle/property-shadowing",
                    test_property_shadowing);
    g_test_add_func("/qom/lifecycle/property-auto-index",
                    test_property_auto_index);
    g_test_add_func("/qom/lifecycle/link-refcount", test_link_refcount);
    g_test_add_func("/qom/lifecycle/interface-cast", test_interface_cast);
    g_test_add_func("/qom/lifecycle/property-iteration-order",
                    test_property_iteration_order);
    g_test_add_func("/qom/lifecycle/child-order", test_child_order);

    return g_test_run();
}
