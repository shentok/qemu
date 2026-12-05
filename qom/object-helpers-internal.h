/*
 * QEMU Object Model: internal helpers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QOM_OBJECT_HELPERS_INTERNAL_H
#define QOM_OBJECT_HELPERS_INTERNAL_H

#include "qom/object.h"

Object *object_new_with_props_helper(const char *typename,
                                     Object *parent,
                                     const char *id,
                                     void *props,
                                     bool (*set_props)(Object *obj, void *props,
                                                       Error **errp),
                                     Error **errp);

bool object_initialize_child_with_props_helper(Object *parentobj,
                                               const char *propname,
                                               void *childobj,
                                               size_t size,
                                               const char *type,
                                               void *props,
                                               bool (*set_props)(Object *obj,
                                                                 void *props,
                                                                 Error **errp),
                                               Error **errp);

#endif
