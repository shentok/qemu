/*
 * QTest testcase for the SD card and eMMC models
 *
 * The cards sit on the SDHCI of the kudo-bmc board, or behind ssi-sd on the
 * SPI bus of the Stellaris lm3s6965evb board.
 *
 * The migration tests take the source and destination binaries from
 * QTEST_QEMU_BINARY_SRC and QTEST_QEMU_BINARY_DST, if set, so that two
 * builds of the card can be checked against each other.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include "libqtest.h"
#include "libqos/sdhci-cmd.h"

#define SDHCI_BASE          0xF0842000      /* kudo-bmc MMC controller */
#define SDHC_NORINTSTS      0x30
#define SDHC_ERRINTSTSEN    0x36
#define SDHC_EIS_CMDTIMEOUT (1u << 16)      /* in the 32-bit NORINTSTS read */

#define RSP_NONE            0
#define RSP_136             1
#define RSP_48              2
#define RSP_48_BUSY         3

#define R1_CURRENT_STATE(r) (((r) >> 9) & 0xf)
#define R1_ADDRESS_ERROR    (1u << 30)
#define R1_CARD_IS_LOCKED   (1u << 25)
#define R1_SWITCH_ERROR     (1u << 7)

enum {
    STATE_TRANSFER = 4,
    STATE_SENDING = 5,
};

typedef struct Card {
    QTestState *qts;
    char *image;
    char *args;         /* the command line, for a migration destination */
    uint16_t rca;
} Card;

static uint8_t image_byte(size_t offset)
{
    return offset * 7 + offset / 512;
}

/* A raw image filled with image_byte() */
static char *make_image(size_t size)
{
    g_autofree uint8_t *buf = g_malloc(size);
    char *path;
    int fd = g_file_open_tmp("sdcard-test-XXXXXX", &path, NULL);

    g_assert(fd >= 0);
    for (size_t i = 0; i < size; i++) {
        buf[i] = image_byte(i);
    }
    g_assert_cmpint(write(fd, buf, size), ==, size);
    close(fd);
    return path;
}

static void sdhci_init(QTestState *qts)
{
    qtest_writeb(qts, SDHCI_BASE + SDHC_SWRST, SDHC_RESET_ALL);
    qtest_writew(qts, SDHCI_BASE + SDHC_CLKCON,
                 SDHC_CLOCK_SDCLK_EN | SDHC_CLOCK_INT_STABLE |
                 SDHC_CLOCK_INT_EN);
    /* Report missing responses */
    qtest_writew(qts, SDHCI_BASE + SDHC_ERRINTSTSEN, 1);
}

/* Start a machine with @dev (with its properties) on the SDHCI */
static void card_start(Card *c, const char *dev, size_t size,
                       const char *extra)
{
    c->image = make_image(size);
    c->args = g_strdup_printf("-machine kudo-bmc "
                              "-device %s,drive=card0 "
                              "-drive id=card0,if=none,file=%s,format=raw,"
                              "auto-read-only=off,file.locking=off %s",
                              dev, c->image, extra ? extra : "");
    c->qts = qtest_init_ext("QTEST_QEMU_BINARY_SRC", c->args, NULL, true);
    c->rca = 0;
    sdhci_init(c->qts);
}

static void card_stop(Card *c)
{
    qtest_quit(c->qts);
    unlink(c->image);
    g_free(c->image);
    g_free(c->args);
}

/* Send a command; returns whether the card responded */
static bool card_cmd(Card *c, uint8_t cmd, uint32_t arg, uint16_t rsp,
                     uint32_t *resp)
{
    bool responded;

    sdhci_cmd_regs(c->qts, SDHCI_BASE, 0, 0, arg, 0, (cmd << 8) | rsp);
    responded = !(qtest_readl(c->qts, SDHCI_BASE + SDHC_NORINTSTS) &
                  SDHC_EIS_CMDTIMEOUT);
    if (resp) {
        *resp = qtest_readl(c->qts, SDHCI_BASE + SDHC_RSPREG0);
    }
    return responded;
}

/* eMMC identification, up to stand-by state */
static void emmc_identify(Card *c)
{
    card_cmd(c, 0, 0, RSP_NONE, NULL);
    g_assert(card_cmd(c, 1, 0x40ff8080, RSP_48, NULL));
    g_assert(card_cmd(c, 2, 0, RSP_136, NULL));
    c->rca = 2;
    g_assert(card_cmd(c, 3, c->rca << 16, RSP_48, NULL));
}

/* CMD0 to a sleeping eMMC */
static void test_emmc_sleep_reset(void)
{
    Card c;

    card_start(&c, "emmc", 1 * MiB, NULL);
    emmc_identify(&c);
    g_assert(card_cmd(&c, 5, c.rca << 16 | 1 << 15, RSP_48_BUSY, NULL));
    card_cmd(&c, 0, 0, RSP_NONE, NULL);
    g_assert(card_cmd(&c, 1, 0x40ff8080, RSP_48, NULL));
    card_stop(&c);
}

