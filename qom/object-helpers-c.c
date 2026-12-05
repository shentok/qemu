/*
 * QEMU Object Model: helpers built on the core API, C implementation
 *
 * Used when the QOM core is implemented in C.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/qmp/qerror.h"
#include "qemu/id.h"
#include "qobject/qdict.h"
#include "qom/object.h"
#include "qom/object_interfaces.h"
#include "qom/object-helpers-internal.h"

Object *object_new_with_props_helper(const char *typename,
                                     Object *parent,
                                     const char *id,
                                     void *props,
                                     bool (*set_props)(Object *obj, void *props,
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

bool object_initialize_child_with_props_helper(Object *parentobj,
                                               const char *propname,
                                               void *childobj,
                                               size_t size,
                                               const char *type,
                                               void *props,
                                               bool (*set_props)(Object *obj,
                                                                 void *props,
                                                                 Error **errp),
                                               Error **errp)
{
    bool ok = false;
    Object *obj;
    UserCreatable *uc;

    object_initialize(childobj, size, type);
    obj = OBJECT(childobj);

    if (!set_props(obj, props, errp)) {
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

Object *object_new_with_props_from_qdict_parentless(const char *typename,
                                                    const QDict *props,
                                                    Visitor *v,
                                                    Error **errp)
{
    struct ObjectNewQDictData data = { props, v };

    return object_new_with_props_helper(typename, NULL, NULL, &data,
                                        object_new_with_qdict_setter, errp);
}

void object_initialize_child_internal(Object *parent,
                                      const char *propname,
                                      void *child, size_t size,
                                      const char *type)
{
    object_initialize_child_with_props(parent, propname, child, size, type,
                                       &error_abort, NULL);
}
