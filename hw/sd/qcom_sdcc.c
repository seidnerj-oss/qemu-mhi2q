/*
 * Qualcomm SDCC host controller with DML (data mover lite)
 *
 * The SDCC is derived from the ARM PL180 MultiMedia Card Interface: the
 * command path, status bits and 16-word data FIFO at 0x80 follow the
 * PL180, with a 25-bit data length and the block size held in DATACTRL
 * bits 4 and up. The DML at +0x800 connects the data path to a BAM: with
 * DATACTRL.DMAENABLE set, card data flows between the card and the BAM
 * pipes named in DML_PIPE_ID (producer for reads, consumer for writes)
 * instead of through the FIFO.
 *
 * Transfers complete at once. Not modeled: SDIO interrupts, stream mode,
 * CRC and timeout errors on data, and the Qualcomm-specific status and
 * mode registers past 0xbc.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/sd/qcom_sdcc.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "trace.h"

#define R_POWER         0x00
#define R_CLOCK         0x04
#define R_ARGUMENT      0x08
#define R_COMMAND       0x0c
#define R_RESPCMD       0x10
#define R_RESPONSE0     0x14
#define R_RESPONSE3     0x20
#define R_DATATIMER     0x24
#define R_DATALENGTH    0x28
#define R_DATACTRL      0x2c
#define R_DATACNT       0x30
#define R_STATUS        0x34
#define R_CLEAR         0x38
#define R_MASK0         0x3c
#define R_MASK1         0x40
#define R_FIFOCNT       0x48
#define R_FIFO          0x80
#define R_FIFO_END      0xc0

#define DML_BASE        0x800
#define DML_CONFIG          0
#define DML_SW_RESET        2
#define DML_PRODUCER_START  3
#define DML_CONSUMER_START  4
#define DML_PIPE_ID         7

#define DML_PRODUCER_TRANS_END_EN   BIT(4)

#define CMD_INDEX       0x3f
#define CMD_RESPONSE    BIT(6)
#define CMD_LONGRESP    BIT(7)
#define CMD_ENABLE      BIT(10)
#define CMD_PROGENA     BIT(11)     /* R1b: report the end of busy */

#define DATA_ENABLE     BIT(0)
#define DATA_DIRECTION  BIT(1)      /* 1: card to host */
#define DATA_DMAENABLE  BIT(3)
#define DATA_AUTO_PROG_DONE BIT(19)  /* PROGDONE once a write is programmed */

/* QNX's ifsloader programs 0x191f000 here, so at least 25 bits. */
#define DATALENGTH_MASK 0x1ffffff

#define ST_CMDTIMEOUT       BIT(2)
#define ST_CMDRESPEND       BIT(6)
#define ST_CMDSENT          BIT(7)
#define ST_DATAEND          BIT(8)
#define ST_DATABLOCKEND     BIT(10)
#define ST_TXACTIVE         BIT(12)
#define ST_RXACTIVE         BIT(13)
#define ST_TXFIFOHALFEMPTY  BIT(14)
#define ST_RXFIFOHALFFULL   BIT(15)
#define ST_TXFIFOFULL       BIT(16)
#define ST_RXFIFOFULL       BIT(17)
#define ST_TXFIFOEMPTY      BIT(18)
#define ST_RXFIFOEMPTY      BIT(19)
#define ST_TXDATAAVLBL      BIT(20)
#define ST_RXDATAAVLBL      BIT(21)
#define ST_PROGDONE         BIT(23)
#define ST_FIFO_BITS        MAKE_64BIT_MASK(12, 10)

static void qcom_sdcc_update_irq(QcomSdccState *s)
{
    qemu_set_irq(s->irq, !!(s->status & (s->mask[0] | s->mask[1])));
}

static bool qcom_sdcc_is_read(QcomSdccState *s)
{
    return s->datactrl & DATA_DIRECTION;
}

