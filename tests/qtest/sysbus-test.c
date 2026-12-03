/*
 * QTest testcase for the system bus and sysbus devices
 *
 * Runs on the aarch64 virt board, which has MMIO devices on the main system
 * bus and accepts a few dynamic sysbus devices on the command line.
 *
 * Local experiment, not for upstream submission.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include "libqtest.h"
#include "libqos/fw_cfg.h"

#define VIRT_FW_CFG_BASE 0x09020000

/* The lines of @text from the one starting with @start up to the next "dev:" */
static char *qtree_device(const char *text, const char *start)
{
    const char *p = strstr(text, start);
    const char *end;

    g_assert_nonnull(p);
    end = strstr(p + strlen(start), "dev: ");
    return g_strndup(p, end ? end - p : strlen(p));
}

/* "info qtree" without the carriage returns of the monitor */
static char *info_qtree(QTestState *qts)
{
    g_autofree char *out = qtest_hmp(qts, "info qtree");
    g_auto(GStrv) lines = g_strsplit(out, "\r", -1);

    return g_strjoinv("", lines);
}

static void test_qtree_mmio(void)
{
    QTestState *qts = qtest_init("-M virt -device sbsa-gwdt");
    g_autofree char *qtree = info_qtree(qts);
    g_autofree char *wdt = NULL;
    g_autofree char *pbus = NULL;
    g_autofree char *gicv2m = NULL;

    g_assert_nonnull(strstr(qtree, "bus: main-system-bus\n"
                                   "  type System\n"));

    wdt = qtree_device(qtree, "dev: sbsa-gwdt, id \"\"");
    g_assert_nonnull(strstr(wdt,
                            "    mmio 000000000f000000/0000000000001000\n"
                            "    mmio 000000000f001000/0000000000001000\n"));

    /* the platform bus region is not mapped by sysbus_mmio_map */
    pbus = qtree_device(qtree, "dev: platform-bus-device");
    g_assert_nonnull(strstr(pbus,
                            "    mmio ffffffffffffffff/0000000002000000\n"));

    gicv2m = qtree_device(qtree, "dev: arm-gicv2m");
    g_assert_nonnull(strstr(gicv2m,
                            "    mmio 0000000008020000/0000000000001000\n"));

    qtest_quit(qts);
}

static void test_dynamic_device(void)
{
    QTestState *qts = qtest_init("-M virt -device sbsa-gwdt,id=wdt");
    QDict *rsp;

    rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': {"
                    " 'path': '/machine/peripheral/wdt',"
                    " 'property': 'realized' } }");
    g_assert_true(qdict_get_bool(rsp, "return"));
    qobject_unref(rsp);

    rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': {"
                    " 'path': '/machine/peripheral/wdt',"
                    " 'property': 'parent_bus' } }");
    g_assert_cmpstr(qdict_get_str(rsp, "return"), ==,
                    "/machine/unattached/sysbus");
    qobject_unref(rsp);

    qtest_quit(qts);
}

static void test_not_hotpluggable(void)
{
    QTestState *qts = qtest_init("-M virt");
    QDict *rsp;

    /* plain sysbus devices are not user creatable */
    rsp = qtest_qmp(qts, "{ 'execute': 'device_add', 'arguments': {"
                    " 'driver': 'pl011' } }");
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"), ==,
                    "Parameter 'driver' expects a pluggable device type");
    qobject_unref(rsp);

    /* dynamic sysbus devices are, but only on the command line */
    rsp = qtest_qmp(qts, "{ 'execute': 'device_add', 'arguments': {"
                    " 'driver': 'sbsa-gwdt' } }");
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"), ==,
                    "Device 'sbsa-gwdt' does not support hotplugging");
    qobject_unref(rsp);

    qtest_quit(qts);
}

/* virt has the data register at offset 0 and a big endian selector at 8 */
static void virt_fw_cfg_select(QFWCFG *fw_cfg, uint16_t key)
{
    qtest_writew(fw_cfg->qts, fw_cfg->base + 8, bswap16(key));
}

static void virt_fw_cfg_read(QFWCFG *fw_cfg, void *data, size_t len)
{
    uint8_t *ptr = data;

    for (size_t i = 0; i < len; i++) {
        ptr[i] = qtest_readb(fw_cfg->qts, fw_cfg->base);
    }
}

/* sysbus devices name themselves after their first MMIO region in paths */
static void test_fw_dev_path(void)
{
    QTestState *qts = qtest_init("-M virt "
                                 "-drive if=none,id=d0,file=null-co://,"
                                 "format=raw "
                                 "-device virtio-blk-device,drive=d0,"
                                 "bootindex=1");
    QFWCFG fw_cfg = {
        .base = VIRT_FW_CFG_BASE,
        .qts = qts,
        .select = virt_fw_cfg_select,
        .read = virt_fw_cfg_read,
    };
    char buf[256] = { 0 };
    size_t len;

    len = qfw_cfg_get_file(&fw_cfg, "bootorder", buf, sizeof(buf) - 1);
    g_assert_cmpuint(len, >, 0);
    g_assert_cmpstr(buf, ==, "/virtio-mmio@000000000a003e00/disk@0,0");

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (!qtest_has_machine("virt")) {
        g_test_skip("No virt machine");
        return g_test_run();
    }

    qtest_add_func("/sysbus/qtree-mmio", test_qtree_mmio);
    if (qtest_has_device("sbsa-gwdt")) {
        qtest_add_func("/sysbus/dynamic-device", test_dynamic_device);
        qtest_add_func("/sysbus/not-hotpluggable", test_not_hotpluggable);
    }
    if (qtest_has_device("virtio-blk-device")) {
        qtest_add_func("/sysbus/fw-dev-path", test_fw_dev_path);
    }

    return g_test_run();
}
