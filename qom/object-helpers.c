/*
 * QEMU Object Model: helpers built on the core API
 *
 * Copyright IBM, Corp. 2011
 *
 * Authors:
 *  Anthony Liguori   <aliguori@us.ibm.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qom/compat-properties.h"
#include "qom/object.h"
#include "qom/object_interfaces.h"
#include "qemu/cutils.h"
#include "qapi/visitor.h"
#include "qapi/string-input-visitor.h"
#include "qapi/string-output-visitor.h"
#include "qapi/qobject-input-visitor.h"
#include "qapi/forward-visitor.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/qapi-builtin-visit.h"
#include "qapi/compat-policy.h"
#include "qobject/qdict.h"
#include "qemu/id.h"
#include "qapi/qmp/qerror.h"
#include "trace.h"
#include "qom/qom-qobject.h"
#include "qobject/qbool.h"
#include "qobject/qlist.h"
#include "qobject/qnull.h"
#include "qobject/qnum.h"
#include "qobject/qstring.h"
#include "qemu/error-report.h"

static inline bool object_property_is_child(ObjectProperty *prop)
{
    return strstart(prop->type, "child<", NULL);
}

bool object_apply_global_props(Object *obj, const GPtrArray *props,
                               Error **errp)
{
    int i;

    if (!props) {
        return true;
    }

    for (i = 0; i < props->len; i++) {
        GlobalProperty *p = g_ptr_array_index(props, i);
        Error *err = NULL;

        if (object_dynamic_cast(obj, p->driver) == NULL) {
            continue;
        }
        if (p->optional && !object_property_find(obj, p->property)) {
            continue;
        }
        p->used = true;
        if (!object_property_parse(obj, p->property, p->value, &err)) {
            error_prepend(&err, "can't apply global %s.%s=%s: ",
                          p->driver, p->property, p->value);
            /*
             * If errp != NULL, propagate error and return.
             * If errp == NULL, report a warning, but keep going
             * with the remaining globals.
             */
            if (errp) {
                error_propagate(errp, err);
                return false;
            } else {
                warn_report_err(err);
            }
        }
    }

    return true;
}

bool object_initialize_child_with_props(Object *parentobj,
                                        const char *propname,
                                        void *childobj, size_t size,
                                        const char *type,
                                        Error **errp, ...)
{
    va_list vargs;
    bool ok;

    va_start(vargs, errp);
    ok = object_initialize_child_with_propsv(parentobj, propname,
                                             childobj, size, type, errp,
                                             vargs);
    va_end(vargs);
    return ok;
}

bool object_initialize_child_with_propsv(Object *parentobj,
                                         const char *propname,
                                         void *childobj, size_t size,
                                         const char *type,
                                         Error **errp, va_list vargs)
{
    bool ok = false;
    Object *obj;
    UserCreatable *uc;

    object_initialize(childobj, size, type);
    obj = OBJECT(childobj);

    if (!object_set_propv(obj, vargs, errp)) {
        goto out;
    }

    object_property_add_child(parentobj, propname, obj);

    uc = (UserCreatable *)object_dynamic_cast(obj, TYPE_USER_CREATABLE);
    if (uc) {
        if (!user_creatable_complete(uc, errp)) {
            object_unparent(obj);
            goto out;
        }
    }

    ok = true;

out:
    /*
     * We want @obj's reference to be 1 on success, 0 on failure.
     * On success, it's 2: one taken by object_initialize(), and one
     * by object_property_add_child().
     * On failure in object_initialize() or earlier, it's 1.
     * On failure afterwards, it's also 1: object_unparent() releases
     * the reference taken by object_property_add_child().
     */
    object_unref(obj);
    return ok;
}

void object_initialize_child_internal(Object *parent,
                                      const char *propname,
                                      void *child, size_t size,
                                      const char *type)
{
    object_initialize_child_with_props(parent, propname, child, size, type,
                                       &error_abort, NULL);
}

Object *object_new_with_props(const char *typename,
                              Object *parent,
                              const char *id,
                              Error **errp,
                              ...)
{
    va_list vargs;
    Object *obj;

    assert(parent != NULL);
    assert(id != NULL);
    va_start(vargs, errp);
    obj = object_new_with_propv(typename, parent, id, vargs, errp);
    va_end(vargs);

    return obj;
}