static void qcom_sdcc_do_command(QcomSdccState *s)
{
    SDRequest req = { .cmd = s->cmd & CMD_INDEX, .arg = s->cmdarg };
    uint8_t resp[16];
    size_t rlen;

    rlen = sdbus_do_command(&s->sdbus, &req, resp, sizeof(resp));
    if (!(s->cmd & CMD_RESPONSE)) {
        s->status |= ST_CMDSENT;
        return;
    }
    if (rlen != ((s->cmd & CMD_LONGRESP) ? 16 : 4)) {
        s->status |= ST_CMDTIMEOUT;
        return;
    }
    s->respcmd = req.cmd;
    memset(s->response, 0, sizeof(s->response));
    for (size_t i = 0; i < rlen / 4; i++) {
        s->response[i] = ldl_be_p(&resp[i * 4]);
    }
    s->status |= ST_CMDRESPEND;
    /* The emulated card is never busy, so busy ends with the response. */
    if (s->cmd & CMD_PROGENA) {
        s->status |= ST_PROGDONE;
    }
}

/* Card to BAM: stage card data, hand it to the producer pipe. */
static void qcom_sdcc_dma_read(QcomSdccState *s)
{
    unsigned pipe = s->dml[DML_PIPE_ID] & 0x1f;
    bool eot_en = s->dml[DML_CONFIG] & DML_PRODUCER_TRANS_END_EN;

    while (s->producer_active) {
        size_t n;

        if (s->dma_pos == s->dma_len) {
            if (!s->datacnt || !sdbus_data_ready(&s->sdbus)) {
                return;
            }
            n = MIN(s->datacnt, sizeof(s->dma_buf));
            sdbus_read_data(&s->sdbus, s->dma_buf, n);
            s->datacnt -= n;
            s->dma_len = n;
            s->dma_pos = 0;
        }
        n = qcom_bam_produce(s->bam, pipe, s->dma_buf + s->dma_pos,
                             s->dma_len - s->dma_pos,
                             eot_en && !s->datacnt);
        s->dma_pos += n;
        if (s->dma_pos < s->dma_len) {
            return;     /* the BAM is out of descriptors */
        }
    }
}

/* BAM to card: write whatever the consumer pipe has. */
static void qcom_sdcc_dma_write(QcomSdccState *s)
{
    unsigned pipe = (s->dml[DML_PIPE_ID] >> 16) & 0x1f;
    uint8_t buf[QCOM_SDCC_DMA_CHUNK];
    bool eot;

    while (s->consumer_active && s->datacnt) {
        size_t n = qcom_bam_consume(s->bam, pipe, buf,
                                    MIN(s->datacnt, sizeof(buf)), &eot);
        if (!n) {
            return;
        }
        sdbus_write_data(&s->sdbus, buf, n);
        s->datacnt -= n;
    }
}

static void qcom_sdcc_pio_read(QcomSdccState *s)
{
    while (s->datacnt && !fifo32_is_full(&s->fifo) &&
           sdbus_data_ready(&s->sdbus)) {
        uint8_t word[4] = { 0 };
        size_t n = MIN(s->datacnt, 4);

        sdbus_read_data(&s->sdbus, word, n);
        fifo32_push(&s->fifo, ldl_le_p(word));
        s->datacnt -= n;
    }
}

static void qcom_sdcc_pio_write(QcomSdccState *s)
{
    while (s->datacnt && !fifo32_is_empty(&s->fifo)) {
        uint8_t word[4];
        size_t n = MIN(s->datacnt, 4);

        stl_le_p(word, fifo32_pop(&s->fifo));
        sdbus_write_data(&s->sdbus, word, n);
        s->datacnt -= n;
    }
}

