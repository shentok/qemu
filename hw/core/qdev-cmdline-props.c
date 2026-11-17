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
} QdevCmdlineProps;

static GHashTable *qdev_cmdline_props;
static GSList *qdev_cmdline_props_order;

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

