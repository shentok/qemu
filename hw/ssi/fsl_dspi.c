/*
 * Freescale DSPI controller
 *
 * The DSPI of the Vybrid, ColdFire and Layerscape SoCs is an SPI controller
 * with FIFOs of commands, transmitted and received data.  Each entry of the
 * transmit FIFO is a frame of up to 16 bits with a command, which selects
 * the chip select and the transfer attributes (CTAR), including the frame
 * size.  In the extended mode (XSPI) of the Layerscape SoCs, commands and
 * data are written separately, frames are up to 32 bits, two data entries
 * each then, and a command covers the number of frames that the extended
 * transfer attributes (CTARE) set.
 *
 * The emulation transfers each frame as soon as it is complete, unless the
 * controller is halted, so the transmit FIFO is mostly empty.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/fifo32.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/core/sysbus.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_FSL_DSPI "fsl-dspi"
OBJECT_DECLARE_SIMPLE_TYPE(FslDspiState, FSL_DSPI)

#define DSPI_MCR            0x00
#define  MCR_PCSIS_SHIFT    16
#define  MCR_MDIS           BIT(14)
#define  MCR_CLR_TXF        BIT(11)
#define  MCR_CLR_RXF        BIT(10)
#define  MCR_XSPI           BIT(3)
#define  MCR_HALT           BIT(0)
#define DSPI_TCR            0x08
#define DSPI_CTAR0          0x0c
#define  CTAR_FMSZ_SHIFT    27
#define  CTAR_FMSZ_LENGTH   4
#define  CTAR_LSBFE         BIT(24)
#define DSPI_SR             0x2c
#define  SR_TCF             BIT(31)
#define  SR_TXRXS           BIT(30)
#define  SR_EOQF            BIT(28)
#define  SR_TFUF            BIT(27)
#define  SR_TFFF            BIT(25)
#define  SR_CMDTCF          BIT(23)
#define  SR_SPEF            BIT(21)
#define  SR_RFOF            BIT(19)
#define  SR_TFIWF           BIT(18)
#define  SR_RFDF            BIT(17)
#define  SR_CMDFFF          BIT(16)
#define  SR_RXCTR_SHIFT     4
#define  SR_W1C             (SR_TCF | SR_EOQF | SR_TFUF | SR_CMDTCF | \
                             SR_SPEF | SR_RFOF | SR_TFIWF)
#define DSPI_RSER           0x30
#define  RSER_TFFF_DIRS     BIT(24)
#define  RSER_RFDF_DIRS     BIT(16)
#define DSPI_PUSHR          0x34
#define  CMD_CONT           BIT(15)
#define  CMD_CTAS_SHIFT     12
#define  CMD_CTAS_LENGTH    3
#define  CMD_EOQ            BIT(11)
#define  CMD_CTCNT          BIT(10)
#define  CMD_PCS_MASK       0x3f
#define DSPI_POPR           0x38
#define DSPI_CTARE0         0x11c
#define  CTARE_FMSZE        BIT(16)
#define  CTARE_DTCP_MASK    0x7ff
#define DSPI_SIZE           0x140

#define DSPI_NUM_CTAR       6
#define DSPI_NUM_CS         6
#define DSPI_TX_FIFO_SIZE   32
/* TX FIFO entries are commands or data */
#define TX_ENTRY_CMD        BIT(16)

struct FslDspiState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    SSIBus *bus;
    qemu_irq cs_lines[DSPI_NUM_CS];

    uint32_t mcr;
    uint32_t tcr;
    uint32_t ctar[DSPI_NUM_CTAR];
    uint32_t ctare[DSPI_NUM_CTAR];
    uint32_t sr;
    uint32_t rser;

    Fifo32 tx_fifo;
    Fifo32 rx_fifo;

    /* The command being executed */
    uint32_t cmd;
    bool cmd_valid;
    uint32_t frames_left;
    /* The low half of a frame of more than 16 bits */
    uint32_t data_lo;
    bool data_lo_valid;

    uint32_t rx_fifo_size;
    bool big_endian;
};

static void fsl_dspi_update_irq(FslDspiState *s)
{
    uint32_t sr = s->sr;
    uint32_t rser = s->rser;

    /* The FIFO flags request DMA rather than interrupts if so directed */
    if (rser & RSER_TFFF_DIRS) {
        rser &= ~SR_TFFF;
    }
    if (rser & RSER_RFDF_DIRS) {
        rser &= ~SR_RFDF;
    }
    qemu_set_irq(s->irq, !!(sr & rser & ~(RSER_TFFF_DIRS | RSER_RFDF_DIRS)));
}