static void qcom_sdcc_update_fifo_status(QcomSdccState *s)
{
    uint32_t used = fifo32_num_used(&s->fifo);
    uint32_t bits;

    s->status &= ~ST_FIFO_BITS;
    if (!(s->datactrl & DATA_ENABLE) || (s->datactrl & DATA_DMAENABLE)) {
        return;
    }
    if (qcom_sdcc_is_read(s)) {
        bits = ST_RXACTIVE;
        bits |= used ? ST_RXDATAAVLBL : ST_RXFIFOEMPTY;
        bits |= used == QCOM_SDCC_FIFO_WORDS ? ST_RXFIFOFULL : 0;
        bits |= used >= QCOM_SDCC_FIFO_WORDS / 2 ? ST_RXFIFOHALFFULL : 0;
    } else {
        bits = ST_TXACTIVE;
        bits |= used ? ST_TXDATAAVLBL : ST_TXFIFOEMPTY;
        bits |= used == QCOM_SDCC_FIFO_WORDS ? ST_TXFIFOFULL : 0;
        bits |= used <= QCOM_SDCC_FIFO_WORDS / 2 ? ST_TXFIFOHALFEMPTY : 0;
    }
    s->status |= bits;
}

/* Move as much data as the card, FIFO and BAM allow; finish if done. */
static void qcom_sdcc_data_run(QcomSdccState *s)
{
    bool dma = s->datactrl & DATA_DMAENABLE;
    bool done;

    if (s->datactrl & DATA_ENABLE) {
        if (qcom_sdcc_is_read(s)) {
            if (dma) {
                qcom_sdcc_dma_read(s);
            } else {
                qcom_sdcc_pio_read(s);
            }
            done = !s->datacnt && (dma ? s->dma_pos == s->dma_len
                                       : fifo32_is_empty(&s->fifo));
        } else {
            if (dma) {
                qcom_sdcc_dma_write(s);
            } else {
                qcom_sdcc_pio_write(s);
            }
            done = !s->datacnt;
        }
        if (done) {
            s->status |= ST_DATAEND | ST_DATABLOCKEND;
            /* The emulated card programs at once, so busy ends here too. */
            if (!qcom_sdcc_is_read(s) && (s->datactrl & DATA_AUTO_PROG_DONE)) {
                s->status |= ST_PROGDONE;
            }
            trace_qcom_sdcc_data_end(s->status);
            s->datactrl &= ~DATA_ENABLE;
            s->producer_active = false;
            s->consumer_active = false;
        }
    }
    qcom_sdcc_update_fifo_status(s);
    qcom_sdcc_update_irq(s);
}

static void qcom_sdcc_bam_notify(void *opaque, unsigned pipe)
{
    qcom_sdcc_data_run(QCOM_SDCC(opaque));
}

static void qcom_sdcc_dml_reset(QcomSdccState *s)
{
    memset(s->dml, 0, sizeof(s->dml));
    s->producer_active = false;
    s->consumer_active = false;
}

static uint64_t qcom_sdcc_do_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomSdccState *s = opaque;
    uint32_t value;

    if (addr >= DML_BASE && addr < DML_BASE + 4 * QCOM_SDCC_DML_REGS) {
        return s->dml[(addr - DML_BASE) / 4];
    }
    if (addr >= R_FIFO && addr < R_FIFO_END) {
        if (fifo32_is_empty(&s->fifo)) {
            qemu_log_mask(LOG_GUEST_ERROR, "qcom-sdcc: FIFO read when empty\n");
            return 0;
        }
        value = fifo32_pop(&s->fifo);
        qcom_sdcc_data_run(s);
        return value;
    }
    switch (addr) {
    case R_POWER:
        return s->power;
    case R_CLOCK:
        return s->clock;
    case R_ARGUMENT:
        return s->cmdarg;
    case R_COMMAND:
        return s->cmd;
    case R_RESPCMD:
        return s->respcmd;
    case R_RESPONSE0 ... R_RESPONSE3:
        return s->response[(addr - R_RESPONSE0) / 4];
    case R_DATATIMER:
        return s->datatimer;
    case R_DATALENGTH:
        return s->datalength;
    case R_DATACTRL:
        return s->datactrl;
    case R_DATACNT:
        return s->datacnt;
    case R_STATUS:
        return s->status;
    case R_MASK0:
    case R_MASK1:
        return s->mask[(addr - R_MASK0) / 4];
    case R_FIFOCNT:
        return (s->datacnt + 3) / 4;
    }
    qemu_log_mask(LOG_UNIMP, "qcom-sdcc: read 0x%03" HWADDR_PRIx "\n", addr);
    return 0;
}