static uint32_t card_status(Card *c)
{
    uint32_t status;

    g_assert(card_cmd(c, 13, c->rca << 16, RSP_48, &status));
    return status;
}

static void card_select(Card *c)
{
    g_assert(card_cmd(c, 7, c->rca << 16, RSP_48_BUSY, NULL));
}

/* SLEEP/AWAKE (CMD5) wakes a sleeping eMMC up */
static void test_emmc_sleep_awake(void)
{
    Card c;

    card_start(&c, "emmc", 1 * MiB, NULL);
    emmc_identify(&c);
    g_assert(card_cmd(&c, 5, c.rca << 16 | 1 << 15, RSP_48_BUSY, NULL));
    g_assert(card_cmd(&c, 5, c.rca << 16, RSP_48_BUSY, NULL));
    card_select(&c);
    g_assert_cmpuint(R1_CURRENT_STATE(card_status(&c)), ==, STATE_TRANSFER);
    card_stop(&c);
}

/* SEND_IF_COND accepts a single voltage supplied bit, even bit 31 */
static void test_sd_send_if_cond(void)
{
    Card c;
    uint32_t r7;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    card_cmd(&c, 0, 0, RSP_NONE, NULL);
    g_assert(card_cmd(&c, 8, 0x80000000, RSP_48, &r7));
    g_assert_cmphex(r7, ==, 0x80000000);
    card_stop(&c);
}

/* SD identification, up to stand-by state */
static void sd_identify(Card *c)
{
    uint32_t r6;

    card_cmd(c, 0, 0, RSP_NONE, NULL);
    g_assert(card_cmd(c, 55, 0, RSP_48, NULL));
    g_assert(card_cmd(c, 41, 0x00ff8000, RSP_48, NULL));
    g_assert(card_cmd(c, 2, 0, RSP_136, NULL));
    g_assert(card_cmd(c, 3, 0, RSP_48, &r6));
    c->rca = r6 >> 16;
}

/* Write @blkcnt blocks of @blksize bytes with a data command */
static void card_write(Card *c, uint8_t cmd, uint32_t arg, const void *buf,
                       uint16_t blksize, uint16_t blkcnt)
{
    const uint8_t *p = buf;
    uint16_t trnmod = SDHC_TRNS_WRITE;

    if (blkcnt > 1) {
        trnmod |= SDHC_TRNS_MULTI | SDHC_TRNS_BLK_CNT_EN;
    }
    sdhci_cmd_regs(c->qts, SDHCI_BASE, blksize, blkcnt, arg, trnmod,
                   (cmd << 8) | RSP_48 | SDHC_CMD_DATA_PRESENT);
    for (size_t i = 0; i < blksize * blkcnt; i += 4) {
        qtest_writel(c->qts, SDHCI_BASE + SDHC_BDATA, ldl_le_p(p + i));
    }
}

static void assert_image_unchanged(Card *c, size_t offset, size_t len)
{
    g_autofree char *data = NULL;
    size_t size;

    g_assert(g_file_get_contents(c->image, &data, &size, NULL));
    for (size_t i = offset; i < offset + len; i++) {
        g_assert_cmphex((uint8_t)data[i], ==, image_byte(i));
    }
}

/* CSD from the 136-bit response registers; CRC7 left out */
static void card_read_csd(Card *c, uint8_t *csd)
{
    uint32_t rsp[4];

    g_assert(card_cmd(c, 9, c->rca << 16, RSP_136, NULL));
    for (int i = 0; i < 4; i++) {
        rsp[i] = qtest_readl(c->qts, SDHCI_BASE + SDHC_RSPREG0 + 4 * i);
    }
    stl_be_p(csd + 11, rsp[0]);
    stl_be_p(csd + 7, rsp[1]);
    stl_be_p(csd + 3, rsp[2]);
    csd[0] = rsp[3] >> 16;
    csd[1] = rsp[3] >> 8;
    csd[2] = rsp[3];
    csd[15] = 1;
}