static Object *
object_new_with_props_helper(const char *typename,
                             Object *parent,
                             const char *id,
                             void *props,
                             bool (set_props)(Object *obj, void *props,
                                              Error **errp),
                             Error **errp)
{
    ERRP_GUARD();
    Object *obj;
    ObjectClass *klass;
    UserCreatable *uc;

    assert((id != NULL && parent != NULL) ||
           (id == NULL && parent == NULL));

    if (id != NULL && !id_wellformed(id)) {
        error_setg(errp, QERR_INVALID_PARAMETER_VALUE, "id", "an identifier");
        error_append_hint(errp, "Identifiers consist of letters, digits, "
                          "'-', '.', '_', starting with a letter.\n");
        return NULL;
    }

    klass = module_object_class_by_name(typename);
    if (!klass) {
        error_setg(errp, "invalid object type: %s", typename);
        return NULL;
    }

    if (object_class_is_abstract(klass)) {
        error_setg(errp, "object type '%s' is abstract", typename);
        return NULL;
    }
    obj = object_new_with_class(klass);

    if (!set_props(obj, props, errp)) {
        goto error;
    }

    if (id != NULL) {
        object_property_try_add_child(parent, id, obj, errp);
        if (*errp) {
            goto error;
        }
    }

    uc = (UserCreatable *)object_dynamic_cast(obj, TYPE_USER_CREATABLE);
    if (uc) {
        if (!user_creatable_complete(uc, errp)) {
            if (id != NULL) {
                object_unparent(obj);
            }
            goto error;
        }
    }

    return obj;

 error:
    object_unref(obj);
    return NULL;
}

struct ObjectNewVargsData {
    va_list vargs;
};

static bool object_new_with_propv_setter(Object *obj,
                                         void *props,
                                         Error **errp)
{
    struct ObjectNewVargsData *data = props;
    return object_set_propv(obj, data->vargs, errp);
}

Object *object_new_with_propv(const char *typename,
                              Object *parent,
                              const char *id,
                              va_list vargs,
                              Error **errp)
{
    Object *obj;
    struct ObjectNewVargsData data;
    assert(parent != NULL);
    assert(id != NULL);
    va_copy(data.vargs, vargs);
    obj = object_new_with_props_helper(typename,
                                       parent,
                                       id,
                                       &data,
                                       object_new_with_propv_setter,
                                       errp);
    va_end(data.vargs);
    if (obj) {
        object_unref(obj);
    }
    return obj;
}

struct ObjectNewQDictData {
    const QDict *props;
    Visitor *v;
};

static bool object_new_with_qdict_setter(Object *obj,
                                         void *props,
                                         Error **errp)
{
    struct ObjectNewQDictData *data = props;
    return object_set_props_from_qdict(obj, data->props, data->v, errp);
}

Object *object_new_with_props_from_qdict(const char *typename,
                                         Object *parent,
                                         const char *id,
                                         const QDict *props,
                                         Visitor *v,
                                         Error **errp)
{
    struct ObjectNewQDictData data = { props, v };
    Object *obj;
    assert(parent != NULL);
    assert(id != NULL);
    obj = object_new_with_props_helper(typename,
                                       parent,
                                       id,
                                       &data,
                                       object_new_with_qdict_setter,
                                       errp);
    if (obj) {
        object_unref(obj);
    }
    return obj;
}

Object *object_new_with_props_parentless(const char *typename,
                                         Error **errp,
                                         ...)
{
    va_list vargs;
    Object *obj;

    va_start(vargs, errp);
    obj = object_new_with_propv_parentless(typename, vargs, errp);
    va_end(vargs);

    return obj;
}

Object *object_new_with_propv_parentless(const char *typename,
                                         va_list vargs,
                                         Error **errp)
{
    Object *ret;
    struct ObjectNewVargsData data;
    va_copy(data.vargs, vargs);
    ret = object_new_with_props_helper(typename, NULL, NULL, &data,
                                       object_new_with_propv_setter, errp);
    va_end(data.vargs);
    return ret;
}

Object *object_new_with_props_from_qdict_parentless(const char *typename,
                                                    const QDict *props,
                                                    Visitor *v,
                                                    Error **errp)
{
    struct ObjectNewQDictData data = { props, v };
    return object_new_with_props_helper(typename, NULL, NULL, &data,
                                        object_new_with_qdict_setter, errp);
}

bool object_set_props(Object *obj,
                      Error **errp,
                      ...)
{
    va_list vargs;
    bool ret;

    va_start(vargs, errp);
    ret = object_set_propv(obj, vargs, errp);
    va_end(vargs);

    return ret;
}


bool object_set_propv(Object *obj,
                      va_list vargs,
                      Error **errp)
{
    const char *propname;

    propname = va_arg(vargs, char *);
    while (propname != NULL) {
        const char *value = va_arg(vargs, char *);

        g_assert(value != NULL);
        if (!object_property_parse(obj, propname, value, errp)) {
            return false;
        }
        propname = va_arg(vargs, char *);
    }

    return true;
}