/* Trace every register read with the controller name (sdc1, sdc2, ...). */
static uint64_t qcom_sdcc_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t value = qcom_sdcc_do_read(opaque, addr, size);

    trace_qcom_sdcc_reg_read(object_get_canonical_path_component(
                                 OBJECT(opaque)), addr, value);
    return value;
}

static void qcom_sdcc_dml_write(QcomSdccState *s, unsigned reg,
                                uint32_t value)
{
    trace_qcom_sdcc_dml_write(reg, value);
    switch (reg) {
    case DML_SW_RESET:
        qcom_sdcc_dml_reset(s);
        return;
    case DML_PRODUCER_START:
        s->producer_active = true;
        break;
    case DML_CONSUMER_START:
        s->consumer_active = true;
        break;
    default:
        s->dml[reg] = value;
        return;
    }
    qcom_sdcc_data_run(s);
}

static void qcom_sdcc_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size)
{
    QcomSdccState *s = opaque;

    trace_qcom_sdcc_reg_write(object_get_canonical_path_component(OBJECT(s)),
                              addr, value);
    if (addr >= DML_BASE && addr < DML_BASE + 4 * QCOM_SDCC_DML_REGS) {
        qcom_sdcc_dml_write(s, (addr - DML_BASE) / 4, value);
        return;
    }
    if (addr >= R_FIFO && addr < R_FIFO_END) {
        if (fifo32_is_full(&s->fifo)) {
            qemu_log_mask(LOG_GUEST_ERROR, "qcom-sdcc: FIFO write when full\n");
        } else {
            fifo32_push(&s->fifo, value);
        }
        qcom_sdcc_data_run(s);
        return;
    }
    switch (addr) {
    case R_POWER:
        s->power = value;
        break;
    case R_CLOCK:
        s->clock = value;
        break;
    case R_ARGUMENT:
        s->cmdarg = value;
        break;
    case R_COMMAND:
        s->cmd = value;
        if (s->cmd & CMD_ENABLE) {
            qcom_sdcc_do_command(s);
            trace_qcom_sdcc_command(object_get_canonical_path_component(
                                        OBJECT(s)), s->cmd, s->cmdarg,
                                    s->status);
            s->cmd &= ~CMD_ENABLE;
        }
        qcom_sdcc_data_run(s);
        break;
    case R_DATATIMER:
        s->datatimer = value;
        break;
    case R_DATALENGTH:
        s->datalength = value & DATALENGTH_MASK;
        break;
    case R_DATACTRL:
        s->datactrl = value;
        if (value & DATA_ENABLE) {
            trace_qcom_sdcc_data_start(s->datalength, s->datactrl);
            s->datacnt = s->datalength;
            s->dma_len = s->dma_pos = 0;
            fifo32_reset(&s->fifo);
        }
        qcom_sdcc_data_run(s);
        break;
    case R_CLEAR:
        s->status &= ~(value & ~ST_FIFO_BITS);
        qcom_sdcc_update_irq(s);
        break;
    case R_MASK0:
    case R_MASK1:
        s->mask[(addr - R_MASK0) / 4] = value;
        qcom_sdcc_update_irq(s);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-sdcc: write 0x%03" HWADDR_PRIx
                      " = 0x%08" PRIx64 "\n", addr, value);
    }
}

