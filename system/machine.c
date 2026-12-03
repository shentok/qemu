/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Local experiment, not for upstream submission.
 *
 * C implementation of the machine ownership API used when QEMU is built
 * without the Rust QOM core.
 */

#include "qemu/osdep.h"
#include "exec/page-vary.h"
#include "hw/core/boards.h"
#include "hw/core/qdev.h"
#include "qom/object.h"
#include "system/memory-internal.h"
#include "system/system.h"

MachineState *current_machine;

static void qemu_create_machine_containers(Object *machine)
{
    static const char *const containers[] = {
        "unattached",
        "peripheral",
        "peripheral-anon",
    };

    for (unsigned i = 0; i < ARRAY_SIZE(containers); i++) {
        object_property_add_new_container(machine, containers[i]);
    }
}

Object *qemu_machine_create(ObjectClass *class, int minimum_page_bits)
{
    Object *machine = object_new_with_class(class);

    current_machine = MACHINE(machine);
    object_property_add_child(object_get_root(), "machine", machine);
    qemu_create_machine_containers(machine);
    object_property_add_child(machine_get_container("unattached"),
                              "sysbus", OBJECT(sysbus_get_default()));

    if (minimum_page_bits) {
        if (!set_preferred_target_page_bits(minimum_page_bits)) {
            /* This would be a board error: specifying a minimum smaller than
             * a target's compile-time fixed setting.
             */
            g_assert_not_reached();
        }
    }

    machine_memory_init();

    return machine;
}

void qemu_machine_destroy(void)
{
    /*
     * Match the original C lifetime: the machine reference is kept until
     * process exit.
     */
}