bool object_set_props_from_qdict(Object *obj, const QDict *qdict,
                                 Visitor *v, Error **errp)
{
    ERRP_GUARD();
    const QDictEntry *e;

    if (!visit_start_struct(v, NULL, NULL, 0, errp)) {
        return false;
    }
    for (e = qdict_first(qdict); e; e = qdict_next(qdict, e)) {
        if (!object_property_set(obj, e->key, v, errp)) {
            goto out;
        }
    }
    visit_check_struct(v, errp);
out:
    visit_end_struct(v, NULL);

    return *errp == NULL;
}

bool object_set_props_from_keyval(Object *obj, const QDict *qdict,
                                  bool from_json, Error **errp)
{
    bool ret;
    Visitor *v;
    if (from_json) {
        v = qobject_input_visitor_new(QOBJECT(qdict));
    } else {
        v = qobject_input_visitor_new_keyval(QOBJECT(qdict));
    }
    ret = object_set_props_from_qdict(obj, qdict, v, errp);
    visit_free(v);
    return ret;
}

bool object_property_set_str(Object *obj, const char *name,
                             const char *value, Error **errp)
{
    QString *qstr = qstring_from_str(value);
    bool ok = object_property_set_qobject(obj, name, QOBJECT(qstr), errp);

    qobject_unref(qstr);
    return ok;
}

char *object_property_get_str(Object *obj, const char *name,
                              Error **errp)
{
    QObject *ret = object_property_get_qobject(obj, name, errp);
    QString *qstring;
    char *retval;

    if (!ret) {
        return NULL;
    }
    qstring = qobject_to(QString, ret);
    if (!qstring) {
        error_setg(errp, "Invalid parameter type for '%s', expected: string",
                   name);
        retval = NULL;
    } else {
        retval = g_strdup(qstring_get_str(qstring));
    }

    qobject_unref(ret);
    return retval;
}

bool object_property_set_link(Object *obj, const char *name,
                              Object *value, Error **errp)
{
    g_autofree char *path = NULL;

    if (value) {
        path = object_get_canonical_path(value);
    }
    return object_property_set_str(obj, name, path ?: "", errp);
}

Object *object_property_get_link(Object *obj, const char *name,
                                 Error **errp)
{
    char *str = object_property_get_str(obj, name, errp);
    Object *target = NULL;

    if (str && *str) {
        target = object_resolve_path(str, NULL);
        if (!target) {
            error_set(errp, ERROR_CLASS_DEVICE_NOT_FOUND,
                      "Device '%s' not found", str);
        }
    }

    g_free(str);
    return target;
}

bool object_property_set_bool(Object *obj, const char *name,
                              bool value, Error **errp)
{
    QBool *qbool = qbool_from_bool(value);
    bool ok = object_property_set_qobject(obj, name, QOBJECT(qbool), errp);

    qobject_unref(qbool);
    return ok;
}

bool object_property_get_bool(Object *obj, const char *name,
                              Error **errp)
{
    QObject *ret = object_property_get_qobject(obj, name, errp);
    QBool *qbool;
    bool retval;

    if (!ret) {
        return false;
    }
    qbool = qobject_to(QBool, ret);
    if (!qbool) {
        error_setg(errp, "Invalid parameter type for '%s', expected: boolean",
                   name);
        retval = false;
    } else {
        retval = qbool_get_bool(qbool);
    }

    qobject_unref(ret);
    return retval;
}

bool object_property_set_int(Object *obj, const char *name,
                             int64_t value, Error **errp)
{
    QNum *qnum = qnum_from_int(value);
    bool ok = object_property_set_qobject(obj, name, QOBJECT(qnum), errp);

    qobject_unref(qnum);
    return ok;
}

int64_t object_property_get_int(Object *obj, const char *name,
                                Error **errp)
{
    QObject *ret = object_property_get_qobject(obj, name, errp);
    QNum *qnum;
    int64_t retval;

    if (!ret) {
        return -1;
    }

    qnum = qobject_to(QNum, ret);
    if (!qnum || !qnum_get_try_int(qnum, &retval)) {
        error_setg(errp, "Invalid parameter type for '%s', expected: int",
                   name);
        retval = -1;
    }

    qobject_unref(ret);
    return retval;
}

static void object_property_init_defval(Object *obj, ObjectProperty *prop)
{
    Visitor *v = qobject_input_visitor_new(prop->defval);

    assert(prop->set != NULL);
    prop->set(obj, v, prop->name, prop->opaque, &error_abort);

    visit_free(v);
}

static void object_property_set_default(ObjectProperty *prop, QObject *defval)
{
    assert(!prop->defval);
    assert(!prop->init);

    prop->defval = defval;
    prop->init = object_property_init_defval;
}

void object_property_set_default_bool(ObjectProperty *prop, bool value)
{
    object_property_set_default(prop, QOBJECT(qbool_from_bool(value)));
}

void object_property_set_default_str(ObjectProperty *prop, const char *value)
{
    object_property_set_default(prop, QOBJECT(qstring_from_str(value)));
}