/* No data reaches write protected blocks */
static void test_sd_write_protect(void)
{
    Card c;
    uint8_t buf[1024];
    uint8_t csd[16];

    memset(buf, 0xa5, sizeof(buf));
    card_start(&c, "sd-card", 1 * MiB, NULL);
    sd_identify(&c);
    card_read_csd(&c, csd);
    card_select(&c);

    /* Write protect group 0 */
    g_assert(card_cmd(&c, 28, 0, RSP_48_BUSY, NULL));
    card_write(&c, 24, 0, buf, 512, 1);
    assert_image_unchanged(&c, 0, 512);
    card_write(&c, 25, 0, buf, 512, 2);
    g_assert(card_cmd(&c, 12, 0, RSP_NONE, NULL));
    assert_image_unchanged(&c, 0, 1024);
    g_assert(card_cmd(&c, 29, 0, RSP_48_BUSY, NULL));

    /* Temporary write protection of the whole card */
    csd[14] |= 0x10;
    card_write(&c, 27, 0, csd, 16, 1);
    card_write(&c, 24, 0, buf, 512, 1);
    assert_image_unchanged(&c, 0, 512);
    card_write(&c, 25, 0, buf, 512, 2);
    g_assert(card_cmd(&c, 12, 0, RSP_NONE, NULL));
    assert_image_unchanged(&c, 0, 1024);
    card_stop(&c);
}

/* Start a read data command of @blkcnt blocks of @blksize bytes */
static void card_read_start(Card *c, uint8_t cmd, uint32_t arg,
                            uint16_t blksize, uint16_t blkcnt)
{
    uint16_t trnmod = SDHC_TRNS_READ;

    if (blkcnt > 1) {
        trnmod |= SDHC_TRNS_MULTI | SDHC_TRNS_BLK_CNT_EN;
    }
    sdhci_cmd_regs(c->qts, SDHCI_BASE, blksize, blkcnt, arg, trnmod,
                   (cmd << 8) | RSP_48 | SDHC_CMD_DATA_PRESENT);
}

static void card_read_data(Card *c, uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i += 4) {
        stl_le_p(buf + i, qtest_readl(c->qts, SDHCI_BASE + SDHC_BDATA));
    }
}

/* GEN_CMD data blocks are blk_len bytes long */
static void test_sd_gen_cmd_length(void)
{
    uint8_t buf[8] = { 0 };
    Card c;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    sd_identify(&c);
    card_select(&c);
    g_assert(card_cmd(&c, 16, sizeof(buf), RSP_48, NULL));

    card_write(&c, 56, 0, buf, sizeof(buf), 1);
    g_assert_cmpuint(R1_CURRENT_STATE(card_status(&c)), ==, STATE_TRANSFER);
    card_read_start(&c, 56, 1, sizeof(buf), 1);
    card_read_data(&c, buf, sizeof(buf));
    g_assert_cmpuint(R1_CURRENT_STATE(card_status(&c)), ==, STATE_TRANSFER);
    card_stop(&c);
}

/* LOCK_UNLOCK data blocks are blk_len bytes long */
static void test_sd_lock_unlock_length(void)
{
    static const uint8_t lock[8] = { 0x05, 6, 's', 'e', 'c', 'r', 'e', 't' };
    uint32_t status;
    Card c;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    sd_identify(&c);
    card_select(&c);
    g_assert(card_cmd(&c, 16, sizeof(lock), RSP_48, NULL));

    /* Set a password and lock */
    card_write(&c, 42, 0, lock, sizeof(lock), 1);
    status = card_status(&c);
    g_assert_cmpuint(R1_CURRENT_STATE(status), ==, STATE_TRANSFER);
    g_assert(status & R1_CARD_IS_LOCKED);
    card_stop(&c);
}

/* A card with a password can be unlocked and locked again */
static void test_sd_lock_unlock(void)
{
    static const uint8_t set_lock[8] = { 0x05, 6, 's', 'e', 'c', 'r', 'e', 't' };
    static const uint8_t unlock[8] = { 0x00, 6, 's', 'e', 'c', 'r', 'e', 't' };
    static const uint8_t lock[8] = { 0x04, 6, 's', 'e', 'c', 'r', 'e', 't' };
    Card c;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    sd_identify(&c);
    card_select(&c);
    g_assert(card_cmd(&c, 16, 8, RSP_48, NULL));
    card_write(&c, 42, 0, set_lock, 8, 1);
    g_assert(card_status(&c) & R1_CARD_IS_LOCKED);
    card_write(&c, 42, 0, unlock, 8, 1);
    g_assert(!(card_status(&c) & R1_CARD_IS_LOCKED));
    card_write(&c, 42, 0, lock, 8, 1);
    g_assert(card_status(&c) & R1_CARD_IS_LOCKED);
    card_stop(&c);
}

static void assert_image_data(const uint8_t *buf, size_t offset, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        g_assert_cmphex(buf[i], ==, image_byte(offset + i));
    }
}

/* SEND_STATUS during READ_MULTIPLE_BLOCK does not disturb the transfer */
static void test_sd_status_during_read(void)
{
    uint8_t buf[1024];
    Card c;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    sd_identify(&c);
    card_select(&c);
    /* The controller buffers the first block right away */
    card_read_start(&c, 18, 0, 512, 2);
    g_assert_cmpuint(R1_CURRENT_STATE(card_status(&c)), ==, STATE_SENDING);
    card_read_data(&c, buf, sizeof(buf));
    assert_image_data(buf, 0, sizeof(buf));
    g_assert(card_cmd(&c, 12, 0, RSP_NONE, NULL));
    card_stop(&c);
}