static const MemoryRegionOps qcom_sdcc_ops = {
    .read = qcom_sdcc_read,
    .write = qcom_sdcc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void qcom_sdcc_reset(DeviceState *dev)
{
    QcomSdccState *s = QCOM_SDCC(dev);

    s->power = s->clock = s->cmdarg = s->cmd = s->respcmd = 0;
    memset(s->response, 0, sizeof(s->response));
    s->datatimer = s->datalength = s->datactrl = s->datacnt = 0;
    s->status = 0;
    s->mask[0] = s->mask[1] = 0;
    fifo32_reset(&s->fifo);
    s->dma_len = s->dma_pos = 0;
    qcom_sdcc_dml_reset(s);
    qcom_sdcc_update_irq(s);
}

static void qcom_sdcc_init(Object *obj)
{
    QcomSdccState *s = QCOM_SDCC(obj);

    qbus_init(&s->sdbus, sizeof(s->sdbus), TYPE_SD_BUS, DEVICE(obj),
              "sd-bus");
}

static void qcom_sdcc_realize(DeviceState *dev, Error **errp)
{
    QcomSdccState *s = QCOM_SDCC(dev);

    if (!s->bam) {
        error_setg(errp, "qcom-sdcc: 'bam' link not set");
        return;
    }
    qcom_bam_set_notify(s->bam, qcom_sdcc_bam_notify, s);
    fifo32_create(&s->fifo, QCOM_SDCC_FIFO_WORDS);
    memory_region_init_io(&s->iomem, OBJECT(s), &qcom_sdcc_ops, s,
                          TYPE_QCOM_SDCC, 0x2000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static const VMStateDescription vmstate_qcom_sdcc = {
    .name = TYPE_QCOM_SDCC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(power, QcomSdccState),
        VMSTATE_UINT32(clock, QcomSdccState),
        VMSTATE_UINT32(cmdarg, QcomSdccState),
        VMSTATE_UINT32(cmd, QcomSdccState),
        VMSTATE_UINT32(respcmd, QcomSdccState),
        VMSTATE_UINT32_ARRAY(response, QcomSdccState, 4),
        VMSTATE_UINT32(datatimer, QcomSdccState),
        VMSTATE_UINT32(datalength, QcomSdccState),
        VMSTATE_UINT32(datactrl, QcomSdccState),
        VMSTATE_UINT32(datacnt, QcomSdccState),
        VMSTATE_UINT32(status, QcomSdccState),
        VMSTATE_UINT32_ARRAY(mask, QcomSdccState, 2),
        VMSTATE_FIFO32(fifo, QcomSdccState),
        VMSTATE_UINT32_ARRAY(dml, QcomSdccState, QCOM_SDCC_DML_REGS),
        VMSTATE_BOOL(producer_active, QcomSdccState),
        VMSTATE_BOOL(consumer_active, QcomSdccState),
        VMSTATE_UINT8_ARRAY(dma_buf, QcomSdccState, QCOM_SDCC_DMA_CHUNK),
        VMSTATE_UINT32(dma_len, QcomSdccState),
        VMSTATE_UINT32(dma_pos, QcomSdccState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property qcom_sdcc_properties[] = {
    DEFINE_PROP_LINK("bam", QcomSdccState, bam, TYPE_QCOM_BAM,
                     QcomBamState *),
};

static void qcom_sdcc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = qcom_sdcc_realize;
    dc->vmsd = &vmstate_qcom_sdcc;
    device_class_set_legacy_reset(dc, qcom_sdcc_reset);
    device_class_set_props(dc, qcom_sdcc_properties);
}

static const TypeInfo qcom_sdcc_info = {
    .name = TYPE_QCOM_SDCC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(QcomSdccState),
    .instance_init = qcom_sdcc_init,
    .class_init = qcom_sdcc_class_init,
};

static void qcom_sdcc_register_types(void)
{
    type_register_static(&qcom_sdcc_info);
}

type_init(qcom_sdcc_register_types)