void object_property_set_default_list(ObjectProperty *prop)
{
    object_property_set_default(prop, QOBJECT(qlist_new()));
}

void object_property_set_default_int(ObjectProperty *prop, int64_t value)
{
    object_property_set_default(prop, QOBJECT(qnum_from_int(value)));
}

void object_property_set_default_uint(ObjectProperty *prop, uint64_t value)
{
    object_property_set_default(prop, QOBJECT(qnum_from_uint(value)));
}

bool object_property_set_uint(Object *obj, const char *name,
                              uint64_t value, Error **errp)
{
    QNum *qnum = qnum_from_uint(value);
    bool ok = object_property_set_qobject(obj, name, QOBJECT(qnum), errp);

    qobject_unref(qnum);
    return ok;
}

uint64_t object_property_get_uint(Object *obj, const char *name,
                                  Error **errp)
{
    QObject *ret = object_property_get_qobject(obj, name, errp);
    QNum *qnum;
    uint64_t retval;

    if (!ret) {
        return 0;
    }
    qnum = qobject_to(QNum, ret);
    if (!qnum || !qnum_get_try_uint(qnum, &retval)) {
        error_setg(errp, "Invalid parameter type for '%s', expected: uint",
                   name);
        retval = 0;
    }

    qobject_unref(ret);
    return retval;
}

bool object_property_parse(Object *obj, const char *name,
                           const char *string, Error **errp)
{
    Visitor *v;
    bool ok;
    trace_object_property_parse(obj, object_get_typename(obj), name, string);
    v = string_input_visitor_new(string);
    ok = object_property_set(obj, name, v, errp);

    visit_free(v);
    return ok;
}

char *object_property_print(Object *obj, const char *name, bool human,
                            Error **errp)
{
    Visitor *v;
    char *string = NULL;

    v = string_output_visitor_new(human, &string);
    if (!object_property_get(obj, name, v, errp)) {
        goto out;
    }

    visit_complete(v, &string);

out:
    visit_free(v);
    return string;
}

Object *object_get_container(const char *name)
{
    Object *container;

    container = object_resolve_path_component(object_get_root(), name);
    assert(object_dynamic_cast(container, TYPE_CONTAINER));

    return container;
}

Object *object_get_objects_root(void)
{
    return object_get_container("objects");
}

Object *object_resolve_type_unambiguous(const char *typename, Error **errp)
{
    bool ambig = false;
    Object *o = object_resolve_path_type("", typename, &ambig);

    if (ambig) {
        error_setg(errp, "More than one object of type %s", typename);
        return NULL;
    }
    if (!o) {
        error_setg(errp, "No object found of type %s", typename);
        return NULL;
    }
    return o;
}

typedef struct StringProperty {
    char *(*get)(Object *, Error **);
    void (*set)(Object *, const char *, Error **);
} StringProperty;

static void property_get_str(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    StringProperty *prop = opaque;
    char *value;
    Error *err = NULL;

    value = prop->get(obj, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }

    visit_type_str(v, name, &value, errp);
    g_free(value);
}

static void property_set_str(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    StringProperty *prop = opaque;
    char *value;

    if (!visit_type_str(v, name, &value, errp)) {
        return;
    }

    prop->set(obj, value, errp);
    g_free(value);
}

static void property_release_data(Object *obj, const char *name,
                                  void *opaque)
{
    g_free(opaque);
}

ObjectProperty *
object_property_add_str(Object *obj, const char *name,
                        char *(*get)(Object *, Error **),
                        void (*set)(Object *, const char *, Error **))
{
    StringProperty *prop = g_malloc0(sizeof(*prop));

    prop->get = get;
    prop->set = set;

    return object_property_add(obj, name, "string", &str_type_info,
                               get ? property_get_str : NULL,
                               set ? property_set_str : NULL,
                               property_release_data,
                               prop);
}

ObjectProperty *
object_class_property_add_str(ObjectClass *klass, const char *name,
                                   char *(*get)(Object *, Error **),
                                   void (*set)(Object *, const char *,
                                               Error **))
{
    StringProperty *prop = g_malloc0(sizeof(*prop));

    prop->get = get;
    prop->set = set;

    return object_class_property_add(klass, name, "string", &str_type_info,
                                     get ? property_get_str : NULL,
                                     set ? property_set_str : NULL,
                                     NULL,
                                     prop);
}

typedef struct BoolProperty {
    bool (*get)(Object *, Error **);
    void (*set)(Object *, bool, Error **);
} BoolProperty;

static void property_get_bool(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    BoolProperty *prop = opaque;
    bool value;
    Error *err = NULL;

    value = prop->get(obj, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }

    visit_type_bool(v, name, &value, errp);
}

