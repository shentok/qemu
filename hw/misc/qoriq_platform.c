/*
 * QorIQ platform interface
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev.h"
#include "hw/misc/qoriq.h"

static QorIQPlatformClass *qoriq_platform_class(Object **obj)
{
    *obj = qdev_get_machine();

    return (QorIQPlatformClass *)
        object_class_dynamic_cast(object_get_class(*obj), TYPE_QORIQ_PLATFORM);
}

uint32_t qoriq_platform_get_pvr(void)
{
    Object *obj;
    QorIQPlatformClass *k = qoriq_platform_class(&obj);

    return k && k->get_pvr ? k->get_pvr(obj) : 0;
}

uint32_t qoriq_platform_get_svr(void)
{
    Object *obj;
    QorIQPlatformClass *k = qoriq_platform_class(&obj);

    return k && k->get_svr ? k->get_svr(obj) : 0;
}

void qoriq_platform_set_svr(uint32_t svr)
{
    Object *obj;
    QorIQPlatformClass *k = qoriq_platform_class(&obj);

    if (k && k->set_svr) {
        k->set_svr(obj, svr);
    }
}

void qoriq_platform_set_timer_freq(uint64_t hz)
{
    Object *obj;
    QorIQPlatformClass *k = qoriq_platform_class(&obj);

    if (k && k->set_timer_freq) {
        k->set_timer_freq(obj, hz);
    }
}

void qoriq_platform_hold_timers(uint32_t cpu_mask)
{
    Object *obj;
    QorIQPlatformClass *k = qoriq_platform_class(&obj);

    if (k && k->hold_timers) {
        k->hold_timers(obj, cpu_mask);
    }
}

void qoriq_platform_release_core(CPUState *cs, uint32_t pir)
{
    Object *obj;
    QorIQPlatformClass *k = qoriq_platform_class(&obj);

    if (k && k->release_core) {
        k->release_core(obj, cs, pir);
    }
}

static const TypeInfo types[] = {
    {
        .name       = TYPE_QORIQ_PLATFORM,
        .parent     = TYPE_INTERFACE,
        .class_size = sizeof(QorIQPlatformClass),
    },
};

DEFINE_TYPES(types)
