/*
 * Properties for devices that the machine creates itself, set from the
 * command line with "-object id=<name>,<property>=<value>".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qobject/qdict.h"
#include "qobject/qnum.h"
#include "qobject/qstring.h"
#include "qobject/qbool.h"

typedef struct QdevCmdlineProps {
    /* Name the device is addressed with, derived from its device tree node */
    char *name;
    /* Property values, normalised to strings */
    QDict *props;
    /* Device tree paths of the devices these properties were applied to */
    GPtrArray *applied;
} QdevCmdlineProps;

static GHashTable *qdev_cmdline_props;
static GSList *qdev_cmdline_props_order;
/* Device tree path of every device that the machine created from a tree */
static GHashTable *qdev_cmdline_props_devices;

static GHashTable *qdev_cmdline_props_table(void)
{
    if (!qdev_cmdline_props) {
        qdev_cmdline_props = g_hash_table_new(g_str_hash, g_str_equal);
    }
    return qdev_cmdline_props;
}

char *qdev_cmdline_props_sanitize(const char *name)
{
    char *sanitized = g_strdup(name);
    char *p;

    /*
     * Device tree node names and paths contain characters that are not
     * allowed in QEMU object names, most prominently '@' and '/'.  Map
     * them all to '.', which is, so that a name can still be recognized
     * in its sanitized form.
     */
    for (p = sanitized; *p; p++) {
        if (!g_ascii_isalnum(*p) && *p != '.' && *p != '_' && *p != '-') {
            *p = '.';
        }
    }
    return sanitized;
}

static QObject *qdev_cmdline_props_value(QObject *value)
{
    switch (qobject_type(value)) {
    case QTYPE_QSTRING:
        return qobject_ref(value);
    case QTYPE_QNUM: {
        QNum *qnum = qobject_to(QNum, value);
        int64_t ival;
        char buf[32];

        if (qnum_get_try_int(qnum, &ival)) {
            return QOBJECT(qstring_from_str(
                               g_strdup_printf("%" PRId64, ival)));
        }
        snprintf(buf, sizeof(buf), "%.17g", qnum_get_double(qnum));
        return QOBJECT(qstring_from_str(g_strdup(buf)));
    }
    case QTYPE_QBOOL:
        return QOBJECT(qstring_from_str(
                           qbool_get_bool(qobject_to(QBool, value)) ?
                           "on" : "off"));
    default:
        return NULL;
    }
}

/*
 * Parse "id=NAME,PROPERTY=VALUE,...".  Neither option parser can be used
 * here: they reject names that contain characters which a device tree
 * node name is made of, such as '@' and '.'.
 *
 * Only an argument that starts with "id=" is a property, so that no
 * existing way of creating an object can be mistaken for one.
 */
bool qdev_cmdline_props_add_str(const char *str)
{
    QDict *qdict;
    const char *p = str;

    if (strncmp(str, "id=", 3)) {
        return false;
    }

    qdict = qdict_new();
    while (*p) {
        const char *eq = strchr(p, '=');
        const char *comma;
        char *key;

        if (!eq) {
            qobject_unref(qdict);
            return false;
        }
        comma = strchr(eq + 1, ',');
        key = g_strndup(p, eq - p);
        qdict_put_str(qdict, key, comma ? g_strndup(eq + 1, comma - eq - 1)
                                        : g_strdup(eq + 1));
        g_free(key);
        p = comma ? comma + 1 : eq + strlen(eq);
    }

    qdev_cmdline_props_add(qdict);
    qobject_unref(qdict);
    return true;
}