static void property_set_bool(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    BoolProperty *prop = opaque;
    bool value;

    if (!visit_type_bool(v, name, &value, errp)) {
        return;
    }

    prop->set(obj, value, errp);
}

ObjectProperty *
object_property_add_bool(Object *obj, const char *name,
                         bool (*get)(Object *, Error **),
                         void (*set)(Object *, bool, Error **))
{
    BoolProperty *prop = g_malloc0(sizeof(*prop));

    prop->get = get;
    prop->set = set;

    return object_property_add(obj, name, "bool", &bool_type_info,
                               get ? property_get_bool : NULL,
                               set ? property_set_bool : NULL,
                               property_release_data,
                               prop);
}

ObjectProperty *
object_class_property_add_bool(ObjectClass *klass, const char *name,
                                    bool (*get)(Object *, Error **),
                                    void (*set)(Object *, bool, Error **))
{
    BoolProperty *prop = g_malloc0(sizeof(*prop));

    prop->get = get;
    prop->set = set;

    return object_class_property_add(klass, name, "bool", &bool_type_info,
                                     get ? property_get_bool : NULL,
                                     set ? property_set_bool : NULL,
                                     NULL,
                                     prop);
}

typedef struct EnumProperty {
    const QAPITypeInfo *qapi_type;
    int (*get)(Object *, Error **);
    void (*set)(Object *, int, Error **);
} EnumProperty;

static void property_get_enum(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    EnumProperty *prop = opaque;
    int value;
    Error *err = NULL;

    value = prop->get(obj, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }

    visit_type_enum(v, name, &value, prop->qapi_type->lookup, errp);
}

static void property_set_enum(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    EnumProperty *prop = opaque;
    int value;

    if (!visit_type_enum(v, name, &value, prop->qapi_type->lookup, errp)) {
        return;
    }
    prop->set(obj, value, errp);
}

ObjectProperty *
object_property_add_enum(Object *obj, const char *name,
                         const char *typename,
                         const QAPITypeInfo *qapi_type,
                         int (*get)(Object *, Error **),
                         void (*set)(Object *, int, Error **))
{
    EnumProperty *prop = g_malloc(sizeof(*prop));

    prop->qapi_type = qapi_type;
    prop->get = get;
    prop->set = set;

    return object_property_add(obj, name, typename, qapi_type,
                               get ? property_get_enum : NULL,
                               set ? property_set_enum : NULL,
                               property_release_data,
                               prop);
}

ObjectProperty *
object_class_property_add_enum(ObjectClass *klass, const char *name,
                                    const char *typename,
                                    const QAPITypeInfo *qapi_type,
                                    int (*get)(Object *, Error **),
                                    void (*set)(Object *, int, Error **))
{
    EnumProperty *prop = g_malloc(sizeof(*prop));

    prop->qapi_type = qapi_type;
    prop->get = get;
    prop->set = set;

    return object_class_property_add(klass, name, typename, qapi_type,
                                     get ? property_get_enum : NULL,
                                     set ? property_set_enum : NULL,
                                     NULL,
                                     prop);
}

int object_property_get_enum(Object *obj, const char *name,
                             const QAPITypeInfo *type_info, Error **errp)
{
    char *str;
    int ret;
    ObjectProperty *prop = object_property_find_err(obj, name, errp);

    if (prop == NULL) {
        return -1;
    }

    if (prop->qapi_type != type_info) {
        error_setg(errp, "Property %s on %s is not '%s' enum type",
                   name, object_class_get_name(object_get_class(obj)),
                   type_info->name);
        return -1;
    }

    str = object_property_get_str(obj, name, errp);
    if (!str) {
        return -1;
    }

    assert(prop->qapi_type);
    ret = qapi_enum_parse(prop->qapi_type->lookup, str, -1, errp);
    g_free(str);

    return ret;
}


#define OBJECT_PROPERTY_SCALAR_GETTER(type, ctype) \
    static void property_get_##type##_ptr(Object *obj, Visitor *v, \
                                          const char *name, \
                                          void *opaque, Error **errp) \
    { \
        ctype value = *(ctype *)opaque; \
        visit_type_##type(v, name, &value, errp); \
    }


#define OBJECT_PROPERTY_SCALAR_SETTER(type, ctype) \
    static void property_set_##type##_ptr(Object *obj, Visitor *v, \
                                          const char *name, \
                                          void *opaque, Error **errp) \
    { \
        ctype *field = opaque; \
        ctype value; \
        \
        if (!visit_type_##type(v, name, &value, errp)) { \
            return; \
        } \
        \
        *field = value; \
    }


#define DEFINE_OBJECT_PROPERTY_SCALAR_METHODS(type, ctype) \
    OBJECT_PROPERTY_SCALAR_GETTER(type, ctype) \
    OBJECT_PROPERTY_SCALAR_SETTER(type, ctype)