static uint32_t fsl_dspi_read_sr(FslDspiState *s)
{
    uint32_t sr = s->sr & ~(SR_TXRXS | SR_TFFF | SR_RFDF | SR_CMDFFF |
                            (0xf << SR_RXCTR_SHIFT));

    if (!(s->mcr & (MCR_HALT | MCR_MDIS))) {
        sr |= SR_TXRXS;
    }
    if (!fifo32_is_full(&s->tx_fifo)) {
        sr |= SR_TFFF | SR_CMDFFF;
    }
    if (!fifo32_is_empty(&s->rx_fifo)) {
        sr |= SR_RFDF;
    }
    sr |= MIN(fifo32_num_used(&s->rx_fifo), 0xf) << SR_RXCTR_SHIFT;

    return sr;
}

static void fsl_dspi_set_cs(FslDspiState *s, uint32_t pcs)
{
    /* The chip selects are active low, which PCSIS sets for idle high */
    for (int i = 0; i < DSPI_NUM_CS; i++) {
        qemu_set_irq(s->cs_lines[i], !(pcs & BIT(i)));
    }
}

static unsigned int fsl_dspi_frame_bits(FslDspiState *s, unsigned int ctas)
{
    unsigned int fmsz = extract32(s->ctar[ctas], CTAR_FMSZ_SHIFT,
                                  CTAR_FMSZ_LENGTH);

    if (s->mcr & MCR_XSPI && s->ctare[ctas] & CTARE_FMSZE) {
        fmsz |= 0x10;
    }
    return fmsz + 1;
}

/* Shift a frame out and in, most significant bit first unless LSBFE */
static uint32_t fsl_dspi_transfer_frame(FslDspiState *s, uint32_t tx,
                                        unsigned int ctas)
{
    unsigned int bits = fsl_dspi_frame_bits(s, ctas);
    bool lsb_first = s->ctar[ctas] & CTAR_LSBFE;
    uint32_t rx = 0;

    if (bits % 8) {
        qemu_log_mask(LOG_UNIMP, "%s: frames of %u bits\n", __func__, bits);
        bits = ROUND_UP(bits, 8);
    }
    if (lsb_first) {
        tx = revbit32(tx) >> (32 - bits);
    }
    for (int shift = bits - 8; shift >= 0; shift -= 8) {
        uint32_t byte = ssi_transfer(s->bus, extract32(tx, shift, 8)) & 0xff;

        rx = rx << 8 | byte;
    }
    if (lsb_first) {
        rx = revbit32(rx) >> (32 - bits);
    }

    trace_fsl_dspi_frame(s->cmd & CMD_PCS_MASK, bits, tx, rx);

    return rx;
}

static void fsl_dspi_frame(FslDspiState *s, uint32_t tx)
{
    unsigned int ctas = extract32(s->cmd, CMD_CTAS_SHIFT, CMD_CTAS_LENGTH) %
                        DSPI_NUM_CTAR;
    uint32_t rx;

    fsl_dspi_set_cs(s, s->cmd & CMD_PCS_MASK);
    rx = fsl_dspi_transfer_frame(s, tx, ctas);

    if (fifo32_is_full(&s->rx_fifo)) {
        s->sr |= SR_RFOF;
    } else {
        fifo32_push(&s->rx_fifo, rx);
    }
    if (s->cmd & CMD_CTCNT) {
        s->tcr = 0;
    }
    s->tcr += 1 << 16;
    s->sr |= SR_TCF;

    if (--s->frames_left) {
        return;
    }

    /*
     * The command is complete.  The chip select stays asserted for the next
     * command if the command says so, unless it ends the queue, which stops
     * the controller.
     */
    s->cmd_valid = false;
    s->sr |= SR_CMDTCF;
    if (s->cmd & CMD_EOQ) {
        s->sr |= SR_EOQF;
    }
    if (!(s->cmd & CMD_CONT) || s->cmd & CMD_EOQ) {
        fsl_dspi_set_cs(s, 0);
    }
}

static void fsl_dspi_start_cmd(FslDspiState *s, uint32_t cmd)
{
    unsigned int ctas = extract32(cmd, CMD_CTAS_SHIFT, CMD_CTAS_LENGTH) %
                        DSPI_NUM_CTAR;

    s->cmd = cmd;
    s->cmd_valid = true;
    s->data_lo_valid = false;
    s->frames_left = 1;
    if (s->mcr & MCR_XSPI) {
        s->frames_left = MAX(s->ctare[ctas] & CTARE_DTCP_MASK, 1);
    }
}