void qdev_cmdline_props_add(QDict *qdict)
{
    const char *id = qdict_get_try_str(qdict, "id");
    const QDictEntry *entry;
    QdevCmdlineProps *props;
    char *sanitized;
    GHashTable *table;

    if (!id) {
        error_report("'-object' requires an 'id'");
        exit(1);
    }

    sanitized = qdev_cmdline_props_sanitize(id);
    if (!strpbrk(sanitized, "abcdefghijklmnopqrstuvwxyz"
                             "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                             "0123456789")) {
        error_report("'id' must contain at least one alphanumeric character");
        exit(1);
    }

    table = qdev_cmdline_props_table();
    props = g_hash_table_lookup(table, sanitized);
    if (!props) {
        props = g_new0(QdevCmdlineProps, 1);
        props->name = sanitized;
        props->props = qdict_new();
        props->applied = g_ptr_array_new_with_free_func(g_free);
        g_hash_table_insert(table, props->name, props);
        qdev_cmdline_props_order = g_slist_append(qdev_cmdline_props_order,
                                                  props);
    } else {
        g_free(sanitized);
    }

    for (entry = qdict_first(qdict); entry; entry = qdict_next(qdict, entry)) {
        const char *key = qdict_entry_key(entry);
        QObject *value;

        if (!strcmp(key, "id") || !strcmp(key, "qom-type")) {
            continue;
        }
        value = qdev_cmdline_props_value(qdict_entry_value(entry));
        if (!value) {
            error_report("'%s' must be a string, a number or a boolean", key);
            exit(1);
        }
        qdict_put_obj(props->props, key, value);
    }
    if (qdict_size(props->props) == 0) {
        error_report("no properties to set for '%s'", id);
        exit(1);
    }
}

/*
 * Does @name address @path?  A device is named either by its full node
 * path or by any suffix of it that starts at a component boundary, so
 * that "i2c.3100" reaches the same device as "soc.fffe00000.i2c.3100".
 */
static bool qdev_cmdline_props_name_matches(const char *name,
                                            const char *path)
{
    size_t name_len = strlen(name);
    size_t path_len = strlen(path);

    if (name_len > path_len) {
        return false;
    }
    if (!strcmp(name, path)) {
        return true;
    }
    return !strcmp(path + path_len - name_len, name) &&
           path[path_len - name_len - 1] == '.';
}

void qdev_cmdline_props_register(DeviceState *dev, const char *node_path)
{
    char *path;

    if (!qdev_cmdline_props) {
        return;
    }

    path = qdev_cmdline_props_sanitize(*node_path == '/' ? node_path + 1
                                                        : node_path);
    if (!qdev_cmdline_props_devices) {
        qdev_cmdline_props_devices = g_hash_table_new_full(NULL, NULL, NULL,
                                                          g_free);
    }
    g_hash_table_insert(qdev_cmdline_props_devices, dev, path);
}

static void qdev_cmdline_props_apply(QdevCmdlineProps *props, DeviceState *dev,
                                     const char *path)
{
    const QDictEntry *entry;

    if (props->applied->len) {
        error_report("'-object id=%s' matches more than one device: %s, %s",
                     props->name, (const char *)props->applied->pdata[0],
                     path);
        exit(1);
    }

    for (entry = qdict_first(props->props); entry;
         entry = qdict_next(props->props, entry)) {
        const char *value;
        Error *local_err = NULL;

        value = qstring_get_str(qobject_to(QString,
                                           qdict_entry_value(entry)));
        object_property_parse(OBJECT(dev), qdict_entry_key(entry), value,
                              &local_err);
        if (local_err) {
            error_reportf_err(local_err, "-object id=%s: ", props->name);
            exit(1);
        }
    }

    g_ptr_array_add(props->applied, g_strdup(path));
}

void qdev_apply_cmdline_props(DeviceState *dev)
{
    const char *path;
    GSList *matches = NULL, *l;

    if (!qdev_cmdline_props || (!dev->id && !qdev_cmdline_props_devices)) {
        return;
    }

    path = qdev_cmdline_props_devices ?
           g_hash_table_lookup(qdev_cmdline_props_devices, dev) : NULL;

    for (l = qdev_cmdline_props_order; l; l = l->next) {
        QdevCmdlineProps *props = l->data;

        if ((dev->id && !strcmp(props->name, dev->id)) ||
            (path && qdev_cmdline_props_name_matches(props->name, path))) {
            matches = g_slist_append(matches, props);
        }
    }

    if (matches && matches->next) {
        GString *names = g_string_new(NULL);

        for (l = matches; l; l = l->next) {
            if (names->len) {
                g_string_append(names, ", ");
            }
            g_string_append_printf(names, "'%s'",
                                   ((QdevCmdlineProps *)l->data)->name);
        }
        error_report("%s: more than one -object matches this device: %s",
                     path ? path : dev->id, names->str);
        g_string_free(names, true);
        exit(1);
    }

    if (matches) {
        qdev_cmdline_props_apply(matches->data, dev, path ? path : dev->id);
    }
    g_slist_free(matches);
}

static gint qdev_cmdline_props_cmp(gconstpointer a, gconstpointer b)
{
    return strcmp(*(const char * const *)a, *(const char * const *)b);
}

void qdev_cmdline_props_finish(void)
{
    GSList *l;
    GList *values, *k;
    GPtrArray *known;
    size_t i;
    bool failed = false;

    for (l = qdev_cmdline_props_order; l; l = l->next) {
        QdevCmdlineProps *props = l->data;

        if (props->applied->len) {
            continue;
        }
        error_report("'-object id=%s': no such device", props->name);
        failed = true;
    }

    if (!failed) {
        return;
    }

    values = qdev_cmdline_props_devices ?
             g_hash_table_get_values(qdev_cmdline_props_devices) : NULL;
    if (values) {
        known = g_ptr_array_new();

        for (k = values; k; k = k->next) {
            g_ptr_array_add(known, k->data);
        }
        g_list_free(values);
        g_ptr_array_sort(known, qdev_cmdline_props_cmp);
        error_report("devices created from the device tree are:");
        for (i = 0; i < known->len; i++) {
            error_report("  %s", (const char *)known->pdata[i]);
        }
        g_ptr_array_free(known, true);
    } else {
        error_report("the machine did not create any devices from a "
                     "device tree");
    }
    exit(1);
}