DEFINE_OBJECT_PROPERTY_SCALAR_METHODS(uint8, uint8_t)
DEFINE_OBJECT_PROPERTY_SCALAR_METHODS(uint16, uint16_t)
DEFINE_OBJECT_PROPERTY_SCALAR_METHODS(uint32, uint32_t)
DEFINE_OBJECT_PROPERTY_SCALAR_METHODS(uint64, uint64_t)

#undef OBJECT_PROPERTY_SCALAR_GETTER
#undef OBJECT_PROPERTY_SCALAR_SETTER
#undef DEFINE_OBJECT_PROPERTY_SCALAR_METHODS


static void *object_class_prop_ptr(Object *obj, ptrdiff_t offset)
{
    void *ptr = obj;
    ptr += offset;

    return ptr;
}

#define OBJECT_CLASS_PROPERTY_SCALAR_GETTER(type, ctype) \
    static void property_class_get_##type##_ptr(Object *obj, Visitor *v, \
                                                const char *name, \
                                                void *opaque, Error **errp) \
    { \
        ctype value = *(ctype *)object_class_prop_ptr(obj, \
                                                        (ptrdiff_t)opaque); \
        visit_type_##type(v, name, &value, errp); \
    }

#define OBJECT_CLASS_PROPERTY_SCALAR_SETTER(type, ctype) \
    static void property_class_set_##type##_ptr(Object *obj, Visitor *v, \
                                                const char *name, \
                                                void *opaque, Error **errp) \
    { \
        ctype *field = (ctype *)object_class_prop_ptr(obj, \
                                                        (ptrdiff_t)opaque); \
        ctype value; \
        \
        if (!visit_type_##type(v, name, &value, errp)) { \
            return; \
        } \
        \
        *field = value; \
    }

#define DEFINE_OBJECT_CLASS_PROPERTY_SCALAR_METHODS(type, ctype) \
    OBJECT_CLASS_PROPERTY_SCALAR_GETTER(type, ctype) \
    OBJECT_CLASS_PROPERTY_SCALAR_SETTER(type, ctype)

DEFINE_OBJECT_CLASS_PROPERTY_SCALAR_METHODS(uint8, uint8_t)
DEFINE_OBJECT_CLASS_PROPERTY_SCALAR_METHODS(uint16, uint16_t)
DEFINE_OBJECT_CLASS_PROPERTY_SCALAR_METHODS(uint32, uint32_t)
DEFINE_OBJECT_CLASS_PROPERTY_SCALAR_METHODS(uint64, uint64_t)

#undef OBJECT_CLASS_PROPERTY_SCALAR_GETTER
#undef OBJECT_CLASS_PROPERTY_SCALAR_SETTER
#undef DEFINE_OBJECT_CLASS_PROPERTY_SCALAR_METHODS


static void property_class_get_bool_ptr(Object *obj, Visitor *v,
                                        const char *name,
                                        void *opaque, Error **errp)
{
    bool value = *(bool *)object_class_prop_ptr(obj, (ptrdiff_t)opaque);

    visit_type_bool(v, name, &value, errp);
}

static void property_class_set_bool_ptr(Object *obj, Visitor *v,
                                        const char *name,
                                        void *opaque, Error **errp)
{
    bool *field = (bool *)object_class_prop_ptr(obj, (ptrdiff_t)opaque);
    bool value;

    if (!visit_type_bool(v, name, &value, errp)) {
        return;
    }

    *field = value;
}

ObjectProperty *
object_class_property_add_bool_ptr(ObjectClass *klass, const char *name,
                                   ptrdiff_t offset,
                                   ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_class_get_bool_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_class_set_bool_ptr;
    }

    return object_class_property_add(klass, name, "bool", &bool_type_info,
                                     getter, setter, NULL, (void *)offset);
}

ObjectProperty *
object_property_add_uint8_ptr(Object *obj, const char *name,
                              const uint8_t *v,
                              ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_get_uint8_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_set_uint8_ptr;
    }

    return object_property_add(obj, name, "uint8", &uint8_type_info,
                               getter, setter, NULL, (void *)v);
}

ObjectProperty *
object_class_property_add_uint8_ptr(ObjectClass *klass, const char *name,
                                    ptrdiff_t offset,
                                    ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_class_get_uint8_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_class_set_uint8_ptr;
    }

    return object_class_property_add(klass, name, "uint8", &uint8_type_info,
                                     getter, setter, NULL, (void *)offset);
}

ObjectProperty *
object_class_static_property_add_uint8_ptr(ObjectClass *klass,
                                           const char *name,
                                           const uint8_t *v,
                                           ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_get_uint8_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_set_uint8_ptr;
    }

    return object_class_property_add(klass, name, "uint8", &uint8_type_info,
                                     getter, setter, NULL, (void *)v);
}