#define SSI0_BASE   0x40008000      /* lm3s6965evb SSI0, with ssi-sd */
#define GPIOD_BASE  0x40007000      /* D0 is the chip select of ssi-sd */
#define SSP_CR0     0x00
#define SSP_CR1     0x04
#define SSP_DR      0x08

static QTestState *spi_boot(const char *var, const char *image,
                            const char *extra)
{
    g_autofree char *args =
        g_strdup_printf("-machine lm3s6965evb "
                        "-drive if=sd,index=0,file=%s,format=raw,"
                        "file.locking=off %s",
                        image, extra ? extra : "");

    return qtest_init_ext(var, args, NULL, true);
}

static QTestState *spi_start(const char *image)
{
    QTestState *qts = spi_boot("QTEST_QEMU_BINARY_SRC", image, NULL);

    qtest_writel(qts, GPIOD_BASE + 0x400, 1);       /* D0 is an output */
    /* The board raised D0 behind the PL061's back: toggle it */
    qtest_writel(qts, GPIOD_BASE + (1 << 2), 1);
    qtest_writel(qts, GPIOD_BASE + (1 << 2), 0);    /* select the card */
    qtest_writel(qts, SSI0_BASE + SSP_CR0, 7);      /* 8-bit frames */
    qtest_writel(qts, SSI0_BASE + SSP_CR1, 2);      /* enable */
    return qts;
}

static uint8_t spi_xfer(QTestState *qts, uint8_t val)
{
    qtest_writel(qts, SSI0_BASE + SSP_DR, val);
    return qtest_readl(qts, SSI0_BASE + SSP_DR);
}

/* Send a command; returns R1, the rest of the response goes to @rest */
static uint8_t spi_cmd(QTestState *qts, uint8_t cmd, uint32_t arg,
                       uint8_t *rest, int nrest)
{
    uint8_t r1 = 0xff;

    spi_xfer(qts, 0xff);
    spi_xfer(qts, 0x40 | cmd);
    for (int i = 24; i >= 0; i -= 8) {
        spi_xfer(qts, arg >> i);
    }
    spi_xfer(qts, 0x95);
    for (int i = 0; i < 8 && r1 == 0xff; i++) {
        r1 = spi_xfer(qts, 0xff);
    }
    for (int i = 0; i < nrest; i++) {
        rest[i] = spi_xfer(qts, 0xff);
    }
    return r1;
}

static void spi_read_block(QTestState *qts, uint8_t *buf, int len)
{
    int i;

    for (i = 0; i < 8 && spi_xfer(qts, 0xff) != 0xfe; i++) {
        /* wait for the start block token */
    }
    g_assert_cmpint(i, <, 8);
    for (i = 0; i < len; i++) {
        buf[i] = spi_xfer(qts, 0xff);
    }
    spi_xfer(qts, 0xff);    /* CRC16 */
    spi_xfer(qts, 0xff);
}

/* SPI identification; reads the CSD, which leaves the card in transfer */
static void spi_identify(QTestState *qts, uint8_t *csd)
{
    g_assert_cmphex(spi_cmd(qts, 0, 0, NULL, 0), ==, 0x01);
    g_assert_cmphex(spi_cmd(qts, 55, 0, NULL, 0), ==, 0x01);
    g_assert_cmphex(spi_cmd(qts, 41, 0, NULL, 0), ==, 0x00);
    g_assert_cmphex(spi_cmd(qts, 9, 0, NULL, 0), ==, 0x00);
    spi_read_block(qts, csd, 16);
}

static const char *qmp_status(QTestState *qts, const char *cmd, QDict **rsp)
{
    *rsp = qtest_qmp(qts, "{'execute': %s}", cmd);
    g_assert(qdict_haskey(*rsp, "return"));
    return qdict_get_str(qdict_get_qdict(*rsp, "return"), "status");
}

