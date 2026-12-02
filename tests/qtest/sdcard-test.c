/*
 * QTest testcase for the SD card and eMMC models
 *
 * The cards sit on the SDHCI of the kudo-bmc board, or behind ssi-sd on the
 * SPI bus of the Stellaris lm3s6965evb board.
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
    c->qts = qtest_initf("-machine kudo-bmc "
                         "-device %s,drive=card0 "
                         "-drive id=card0,if=none,file=%s,format=raw,"
                         "auto-read-only=off %s",
                         dev, c->image, extra ? extra : "");
    c->rca = 0;
    sdhci_init(c->qts);
}

static void card_stop(Card *c)
{
    qtest_quit(c->qts);
    unlink(c->image);
    g_free(c->image);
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

#define SSI0_BASE   0x40008000      /* lm3s6965evb SSI0, with ssi-sd */
#define GPIOD_BASE  0x40007000      /* D0 is the chip select of ssi-sd */
#define SSP_CR0     0x00
#define SSP_CR1     0x04
#define SSP_DR      0x08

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

    return g_test_run();
}