/* Execute the commands and frames in the TX FIFO */
static void fsl_dspi_run(FslDspiState *s)
{
    while (!(s->mcr & (MCR_HALT | MCR_MDIS)) &&
           !fifo32_is_empty(&s->tx_fifo)) {
        uint32_t entry = fifo32_pop(&s->tx_fifo);
        uint32_t value = entry & 0xffff;
        unsigned int ctas;

        if (entry & TX_ENTRY_CMD) {
            fsl_dspi_start_cmd(s, value);
            continue;
        }
        if (!s->cmd_valid) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: data without a command\n",
                          __func__);
            s->sr |= SR_TFUF;
            continue;
        }

        ctas = extract32(s->cmd, CMD_CTAS_SHIFT, CMD_CTAS_LENGTH) %
               DSPI_NUM_CTAR;
        if (fsl_dspi_frame_bits(s, ctas) > 16) {
            /* The low half comes first */
            if (!s->data_lo_valid) {
                s->data_lo = value;
                s->data_lo_valid = true;
                continue;
            }
            value = value << 16 | s->data_lo;
            s->data_lo_valid = false;
        }
        fsl_dspi_frame(s, value);
    }

    fsl_dspi_update_irq(s);
}

static void fsl_dspi_push(FslDspiState *s, uint32_t entry)
{
    if (fifo32_is_full(&s->tx_fifo)) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: TX FIFO overflow\n", __func__);
        return;
    }
    fifo32_push(&s->tx_fifo, entry);
}

static uint64_t fsl_dspi_read(void *opaque, hwaddr addr, unsigned size)
{
    FslDspiState *s = opaque;
    hwaddr reg = addr & ~3;
    uint32_t value = 0;

    switch (reg) {
    case DSPI_MCR:
        value = s->mcr;
        break;
    case DSPI_TCR:
        value = s->tcr;
        break;
    case DSPI_CTAR0 ... DSPI_CTAR0 + 4 * DSPI_NUM_CTAR - 1:
        value = s->ctar[(reg - DSPI_CTAR0) / 4];
        break;
    case DSPI_SR:
        value = fsl_dspi_read_sr(s);
        break;
    case DSPI_RSER:
        value = s->rser;
        break;
    case DSPI_POPR:
        if (!fifo32_is_empty(&s->rx_fifo)) {
            value = fifo32_pop(&s->rx_fifo);
            fsl_dspi_update_irq(s);
        }
        break;
    case DSPI_CTARE0 ... DSPI_CTARE0 + 4 * DSPI_NUM_CTAR - 1:
        value = s->ctare[(reg - DSPI_CTARE0) / 4];
        break;
    default:
        /* PUSHR, the FIFO debug registers and SREX */
        break;
    }

    trace_fsl_dspi_read(reg, value);

    return value;
}

static void fsl_dspi_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    FslDspiState *s = opaque;
    hwaddr reg = addr & ~3;

    trace_fsl_dspi_write(addr, value, size);

    switch (reg) {
    case DSPI_MCR:
        if (value & MCR_CLR_TXF) {
            fifo32_reset(&s->tx_fifo);
            s->cmd_valid = false;
        }
        if (value & MCR_CLR_RXF) {
            fifo32_reset(&s->rx_fifo);
        }
        s->mcr = value & ~(MCR_CLR_TXF | MCR_CLR_RXF);
        break;
    case DSPI_TCR:
        s->tcr = value;
        break;
    case DSPI_CTAR0 ... DSPI_CTAR0 + 4 * DSPI_NUM_CTAR - 1:
        s->ctar[(reg - DSPI_CTAR0) / 4] = value;
        break;
    case DSPI_SR:
        s->sr &= ~(value & SR_W1C);
        break;
    case DSPI_RSER:
        s->rser = value;
        break;
    case DSPI_PUSHR:
        /*
         * The command is the upper half of the register and the data the
         * lower one, written together or, in XSPI mode, separately.
         */
        if (size == 4) {
            fsl_dspi_push(s, TX_ENTRY_CMD | value >> 16);
            fsl_dspi_push(s, value & 0xffff);
        } else if ((addr & 2) == (s->big_endian ? 0 : 2)) {
            fsl_dspi_push(s, TX_ENTRY_CMD | (value & 0xffff));
        } else {
            fsl_dspi_push(s, value & 0xffff);
        }
        break;
    case DSPI_CTARE0 ... DSPI_CTARE0 + 4 * DSPI_NUM_CTAR - 1:
        s->ctare[(reg - DSPI_CTARE0) / 4] = value;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "%s: write to 0x%" HWADDR_PRIx "\n",
                      __func__, addr);
        break;
    }

    fsl_dspi_run(s);
}

