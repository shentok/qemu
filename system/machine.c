/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Local experiment, not for upstream submission.
 *
 * C implementation of the machine ownership API used when QEMU is built
 * without the Rust QOM core.
 */

#include "qemu/osdep.h"
#include "qom/object.h"
#include "system/system.h"

Object *qemu_machine_create(ObjectClass *class)
{
    Object *machine = object_new_with_class(class);

    object_property_add_child(object_get_root(), "machine", machine);
    return machine;
}

void qemu_machine_destroy(void)
{
    /*
     * Match the original C lifetime: the machine reference is kept until
     * process exit.
     */
}