ObjectProperty *
object_property_add_uint16_ptr(Object *obj, const char *name,
                               const uint16_t *v,
                               ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_get_uint16_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_set_uint16_ptr;
    }

    return object_property_add(obj, name, "uint16", &uint16_type_info,
                               getter, setter, NULL, (void *)v);
}

ObjectProperty *
object_class_property_add_uint16_ptr(ObjectClass *klass, const char *name,
                                     ptrdiff_t offset,
                                     ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_class_get_uint16_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_class_set_uint16_ptr;
    }

    return object_class_property_add(klass, name, "uint16", &uint16_type_info,
                                     getter, setter, NULL, (void *)offset);
}

ObjectProperty *
object_class_static_property_add_uint16_ptr(ObjectClass *klass,
                                            const char *name,
                                            const uint16_t *v,
                                            ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_get_uint16_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_set_uint16_ptr;
    }

    return object_class_property_add(klass, name, "uint16", &uint16_type_info,
                                     getter, setter, NULL, (void *)v);
}

ObjectProperty *
object_property_add_uint32_ptr(Object *obj, const char *name,
                               const uint32_t *v,
                               ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_get_uint32_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_set_uint32_ptr;
    }

    return object_property_add(obj, name, "uint32", &uint32_type_info,
                               getter, setter, NULL, (void *)v);
}

ObjectProperty *
object_class_property_add_uint32_ptr(ObjectClass *klass, const char *name,
                                     ptrdiff_t offset,
                                     ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_class_get_uint32_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_class_set_uint32_ptr;
    }

    return object_class_property_add(klass, name, "uint32", &uint32_type_info,
                                     getter, setter, NULL, (void *)offset);
}

ObjectProperty *
object_class_static_property_add_uint32_ptr(ObjectClass *klass,
                                            const char *name,
                                            const uint32_t *v,
                                            ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_get_uint32_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_set_uint32_ptr;
    }

    return object_class_property_add(klass, name, "uint32", &uint32_type_info,
                                     getter, setter, NULL, (void *)v);
}

ObjectProperty *
object_property_add_uint64_ptr(Object *obj, const char *name,
                               const uint64_t *v,
                               ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_get_uint64_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_set_uint64_ptr;
    }

    return object_property_add(obj, name, "uint64", &uint64_type_info,
                               getter, setter, NULL, (void *)v);
}

ObjectProperty *
object_class_property_add_uint64_ptr(ObjectClass *klass, const char *name,
                                     ptrdiff_t offset,
                                     ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_class_get_uint64_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_class_set_uint64_ptr;
    }

    return object_class_property_add(klass, name, "uint64", &uint64_type_info,
                                     getter, setter, NULL, (void *)offset);
}

ObjectProperty *
object_class_static_property_add_uint64_ptr(ObjectClass *klass,
                                            const char *name,
                                            const uint64_t *v,
                                            ObjectPropertyFlags flags)
{
    ObjectPropertyAccessor *getter = NULL;
    ObjectPropertyAccessor *setter = NULL;

    if ((flags & OBJ_PROP_FLAG_READ) == OBJ_PROP_FLAG_READ) {
        getter = property_get_uint64_ptr;
    }

    if ((flags & OBJ_PROP_FLAG_WRITE) == OBJ_PROP_FLAG_WRITE) {
        setter = property_set_uint64_ptr;
    }

    return object_class_property_add(klass, name, "uint64", &uint64_type_info,
                                     getter, setter, NULL, (void *)v);
}

typedef struct {
    union {
        Object *target_obj; /* if !OBJ_PROP_ALIAS_CLASS */
        ptrdiff_t offset;   /* if OBJ_PROP_ALIAS_CLASS */
    };
    char *target_name;
    ObjectPropertyAliasFlags flags;
} AliasProperty;

static Object **
object_alias_get_targetp(Object *obj, AliasProperty *aprop)
{
    if (aprop->flags & OBJ_PROP_ALIAS_CLASS) {
        return (void *)obj + aprop->offset;
    } else {
        return &aprop->target_obj;
    }
}

static void property_get_alias(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    AliasProperty *prop = opaque;
    Object **target_obj = object_alias_get_targetp(obj, prop);

    if (*target_obj) {
        Visitor *alias_v = visitor_forward_field(v, prop->target_name, name);

        object_property_get(*target_obj, prop->target_name, alias_v, errp);
        visit_free(alias_v);
    } else {
        QNull *null = NULL;

        visit_type_null(v, NULL, &null, errp);
        qnull_unref(null);
    }
}

static void property_set_alias(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    AliasProperty *prop = opaque;
    Object **target_obj = object_alias_get_targetp(obj, prop);

    if (*target_obj) {
        Visitor *alias_v = visitor_forward_field(v, prop->target_name, name);

        object_property_set(*target_obj, prop->target_name, alias_v, errp);
        visit_free(alias_v);
    } else {
        error_setg(errp, "unable to resolve alias property target");
    }
}