/* A transfer survives migration */
static void test_spi_migrate_transfer(void)
{
    g_autofree char *image = make_image(1 * MiB);
    g_autofree char *state = NULL;
    g_autofree char *uri = NULL;
    g_autofree char *incoming = NULL;
    uint8_t csd[16], got[16];
    QTestState *src, *dst;
    QDict *rsp;
    int fd;

    fd = g_file_open_tmp("sdcard-test-vm-XXXXXX", &state, NULL);
    g_assert(fd >= 0);
    close(fd);
    uri = g_strdup_printf("file:%s", state);

    src = spi_start(image);
    spi_identify(src, csd);
    /* The CSD is pending on the DAT lines when the VM migrates */
    g_assert_cmphex(spi_cmd(src, 9, 0, NULL, 0), ==, 0x00);
    qtest_qmp_assert_success(src, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    while (strcmp(qmp_status(src, "query-migrate", &rsp), "completed")) {
        g_assert(strcmp(qdict_get_str(qdict_get_qdict(rsp, "return"),
                                      "status"), "failed"));
        qobject_unref(rsp);
        g_usleep(10 * 1000);
    }
    qobject_unref(rsp);

    incoming = g_strdup_printf("-incoming %s", uri);
    dst = spi_boot("QTEST_QEMU_BINARY_DST", image, incoming);
    while (strcmp(qmp_status(dst, "query-status", &rsp), "running")) {
        qobject_unref(rsp);
        g_usleep(10 * 1000);
    }
    qobject_unref(rsp);
    spi_read_block(dst, got, sizeof(got));
    g_assert(!memcmp(got, csd, sizeof(csd)));

    qtest_quit(src);
    qtest_quit(dst);
    unlink(state);
    unlink(image);
}

/* Migrate the machine of @c to a new destination machine, which @c then uses */
static void card_migrate(Card *c)
{
    g_autofree char *state = NULL;
    g_autofree char *uri = NULL;
    g_autofree char *args = NULL;
    QTestState *dst;
    QDict *rsp;
    int fd;

    fd = g_file_open_tmp("sdcard-test-vm-XXXXXX", &state, NULL);
    g_assert(fd >= 0);
    close(fd);
    uri = g_strdup_printf("file:%s", state);

    qtest_qmp_assert_success(c->qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    while (strcmp(qmp_status(c->qts, "query-migrate", &rsp), "completed")) {
        g_assert(strcmp(qdict_get_str(qdict_get_qdict(rsp, "return"),
                                      "status"), "failed"));
        qobject_unref(rsp);
        g_usleep(10 * 1000);
    }
    qobject_unref(rsp);

    args = g_strdup_printf("%s -incoming %s", c->args, uri);
    dst = qtest_init_ext("QTEST_QEMU_BINARY_DST", args, NULL, true);
    while (strcmp(qmp_status(dst, "query-status", &rsp), "running")) {
        qobject_unref(rsp);
        g_usleep(10 * 1000);
    }
    qobject_unref(rsp);

    qtest_quit(c->qts);
    c->qts = dst;
    unlink(state);
}

/* A multiple block read survives migration, with a status in between */
static void test_sd_migrate_read(void)
{
    uint8_t buf[4 * 512];
    Card c;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    sd_identify(&c);
    card_select(&c);
    card_read_start(&c, 18, 512, 512, 4);
    card_read_data(&c, buf, 512 + 256);
    g_assert_cmpuint(R1_CURRENT_STATE(card_status(&c)), ==, STATE_SENDING);
    card_migrate(&c);
    card_read_data(&c, buf + 512 + 256, sizeof(buf) - 512 - 256);
    assert_image_data(buf, 512, sizeof(buf));
    g_assert(card_cmd(&c, 12, 0, RSP_NONE, NULL));
    g_assert_cmpuint(R1_CURRENT_STATE(card_status(&c)), ==, STATE_TRANSFER);
    card_stop(&c);
}

/* A multiple block write survives migration */
static void test_sd_migrate_write(void)
{
    g_autofree char *data = NULL;
    uint8_t buf[4 * 512];
    Card c;

    for (size_t i = 0; i < sizeof(buf); i++) {
        buf[i] = i * 3 + 1;
    }
    card_start(&c, "sd-card", 1 * MiB, NULL);
    sd_identify(&c);
    card_select(&c);
    sdhci_cmd_regs(c.qts, SDHCI_BASE, 512, 4, 1024,
                   SDHC_TRNS_WRITE | SDHC_TRNS_MULTI | SDHC_TRNS_BLK_CNT_EN,
                   (25 << 8) | RSP_48 | SDHC_CMD_DATA_PRESENT);
    for (size_t i = 0; i < 2 * 512; i += 4) {
        qtest_writel(c.qts, SDHCI_BASE + SDHC_BDATA, ldl_le_p(buf + i));
    }
    card_migrate(&c);
    for (size_t i = 2 * 512; i < sizeof(buf); i += 4) {
        qtest_writel(c.qts, SDHCI_BASE + SDHC_BDATA, ldl_le_p(buf + i));
    }
    g_assert(card_cmd(&c, 12, 0, RSP_48_BUSY, NULL));
    g_assert_cmpuint(R1_CURRENT_STATE(card_status(&c)), ==, STATE_TRANSFER);

    g_assert(g_file_get_contents(c.image, &data, NULL, NULL));
    g_assert(!memcmp(data + 1024, buf, sizeof(buf)));
    assert_image_unchanged(&c, 0, 1024);
    assert_image_unchanged(&c, 1024 + sizeof(buf), 512);
    card_stop(&c);
}

/* The partition access and the RPMB result survive migration */
static void test_emmc_migrate_rpmb(void)
{
    uint8_t frame[512] = { 0 };
    uint8_t got[512];
    uint32_t r1;
    Card c;

    card_start(&c, "emmc,boot-partition-size=131072,"
               "rpmb-partition-size=131072,auth-key="
               "000102030405060708090a0b0c0d0e0f"
               "101112131415161718191a1b1c1d1e1f",
               3 * 128 * KiB + 1 * MiB, NULL);
    emmc_identify(&c);
    card_select(&c);

    /* Read the write counter: request, then fetch the result frame */
    g_assert(card_cmd(&c, 6, 3 << 24 | 179 << 16 | 3 << 8, RSP_48_BUSY, &r1));
    g_assert(!(r1 & R1_SWITCH_ERROR));
    for (int i = 0; i < 16; i++) {
        frame[484 + i] = 0x40 + i;                  /* nonce */
    }
    stw_be_p(frame + 510, 0x0002);                  /* READ_WRITE_COUNTER */
    card_write(&c, 25, 0, frame, 512, 1);
    g_assert(card_cmd(&c, 12, 0, RSP_48_BUSY, NULL));

    card_migrate(&c);
    card_read_start(&c, 18, 0, 512, 1);
    card_read_data(&c, got, sizeof(got));
    g_assert(card_cmd(&c, 12, 0, RSP_NONE, NULL));
    g_assert(!memcmp(got + 484, frame + 484, 16));
    g_assert_cmphex(lduw_be_p(got + 508), ==, 0);   /* result OK */
    g_assert_cmphex(lduw_be_p(got + 510), ==, 0x0200);
    card_stop(&c);
}

/* A power-up pending after an enquiry ACMD41 survives migration */
static void test_sd_migrate_power_up(void)
{
    uint32_t ocr;
    Card c;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    card_cmd(&c, 0, 0, RSP_NONE, NULL);
    g_assert(card_cmd(&c, 55, 0, RSP_48, NULL));
    g_assert(card_cmd(&c, 41, 0, RSP_48, &ocr));
    g_assert(!(ocr & (1u << 31)));
    card_migrate(&c);
    g_assert(card_cmd(&c, 55, 0, RSP_48, NULL));
    g_assert(card_cmd(&c, 41, 0, RSP_48, &ocr));
    g_assert(!(ocr & (1u << 31)));
    qtest_clock_step(c.qts, 1000 * 1000);
    g_assert(card_cmd(&c, 55, 0, RSP_48, NULL));
    g_assert(card_cmd(&c, 41, 0, RSP_48, &ocr));
    g_assert(ocr & (1u << 31));
    card_stop(&c);
}

/* A command for another card does not rewind a transfer */
static void test_sd_other_rca_during_read(void)
{
    uint8_t buf[1024];
    Card c;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    sd_identify(&c);
    card_select(&c);
    card_read_start(&c, 18, 1024, 512, 2);
    g_assert(!card_cmd(&c, 13, (c.rca + 1) << 16, RSP_48, NULL));
    card_read_data(&c, buf, sizeof(buf));
    assert_image_data(buf, 1024, sizeof(buf));
    g_assert(card_cmd(&c, 12, 0, RSP_NONE, NULL));
    card_stop(&c);
}

/* A SET_BLOCK_COUNT transfer stops by itself, even after SEND_STATUS */
static void test_sd_block_count(void)
{
    uint8_t buf[1024];
    Card c;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    sd_identify(&c);
    card_select(&c);

    g_assert(card_cmd(&c, 23, 2, RSP_48, NULL));
    card_read_start(&c, 18, 0, 512, 2);
    card_status(&c);
    card_read_data(&c, buf, sizeof(buf));
    assert_image_data(buf, 0, sizeof(buf));
    g_assert_cmpuint(R1_CURRENT_STATE(card_status(&c)), ==, STATE_TRANSFER);

    /* What is left of a stopped count does not carry over */
    g_assert(card_cmd(&c, 23, 3, RSP_48, NULL));
    card_read_start(&c, 18, 0, 512, 1);
    card_read_data(&c, buf, 512);
    g_assert(card_cmd(&c, 12, 0, RSP_NONE, NULL));
    card_read_start(&c, 18, 0, 512, 2);
    card_read_data(&c, buf, sizeof(buf));
    g_assert_cmpuint(R1_CURRENT_STATE(card_status(&c)), ==, STATE_SENDING);
    g_assert(card_cmd(&c, 12, 0, RSP_NONE, NULL));
    card_stop(&c);
}

/* The SPI R2 response reports errors from the data phase */
static void test_spi_r2_errors(void)
{
    g_autofree char *image = make_image(1 * MiB);
    uint8_t csd[16], r2;
    QTestState *qts = spi_start(image);

    spi_identify(qts, csd);
    g_assert_cmphex(spi_cmd(qts, 16, 2, NULL, 0), ==, 0x00);
    g_assert_cmphex(spi_cmd(qts, 42, 0, NULL, 0), ==, 0x00);
    spi_xfer(qts, 0xff);
    spi_xfer(qts, 0xfe);    /* start block token */
    spi_xfer(qts, 0x00);    /* unlock an unlocked card: fails */
    spi_xfer(qts, 0x00);
    spi_xfer(qts, 0xff);    /* CRC16 */
    spi_xfer(qts, 0xff);
    g_assert_cmphex(spi_xfer(qts, 0xff) & 0x1f, ==, 0x05);    /* accepted */
    g_assert_cmphex(spi_cmd(qts, 13, 0, &r2, 1), ==, 0x00);
    g_assert(r2 & 0x02);    /* LOCK_UNLOCK_FAILED */

    qtest_quit(qts);
    unlink(image);
}

/* GO_IDLE_STATE cancels a power-up started by an enquiry ACMD41 */
static void test_sd_reset_cancels_power_up(void)
{
    uint32_t ocr;
    Card c;

    card_start(&c, "sd-card", 1 * MiB, NULL);
    card_cmd(&c, 0, 0, RSP_NONE, NULL);
    g_assert(card_cmd(&c, 55, 0, RSP_48, NULL));
    g_assert(card_cmd(&c, 41, 0, RSP_48, &ocr));
    g_assert(!(ocr & (1u << 31)));
    card_cmd(&c, 0, 0, RSP_NONE, NULL);
    qtest_clock_step(c.qts, 1000 * 1000);
    g_assert(card_cmd(&c, 55, 0, RSP_48, NULL));
    g_assert(card_cmd(&c, 41, 0, RSP_48, &ocr));
    g_assert(!(ocr & (1u << 31)));
    card_stop(&c);
}

/* An image smaller than the boot partitions has no user area */
static void test_emmc_small_image(void)
{
    uint32_t r1;
    Card c;

    c.image = make_image(64 * KiB);
    c.qts = qtest_init("-machine kudo-bmc -drive id=card0,if=none "
                       "-device emmc,id=mmc0,drive=card0,"
                       "boot-partition-size=131072");
    sdhci_init(c.qts);
    qtest_qmp_assert_success(c.qts, "{'execute': 'blockdev-change-medium',"
                             " 'arguments': {'id': 'mmc0', 'filename': %s,"
                             " 'format': 'raw'}}", c.image);
    emmc_identify(&c);
    card_select(&c);
    g_assert(card_cmd(&c, 17, 0, RSP_48, &r1));
    g_assert(r1 & R1_ADDRESS_ERROR);
    card_stop(&c);
}

/* SWITCH refuses the general purpose partitions, which are not modelled */
static void test_emmc_switch_gp_partition(void)
{
    uint8_t buf[512];
    uint32_t r1;
    Card c;

    card_start(&c, "emmc,boot-partition-size=131072",
               2 * 128 * KiB + 1 * MiB, NULL);
    emmc_identify(&c);
    card_select(&c);
    g_assert(card_cmd(&c, 6, 3 << 24 | 179 << 16 | 4 << 8, RSP_48_BUSY, &r1));
    g_assert(r1 & R1_SWITCH_ERROR);
    card_read_start(&c, 17, 0, sizeof(buf), 1);
    card_read_data(&c, buf, sizeof(buf));
    assert_image_data(buf, 2 * 128 * KiB, sizeof(buf));
    card_stop(&c);
}

/* QEMU fails to start with an error message containing @msg */
static void assert_start_fails(const char *args, const char *msg)
{
    g_autofree char *cmd = g_strdup_printf("%s -machine kudo-bmc -display none"
                                           " -S %s", qtest_qemu_binary(NULL),
                                           args);
    g_autofree char *out = NULL;
    g_autofree char *err = NULL;
    int status;

    g_assert(g_spawn_command_line_sync(cmd, &out, &err, &status, NULL));
    g_assert(WIFEXITED(status));
    g_assert_cmpint(WEXITSTATUS(status), ==, 1);
    g_assert(strstr(err, msg));
}

/* An invalid boot partition size stops realize before other checks */
static void test_emmc_bad_boot_partition_size(void)
{
    assert_start_fails("-device emmc,boot-partition-size=1,"
                       "rpmb-partition-size=1",
                       "Invalid boot partition size: 1 B");
}

/* An invalid RPMB partition size stops realize before the key check */
static void test_emmc_bad_rpmb_partition_size(void)
{
    assert_start_fails("-device emmc,rpmb-partition-size=1,auth-key=0",
                       "Invalid RPMB partition size");
}

/* The RPMB partition size error names the RPMB partition size */
static void test_emmc_rpmb_partition_size_error(void)
{
    assert_start_fails("-device emmc,rpmb-partition-size=1",
                       "Invalid RPMB partition size: 1 B");
}

/* The log of an APP_CMD with an illegal RCA names that RCA */
static void test_sd_app_cmd_illegal_rca_log(void)
{
    g_autofree char *log = NULL;
    g_autofree char *extra = NULL;
    g_autofree char *text = NULL;
    int fd = g_file_open_tmp("sdcard-test-log-XXXXXX", &log, NULL);
    Card c;

    g_assert(fd >= 0);
    close(fd);
    extra = g_strdup_printf("-d guest_errors -D %s", log);
    card_start(&c, "sd-card", 1 * MiB, extra);
    card_cmd(&c, 0, 0, RSP_NONE, NULL);
    g_assert(!card_cmd(&c, 55, 0x1234 << 16, RSP_48, NULL));
    card_stop(&c);

    g_assert(g_file_get_contents(log, &text, NULL, NULL));
    g_assert(strstr(text, "illegal RCA 0x1234 for APP_CMD"));
    unlink(log);
}

/* The cards are listed as storage devices on the SD bus, with their desc */
static void test_device_help(void)
{
    QTestState *qts = qtest_init("-machine none");
    g_autofree char *out = qtest_hmp(qts, "device_add help");
    g_auto(GStrv) parts = g_strsplit(out, "\r", -1);
    g_autofree char *help = g_strjoinv("", parts);
    const char *storage = strstr(help, "Storage devices:\n");
    const char *end;
    g_autofree char *section = NULL;

    g_assert_nonnull(storage);
    end = strstr(storage, "\n\n");
    section = g_strndup(storage, end ? end - storage : strlen(storage));

    g_assert_nonnull(strstr(section,
                            "\nname \"sd-card\", bus sd-bus\n"));
    g_assert_nonnull(strstr(section,
                            "\nname \"sd-card-spi\", bus sd-bus, "
                            "desc \"SD SPI\"\n"));
    g_assert_nonnull(strstr(section,
                            "\nname \"emmc\", bus sd-bus, desc \"eMMC\"\n"));

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/sdcard/sd/write-protect", test_sd_write_protect);
    qtest_add_func("/sdcard/emmc/sleep-reset", test_emmc_sleep_reset);
    qtest_add_func("/sdcard/emmc/sleep-awake", test_emmc_sleep_awake);
    qtest_add_func("/sdcard/sd/send-if-cond", test_sd_send_if_cond);
    qtest_add_func("/sdcard/sd/gen-cmd-length", test_sd_gen_cmd_length);
    qtest_add_func("/sdcard/sd/lock-unlock-length",
                   test_sd_lock_unlock_length);
    qtest_add_func("/sdcard/sd/lock-unlock", test_sd_lock_unlock);
    qtest_add_func("/sdcard/sd/status-during-read", test_sd_status_during_read);
    qtest_add_func("/sdcard/spi/migrate-transfer", test_spi_migrate_transfer);
    qtest_add_func("/sdcard/sd/migrate-read", test_sd_migrate_read);
    qtest_add_func("/sdcard/sd/migrate-write", test_sd_migrate_write);
    qtest_add_func("/sdcard/sd/migrate-power-up", test_sd_migrate_power_up);
    qtest_add_func("/sdcard/emmc/migrate-rpmb", test_emmc_migrate_rpmb);
    qtest_add_func("/sdcard/sd/other-rca-during-read", test_sd_other_rca_during_read);
    qtest_add_func("/sdcard/sd/block-count", test_sd_block_count);
    qtest_add_func("/sdcard/spi/r2-errors", test_spi_r2_errors);
    qtest_add_func("/sdcard/sd/reset-cancels-power-up", test_sd_reset_cancels_power_up);
    qtest_add_func("/sdcard/emmc/small-image", test_emmc_small_image);
    qtest_add_func("/sdcard/emmc/switch-gp-partition", test_emmc_switch_gp_partition);
    qtest_add_func("/sdcard/emmc/bad-boot-partition-size",
                   test_emmc_bad_boot_partition_size);
    qtest_add_func("/sdcard/emmc/bad-rpmb-partition-size",
                   test_emmc_bad_rpmb_partition_size);
    qtest_add_func("/sdcard/emmc/rpmb-partition-size-error",
                   test_emmc_rpmb_partition_size_error);
    qtest_add_func("/sdcard/sd/app-cmd-illegal-rca-log", test_sd_app_cmd_illegal_rca_log);
    qtest_add_func("/sdcard/device-help", test_device_help);

    return g_test_run();
}