static const MemoryRegionOps fsl_dspi_ops[2] = {
    {
        .read = fsl_dspi_read,
        .write = fsl_dspi_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid = { .min_access_size = 2, .max_access_size = 4 },
        .impl = { .min_access_size = 2, .max_access_size = 4 },
    },
    {
        .read = fsl_dspi_read,
        .write = fsl_dspi_write,
        .endianness = DEVICE_BIG_ENDIAN,
        .valid = { .min_access_size = 2, .max_access_size = 4 },
        .impl = { .min_access_size = 2, .max_access_size = 4 },
    },
};

static void fsl_dspi_reset_hold(Object *obj, ResetType type)
{
    FslDspiState *s = FSL_DSPI(obj);

    s->mcr = MCR_MDIS | MCR_HALT;
    s->tcr = 0;
    for (int i = 0; i < DSPI_NUM_CTAR; i++) {
        s->ctar[i] = 0x78000000;    /* 16-bit frames */
        s->ctare[i] = 1;
    }
    s->sr = 0;
    s->rser = 0;
    s->cmd_valid = false;
    s->data_lo_valid = false;
    fifo32_reset(&s->tx_fifo);
    fifo32_reset(&s->rx_fifo);
    fsl_dspi_set_cs(s, 0);
    qemu_set_irq(s->irq, 0);
}

static void fsl_dspi_realize(DeviceState *dev, Error **errp)
{
    FslDspiState *s = FSL_DSPI(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    s->bus = ssi_create_bus(dev, "spi");
    memory_region_init_io(&s->mmio, OBJECT(dev),
                          &fsl_dspi_ops[s->big_endian], s, TYPE_FSL_DSPI,
                          DSPI_SIZE);
    sysbus_init_mmio(sbd, &s->mmio);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(dev, s->cs_lines, "cs", DSPI_NUM_CS);
    fifo32_create(&s->tx_fifo, DSPI_TX_FIFO_SIZE);
    fifo32_create(&s->rx_fifo, s->rx_fifo_size);
}

static const VMStateDescription vmstate_fsl_dspi = {
    .name = TYPE_FSL_DSPI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mcr, FslDspiState),
        VMSTATE_UINT32(tcr, FslDspiState),
        VMSTATE_UINT32_ARRAY(ctar, FslDspiState, DSPI_NUM_CTAR),
        VMSTATE_UINT32_ARRAY(ctare, FslDspiState, DSPI_NUM_CTAR),
        VMSTATE_UINT32(sr, FslDspiState),
        VMSTATE_UINT32(rser, FslDspiState),
        VMSTATE_FIFO32(tx_fifo, FslDspiState),
        VMSTATE_FIFO32(rx_fifo, FslDspiState),
        VMSTATE_UINT32(cmd, FslDspiState),
        VMSTATE_BOOL(cmd_valid, FslDspiState),
        VMSTATE_UINT32(frames_left, FslDspiState),
        VMSTATE_UINT32(data_lo, FslDspiState),
        VMSTATE_BOOL(data_lo_valid, FslDspiState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property fsl_dspi_properties[] = {
    DEFINE_PROP_UINT32("rx-fifo-size", FslDspiState, rx_fifo_size, 4),
    DEFINE_PROP_BOOL("big-endian", FslDspiState, big_endian, false),
};

static void fsl_dspi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Freescale DSPI controller";
    dc->realize = fsl_dspi_realize;
    dc->vmsd = &vmstate_fsl_dspi;
    rc->phases.hold = fsl_dspi_reset_hold;
    device_class_set_props(dc, fsl_dspi_properties);
}

/* The big-endian DSPI of the LS1021A, with FIFOs of four entries */
static void fsl_dspi_ls1021a_init(Object *obj)
{
    FslDspiState *s = FSL_DSPI(obj);

    s->big_endian = true;
    s->rx_fifo_size = 4;
}

/* The LS1043A has FIFOs of 16 entries */
static void fsl_dspi_ls1043a_init(Object *obj)
{
    FSL_DSPI(obj)->rx_fifo_size = 16;
}

static const TypeInfo fsl_dspi_types[] = {
    {
        .name          = TYPE_FSL_DSPI,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(FslDspiState),
        .class_init    = fsl_dspi_class_init,
    },
    {
        .name          = "fsl,ls1021a-v1.0-dspi",
        .parent        = TYPE_FSL_DSPI,
        .instance_init = fsl_dspi_ls1021a_init,
    },
    {
        .name          = "fsl,ls1043a-dspi",
        .parent        = "fsl,ls1021a-v1.0-dspi",
        .instance_init = fsl_dspi_ls1043a_init,
    },
};

DEFINE_TYPES(fsl_dspi_types)