static Object *property_resolve_alias(Object *obj, void *opaque,
                                      const char *part)
{
    AliasProperty *prop = opaque;
    Object **target_obj = object_alias_get_targetp(obj, prop);

    if (*target_obj) {
        return object_resolve_path_component(*target_obj, prop->target_name);
    } else {
        return NULL;
    }
}

static void property_release_alias(Object *obj, const char *name, void *opaque)
{
    AliasProperty *prop = opaque;

    if (!(prop->flags & OBJ_PROP_ALIAS_CLASS)) {
        g_free(prop->target_name);
        g_free(prop);
    } else {
        Object **target_obj = object_alias_get_targetp(obj, prop);

        if (*target_obj) {
            ObjectProperty *target_prop = object_property_find_err(*target_obj,
                                                           prop->target_name,
                                                           &error_abort);
            if (*target_obj != obj &&
                !object_property_is_child(target_prop)) {
                    object_unref(*target_obj);
            }
        }
    }
}

ObjectProperty *
object_property_add_alias(Object *obj, const char *name,
                          Object *target_obj, const char *target_name)
{
    AliasProperty *prop;
    ObjectProperty *op;
    ObjectProperty *target_prop;
    g_autofree char *prop_type = NULL;

    target_prop = object_property_find_err(target_obj, target_name,
                                           &error_abort);

    if (object_property_is_child(target_prop)) {
        prop_type = g_strdup_printf("link%s",
                                    target_prop->type + strlen("child"));
    } else {
        prop_type = g_strdup(target_prop->type);
    }

    prop = g_malloc(sizeof(*prop));
    prop->target_obj = target_obj;
    prop->target_name = g_strdup(target_name);
    prop->flags = 0;

    op = object_property_add(obj, name, prop_type,
                             target_prop->qapi_type,
                             property_get_alias,
                             property_set_alias,
                             property_release_alias,
                             prop);
    op->resolve = property_resolve_alias;
    if (target_prop->defval) {
        op->defval = qobject_ref(target_prop->defval);
    }

    object_property_set_description(obj, op->name,
                                    target_prop->description);
    return op;
}

ObjectProperty *
object_class_property_add_alias(ObjectClass *klass, const char *name,
                                ptrdiff_t offset,
                                const char *target_type,
                                const char *target_name)
{
    AliasProperty *prop;
    ObjectProperty *op;
    ObjectProperty *target_prop;
    ObjectClass *target_class;
    g_autofree char *prop_type = NULL;

    target_class = object_class_by_name(target_type);
    assert(target_class);
    target_prop = object_class_property_find(target_class, target_name);
    assert(target_prop);

    if (object_property_is_child(target_prop)) {
        prop_type = g_strdup_printf("link%s",
                                    target_prop->type + strlen("child"));
    } else {
        prop_type = g_strdup(target_prop->type);
    }

    prop = g_malloc(sizeof(*prop));
    prop->offset = offset;
    prop->target_name = g_strdup(target_name);
    prop->flags = OBJ_PROP_ALIAS_CLASS;

    op = object_class_property_add(klass, name, prop_type,
                                   target_prop->qapi_type,
                                   property_get_alias,
                                   property_set_alias,
                                   property_release_alias,
                                   prop);
    op->resolve = property_resolve_alias;
    if (target_prop->defval) {
        op->defval = qobject_ref(target_prop->defval);
    }

    object_class_property_set_description(klass, op->name,
                                          target_prop->description);
    return op;
}

void object_property_set_alias(Object *obj, const char *name,
                               Object *target_obj)
{
    AliasProperty *prop;
    ObjectProperty *op, *target_prop;
    Object **target_objp;

    op = object_property_find_err(obj, name, &error_abort);
    prop = op->opaque;
    assert(prop->flags & OBJ_PROP_ALIAS_CLASS);

    target_objp = object_alias_get_targetp(obj, prop);
    if (*target_objp) {
        target_prop = object_property_find_err(*target_objp, prop->target_name,
                                               &error_abort);
        if (*target_objp != obj && !object_property_is_child(target_prop)) {
            object_unref(*target_objp);
        }
    }
    *target_objp = target_obj;
    if (*target_objp) {
        target_prop = object_property_find_err(*target_objp, prop->target_name,
                                               &error_abort);
        if (*target_objp != obj && !object_property_is_child(target_prop)) {
            object_ref(*target_objp);
        }
    }
}

bool object_class_check_security(ObjectClass *klass, Error **errp)
{
    return compat_policy_security_ok(&compat_policy,
                                     object_class_is_secure(klass),
                                     object_class_get_name(klass),
                                     errp);
}
