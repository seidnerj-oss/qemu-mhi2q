/*
 * Qualcomm BAM (Bus Access Manager) DMA engine
 *
 * Each pipe moves data between a peripheral and system memory through a
 * ring of 8-byte descriptors (32-bit address, 16-bit size, 16-bit flags)
 * at P_DESC_FIFO_ADDR. Software publishes descriptors by writing the new
 * ring offset to P_EVNT_REG; the engine reports its own position in
 * P_SW_OFSTS. Peripherals attached to the BAM (such as the SDCC data mover)
 * push and pull data with qcom_bam_produce() and qcom_bam_consume().
 *
 * A descriptor can also hold commands: register accesses that the BAM makes
 * in its peripheral. The peripheral takes them with qcom_bam_peek_command()
 * and ends each with qcom_bam_complete_command().
 *
 * The registers have the v1.3 layout, or with the property "layout-v1-7" the
 * v1.7 one, which has the same registers at other offsets.
 *
 * Not modeled: BAM-to-BAM mode, data FIFOs, event generation thresholds,
 * the inactivity timer and execution environments other than the one in the
 * property "ee".
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/dma/qcom_bam.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "trace.h"

#define R_BAM_CTRL              0xf80
#define R_BAM_REVISION          0xf84
#define R_BAM_DESC_CNT_TRSHLD   0xf88
#define R_BAM_IRQ_SRCS          0xf8c
#define R_BAM_IRQ_SRCS_MSK      0xf90
#define R_BAM_IRQ_STTS          0xf94
#define R_BAM_IRQ_CLR           0xf98
#define R_BAM_IRQ_EN            0xf9c
#define R_BAM_IRQ_SRCS_UNMASKED 0xfb0
#define R_BAM_NUM_PIPES         0xfbc
#define R_BAM_CNFG_BITS         0xffc
#define R_BAM_IRQ_SRCS_EE       0x1800
#define R_BAM_IRQ_SRCS_MSK_EE   0x1804
#define R_BAM_IRQ_SRCS_UNMSK_EE 0x1808
#define R_BAM_PIPE_ATTR_EE      0x180c
#define EE_STRIDE               0x80

/* Per pipe, at n * 0x80 */
#define PIPE_STRIDE             0x80
#define R_P_CTRL                0x00
#define R_P_RST                 0x04
#define R_P_HALT                0x08
#define R_P_IRQ_STTS            0x10
#define R_P_IRQ_CLR             0x14
#define R_P_IRQ_EN              0x18

/* Per pipe, at 0x1000 + n * 0x40 */
#define EVNT_BASE               0x1000
#define EVNT_STRIDE             0x40
#define R_P_SW_OFSTS            0x00
#define R_P_EVNT_REG            0x18
#define R_P_DESC_FIFO_ADDR      0x1c
#define R_P_FIFO_SIZES          0x20
#define R_P_DATA_FIFO_ADDR      0x24
#define R_P_EVNT_GEN_TRSHLD     0x28
#define R_P_EVNT_DEST_ADDR      0x2c

/* The v1.7 layout: the same registers, spread over more pages */
#define V1_7_EE_BASE            0x3000
#define V1_7_PIPE_BASE          0x13000
#define V1_7_PAGE               0x1000
#define V1_7_EVNT               0x800

static const struct {
    uint16_t v1_7;
    uint16_t v1_3;
} v1_7_regs[] = {
    { 0x0000, R_BAM_CTRL },
    { 0x0008, R_BAM_DESC_CNT_TRSHLD },
    { 0x0014, R_BAM_IRQ_STTS },
    { 0x0018, R_BAM_IRQ_CLR },
    { 0x001c, R_BAM_IRQ_EN },
    { 0x007c, R_BAM_CNFG_BITS },
    { 0x1000, R_BAM_REVISION },
    { 0x1008, R_BAM_NUM_PIPES },
    { 0x3010, R_BAM_IRQ_SRCS },
    { 0x3014, R_BAM_IRQ_SRCS_MSK },
    { 0x3018, R_BAM_IRQ_SRCS_UNMASKED },
};

#define BAM_CTRL_SW_RST         BIT(0)
#define BAM_CTRL_EN             BIT(1)
#define BAM_IRQ_SRCS_BAM        BIT(31)

#define PIPE_ATTR_ENABLED       BIT(31)
#define P_CTRL_EN               BIT(1)

#define P_IRQ_PRCSD_DESC        BIT(0)
#define P_IRQ_OUT_OF_DESC       BIT(3)
#define P_IRQ_TRNSFR_END        BIT(5)

#define DESC_SIZE               8
#define DESC_FLAG_CMD           BIT(11)
#define DESC_FLAG_EOT           BIT(14)
#define DESC_FLAG_INT           BIT(15)

/* One command: address and opcode, data, mask, and a reserved word */
#define COMMAND_SIZE            16
#define COMMAND_ADDR_MASK       0xffffff
#define COMMAND_READ            BIT(24)

typedef struct QcomBamDesc {
    uint32_t addr;
    uint16_t size;
    uint16_t flags;
} QcomBamDesc;

/*
 * Descriptors only lead to memory.  Without this, one that names a register
 * of the BAM or its peripheral would change their state during a transfer.
 * Only address_space_read() and address_space_write() check this.
 */
static const MemTxAttrs bam_attrs = { .memory = true };

static uint32_t qcom_bam_pipe_srcs(QcomBamState *s)
{
    uint32_t srcs = 0;

    for (unsigned i = 0; i < s->num_pipes; i++) {
        if (s->pipe[i].irq_sts & s->pipe[i].irq_en) {
            srcs |= BIT(i);
        }
    }
    return srcs;
}

static void qcom_bam_update_irq(QcomBamState *s)
{
    int level = !!(qcom_bam_pipe_srcs(s) & s->irq_srcs_msk);

    trace_qcom_bam_irq(level);
    qemu_set_irq(s->irq, level);
}

static void qcom_bam_pipe_reset(QcomBamPipe *p)
{
    memset(p, 0, sizeof(*p));
}

static void qcom_bam_reset(DeviceState *dev)
{
    QcomBamState *s = QCOM_BAM(dev);

    s->ctrl = s->enabled ? BAM_CTRL_EN : 0;
    s->desc_cnt_trshld = 0;
    s->irq_en = 0;
    s->irq_srcs_msk = 0;
    s->cnfg_bits = 0;
    for (unsigned i = 0; i < QCOM_BAM_MAX_PIPES; i++) {
        qcom_bam_pipe_reset(&s->pipe[i]);
    }
    qcom_bam_update_irq(s);
}

void qcom_bam_set_notify(QcomBamState *s, QcomBamNotify *notify, void *opaque)
{
    s->notify = notify;
    s->notify_opaque = opaque;
}

static void qcom_bam_notify(QcomBamState *s, unsigned pipe)
{
    if (s->notify) {
        s->notify(s->notify_opaque, pipe);
    }
}

/* The pipe to use for a transfer, or NULL if it cannot move data now. */
static QcomBamPipe *qcom_bam_active_pipe(QcomBamState *s, unsigned pipe)
{
    QcomBamPipe *p;

    if (pipe >= s->num_pipes || !(s->ctrl & BAM_CTRL_EN)) {
        return NULL;
    }
    p = &s->pipe[pipe];
    if (!(p->ctrl & P_CTRL_EN) || !(p->fifo_sizes & 0xffff)) {
        return NULL;
    }
    return p;
}

static void qcom_bam_read_desc(QcomBamState *s, QcomBamPipe *p,
                               QcomBamDesc *d)
{
    uint8_t raw[DESC_SIZE];

    address_space_read(&s->dma_as, p->desc_fifo_addr + p->sw_ofsts,
                       bam_attrs, raw, sizeof(raw));
    d->addr = ldl_le_p(raw);
    d->size = lduw_le_p(raw + 4);
    d->flags = lduw_le_p(raw + 6);
    /* The guest may rewrite a descriptor the engine has started on. */
    p->desc_done = MIN(p->desc_done, d->size);
}

/* Retire the head descriptor and raise the interrupts it asks for. */
static void qcom_bam_retire_desc(QcomBamPipe *p, const QcomBamDesc *d,
                                 bool eot)
{
    uint32_t ring = p->fifo_sizes & 0xffff;

    p->sw_ofsts = (p->sw_ofsts + DESC_SIZE) % ring;
    p->desc_done = 0;
    if (d->flags & DESC_FLAG_INT) {
        p->irq_sts |= P_IRQ_PRCSD_DESC;
    }
    if (eot || (d->flags & DESC_FLAG_EOT)) {
        p->irq_sts |= P_IRQ_TRNSFR_END;
    }
}

size_t qcom_bam_produce(QcomBamState *s, unsigned pipe, const void *buf,
                        size_t len, bool eot)
{
    QcomBamPipe *p = qcom_bam_active_pipe(s, pipe);
    const uint8_t *src = buf;
    size_t done = 0;
    QcomBamDesc d;

    if (!p) {
        return 0;
    }
    if (!len && !(eot && p->desc_done)) {
        return 0;
    }
    while (p->sw_ofsts != p->evnt_reg) {
        size_t n;

        qcom_bam_read_desc(s, p, &d);
        n = MIN(len - done, d.size - p->desc_done);
        address_space_write(&s->dma_as, d.addr + p->desc_done,
                            bam_attrs, src + done, n);
        p->desc_done += n;
        done += n;
        if (p->desc_done == d.size) {
            qcom_bam_retire_desc(p, &d, eot && done == len);
        } else if (eot && done == len) {
            /* A short transfer closes the descriptor with its real size. */
            uint16_t size = cpu_to_le16(p->desc_done);

            address_space_write(&s->dma_as,
                                p->desc_fifo_addr + p->sw_ofsts + 4,
                                bam_attrs, &size, sizeof(size));
            qcom_bam_retire_desc(p, &d, true);
        }
        if (done == len) {
            break;
        }
    }
    if (done < len) {
        p->irq_sts |= P_IRQ_OUT_OF_DESC;
    }
    trace_qcom_bam_produce(pipe, len, done, eot, p->sw_ofsts, p->evnt_reg);
    qcom_bam_update_irq(s);
    return done;
}

size_t qcom_bam_consume(QcomBamState *s, unsigned pipe, void *buf,
                        size_t len, bool *eot)
{
    QcomBamPipe *p = qcom_bam_active_pipe(s, pipe);
    uint8_t *dst = buf;
    size_t done = 0;
    QcomBamDesc d;

    *eot = false;
    if (!p) {
        return 0;
    }
    while (done < len && p->sw_ofsts != p->evnt_reg) {
        size_t n;

        qcom_bam_read_desc(s, p, &d);
        n = MIN(len - done, d.size - p->desc_done);
        address_space_read(&s->dma_as, d.addr + p->desc_done,
                           bam_attrs, dst + done, n);
        p->desc_done += n;
        done += n;
        if (p->desc_done == d.size) {
            qcom_bam_retire_desc(p, &d, false);
            if (d.flags & DESC_FLAG_EOT) {
                *eot = true;
                break;
            }
        }
    }
    qcom_bam_update_irq(s);
    return done;
}

bool qcom_bam_peek_command(QcomBamState *s, unsigned pipe, QcomBamCommand *c)
{
    QcomBamPipe *p = qcom_bam_active_pipe(s, pipe);
    uint8_t raw[COMMAND_SIZE];
    QcomBamDesc d;

    if (!p) {
        return false;
    }
    for (unsigned left = (p->fifo_sizes & 0xffff) / DESC_SIZE;
         left && p->sw_ofsts != p->evnt_reg; left--) {
        qcom_bam_read_desc(s, p, &d);
        if ((d.flags & DESC_FLAG_CMD) &&
            d.size - p->desc_done >= COMMAND_SIZE) {
            address_space_read(&s->dma_as, d.addr + p->desc_done,
                               bam_attrs, raw, sizeof(raw));
            c->addr = ldl_le_p(raw) & COMMAND_ADDR_MASK;
            c->is_read = ldl_le_p(raw) & COMMAND_READ;
            c->data = ldl_le_p(raw + 4);
            c->mask = ldl_le_p(raw + 8);
            return true;
        }
        if (d.size != p->desc_done) {
            qemu_log_mask(LOG_GUEST_ERROR, "qcom-bam: pipe %u: descriptor "
                          "without commands: size %u flags 0x%04x\n",
                          pipe, d.size, d.flags);
        }
        qcom_bam_retire_desc(p, &d, false);
        qcom_bam_update_irq(s);
    }
    return false;
}

void qcom_bam_complete_command(QcomBamState *s, unsigned pipe, uint32_t value)
{
    QcomBamPipe *p = qcom_bam_active_pipe(s, pipe);
    QcomBamCommand c;
    QcomBamDesc d;

    /* The guest may have reset the pipe while the command was running. */
    if (!qcom_bam_peek_command(s, pipe, &c)) {
        return;
    }
    if (c.is_read) {
        uint32_t data = cpu_to_le32(value & c.mask);

        address_space_write(&s->dma_as, c.data, bam_attrs, &data, sizeof(data));
    }
    qcom_bam_read_desc(s, p, &d);
    p->desc_done += COMMAND_SIZE;
    if (p->desc_done == d.size) {
        qcom_bam_retire_desc(p, &d, false);
    }
    qcom_bam_update_irq(s);
}

static uint64_t qcom_bam_pipe_read(QcomBamState *s, unsigned n, hwaddr reg)
{
    QcomBamPipe *p = &s->pipe[n];

    switch (reg) {
    case R_P_CTRL:
        return p->ctrl;
    case R_P_IRQ_STTS:
        return p->irq_sts;
    case R_P_IRQ_EN:
        return p->irq_en;
    case R_P_RST:
    case R_P_HALT:
    case R_P_IRQ_CLR:
        return 0;
    }
    qemu_log_mask(LOG_UNIMP, "qcom-bam: pipe %u read 0x%02" HWADDR_PRIx "\n",
                  n, reg);
    return 0;
}

static uint64_t qcom_bam_evnt_read(QcomBamState *s, unsigned n, hwaddr reg)
{
    QcomBamPipe *p = &s->pipe[n];

    switch (reg) {
    case R_P_SW_OFSTS:
        return p->sw_ofsts;
    case R_P_EVNT_REG:
        return p->evnt_reg;
    case R_P_DESC_FIFO_ADDR:
        return p->desc_fifo_addr;
    case R_P_FIFO_SIZES:
        return p->fifo_sizes;
    case R_P_DATA_FIFO_ADDR:
        return p->data_fifo_addr;
    case R_P_EVNT_GEN_TRSHLD:
        return p->evnt_gen_trshld;
    case R_P_EVNT_DEST_ADDR:
        return p->evnt_dest_addr;
    }
    qemu_log_mask(LOG_UNIMP, "qcom-bam: pipe %u read 0x1%03" HWADDR_PRIx "\n",
                  n, reg);
    return 0;
}

/* Registers of execution environment 0 stand for those of the one in use. */
static hwaddr qcom_bam_reg(QcomBamState *s, hwaddr addr)
{
    hwaddr reg, ee_base = s->layout_v1_7 ? V1_7_EE_BASE : R_BAM_IRQ_SRCS_EE;
    hwaddr ee_stride = s->layout_v1_7 ? V1_7_PAGE : EE_STRIDE;

    reg = addr - ee_base - s->ee * ee_stride;
    if (addr >= ee_base && reg <= R_BAM_PIPE_ATTR_EE - R_BAM_IRQ_SRCS_EE) {
        return R_BAM_IRQ_SRCS_EE + reg;
    }
    if (!s->layout_v1_7) {
        return addr;
    }
    if (addr >= V1_7_PIPE_BASE) {
        unsigned n = (addr - V1_7_PIPE_BASE) / V1_7_PAGE;

        reg = (addr - V1_7_PIPE_BASE) % V1_7_PAGE;
        if (reg < PIPE_STRIDE) {
            return n * PIPE_STRIDE + reg;
        }
        if (reg >= V1_7_EVNT && reg < V1_7_EVNT + EVNT_STRIDE) {
            return EVNT_BASE + n * EVNT_STRIDE + reg - V1_7_EVNT;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(v1_7_regs); i++) {
        if (v1_7_regs[i].v1_7 == addr) {
            return v1_7_regs[i].v1_3;
        }
    }
    return HWADDR_MAX;
}

static uint64_t qcom_bam_read(void *opaque, hwaddr offset, unsigned size)
{
    QcomBamState *s = opaque;
    hwaddr addr = qcom_bam_reg(s, offset);
    uint32_t srcs = qcom_bam_pipe_srcs(s);

    if (addr < s->num_pipes * PIPE_STRIDE) {
        return qcom_bam_pipe_read(s, addr / PIPE_STRIDE, addr % PIPE_STRIDE);
    }
    if (addr >= EVNT_BASE && addr < EVNT_BASE + s->num_pipes * EVNT_STRIDE) {
        return qcom_bam_evnt_read(s, (addr - EVNT_BASE) / EVNT_STRIDE,
                                  (addr - EVNT_BASE) % EVNT_STRIDE);
    }
    switch (addr) {
    case R_BAM_CTRL:
        return s->ctrl;
    case R_BAM_REVISION:
        return s->revision;
    case R_BAM_DESC_CNT_TRSHLD:
        return s->desc_cnt_trshld;
    case R_BAM_IRQ_SRCS:
    case R_BAM_IRQ_SRCS_EE:
        return srcs & s->irq_srcs_msk;
    case R_BAM_IRQ_SRCS_UNMASKED:
    case R_BAM_IRQ_SRCS_UNMSK_EE:
        return srcs;
    case R_BAM_IRQ_SRCS_MSK:
    case R_BAM_IRQ_SRCS_MSK_EE:
        return s->irq_srcs_msk;
    case R_BAM_PIPE_ATTR_EE:
        /* Which pipes belong to others is not modeled. */
        return (s->ctrl & BAM_CTRL_EN ? PIPE_ATTR_ENABLED : 0) |
               MAKE_64BIT_MASK(0, s->num_pipes);
    case R_BAM_IRQ_STTS:
    case R_BAM_IRQ_CLR:
        return 0;
    case R_BAM_IRQ_EN:
        return s->irq_en;
    case R_BAM_NUM_PIPES:
        return s->num_pipes;
    case R_BAM_CNFG_BITS:
        return s->cnfg_bits;
    }
    qemu_log_mask(LOG_UNIMP, "qcom-bam: read 0x%04" HWADDR_PRIx "\n", offset);
    return 0;
}

static void qcom_bam_pipe_write(QcomBamState *s, unsigned n, hwaddr reg,
                                uint32_t value)
{
    QcomBamPipe *p = &s->pipe[n];

    switch (reg) {
    case R_P_CTRL:
        p->ctrl = value;
        qcom_bam_notify(s, n);
        return;
    case R_P_RST:
        /*
         * Linux pulses this (1 then 0); QNX startup writes only 1 and then
         * enables the pipe, so treat any write of 1 as a reset pulse.
         */
        if (value & 1) {
            qcom_bam_pipe_reset(p);
        }
        return;
    case R_P_HALT:
        return;
    case R_P_IRQ_CLR:
        p->irq_sts &= ~value;
        return;
    case R_P_IRQ_EN:
        p->irq_en = value;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "qcom-bam: pipe %u write 0x%02" HWADDR_PRIx
                  " = 0x%08x\n", n, reg, value);
}

static void qcom_bam_evnt_write(QcomBamState *s, unsigned n, hwaddr reg,
                                uint32_t value)
{
    QcomBamPipe *p = &s->pipe[n];

    switch (reg) {
    case R_P_SW_OFSTS:
        return;
    case R_P_EVNT_REG:
        p->evnt_reg = value & 0xffff;
        qcom_bam_notify(s, n);
        return;
    case R_P_DESC_FIFO_ADDR:
        p->desc_fifo_addr = value;
        return;
    case R_P_FIFO_SIZES:
        p->fifo_sizes = value;
        return;
    case R_P_DATA_FIFO_ADDR:
        p->data_fifo_addr = value;
        return;
    case R_P_EVNT_GEN_TRSHLD:
        p->evnt_gen_trshld = value;
        return;
    case R_P_EVNT_DEST_ADDR:
        p->evnt_dest_addr = value;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "qcom-bam: pipe %u write 0x1%03" HWADDR_PRIx
                  " = 0x%08x\n", n, reg, value);
}

static void qcom_bam_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    QcomBamState *s = opaque;
    hwaddr addr = qcom_bam_reg(s, offset);

    trace_qcom_bam_reg_write(offset, value);
    if (addr < s->num_pipes * PIPE_STRIDE) {
        qcom_bam_pipe_write(s, addr / PIPE_STRIDE, addr % PIPE_STRIDE, value);
    } else if (addr >= EVNT_BASE &&
               addr < EVNT_BASE + s->num_pipes * EVNT_STRIDE) {
        qcom_bam_evnt_write(s, (addr - EVNT_BASE) / EVNT_STRIDE,
                            (addr - EVNT_BASE) % EVNT_STRIDE, value);
    } else {
        switch (addr) {
        case R_BAM_CTRL:
            if (value & BAM_CTRL_SW_RST) {
                qcom_bam_reset(DEVICE(s));
            }
            s->ctrl = value & ~BAM_CTRL_SW_RST;
            break;
        case R_BAM_DESC_CNT_TRSHLD:
            s->desc_cnt_trshld = value;
            break;
        case R_BAM_IRQ_SRCS_MSK:
        case R_BAM_IRQ_SRCS_MSK_EE:
            s->irq_srcs_msk = value;
            break;
        case R_BAM_IRQ_CLR:
            break;
        case R_BAM_IRQ_EN:
            s->irq_en = value;
            break;
        case R_BAM_CNFG_BITS:
            s->cnfg_bits = value;
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "qcom-bam: write 0x%04" HWADDR_PRIx
                          " = 0x%08" PRIx64 "\n", offset, value);
            return;
        }
    }
    qcom_bam_update_irq(s);
}

static const MemoryRegionOps qcom_bam_ops = {
    .read = qcom_bam_read,
    .write = qcom_bam_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void qcom_bam_realize(DeviceState *dev, Error **errp)
{
    QcomBamState *s = QCOM_BAM(dev);

    if (!s->dma_mr) {
        error_setg(errp, "qcom-bam: 'memory' link not set");
        return;
    }
    if (!s->num_pipes || s->num_pipes > QCOM_BAM_MAX_PIPES) {
        error_setg(errp, "qcom-bam: num-pipes must be 1..%d",
                   QCOM_BAM_MAX_PIPES);
        return;
    }
    address_space_init(&s->dma_as, s->dma_mr, "qcom-bam");
    memory_region_init_io(&s->iomem, OBJECT(s), &qcom_bam_ops, s,
                          TYPE_QCOM_BAM, s->layout_v1_7 ?
                          V1_7_PIPE_BASE + s->num_pipes * V1_7_PAGE : 0x8000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static const VMStateDescription vmstate_qcom_bam_pipe = {
    .name = "qcom-bam-pipe",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, QcomBamPipe),
        VMSTATE_UINT32(irq_sts, QcomBamPipe),
        VMSTATE_UINT32(irq_en, QcomBamPipe),
        VMSTATE_UINT32(evnt_reg, QcomBamPipe),
        VMSTATE_UINT32(sw_ofsts, QcomBamPipe),
        VMSTATE_UINT32(desc_fifo_addr, QcomBamPipe),
        VMSTATE_UINT32(fifo_sizes, QcomBamPipe),
        VMSTATE_UINT32(data_fifo_addr, QcomBamPipe),
        VMSTATE_UINT32(evnt_gen_trshld, QcomBamPipe),
        VMSTATE_UINT32(evnt_dest_addr, QcomBamPipe),
        VMSTATE_UINT32(desc_done, QcomBamPipe),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_qcom_bam = {
    .name = TYPE_QCOM_BAM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, QcomBamState),
        VMSTATE_UINT32(desc_cnt_trshld, QcomBamState),
        VMSTATE_UINT32(irq_en, QcomBamState),
        VMSTATE_UINT32(irq_srcs_msk, QcomBamState),
        VMSTATE_UINT32(cnfg_bits, QcomBamState),
        VMSTATE_STRUCT_ARRAY(pipe, QcomBamState, QCOM_BAM_MAX_PIPES, 1,
                             vmstate_qcom_bam_pipe, QcomBamPipe),
        VMSTATE_END_OF_LIST()
    }
};

static const Property qcom_bam_properties[] = {
    DEFINE_PROP_UINT32("num-pipes", QcomBamState, num_pipes, 0),
    DEFINE_PROP_BOOL("layout-v1-7", QcomBamState, layout_v1_7, false),
    DEFINE_PROP_UINT32("revision", QcomBamState, revision, 0),
    /* Another processor, which is not modeled, has turned the BAM on. */
    DEFINE_PROP_BOOL("enabled", QcomBamState, enabled, false),
    DEFINE_PROP_UINT8("ee", QcomBamState, ee, 0),
    DEFINE_PROP_LINK("memory", QcomBamState, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void qcom_bam_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = qcom_bam_realize;
    dc->vmsd = &vmstate_qcom_bam;
    device_class_set_legacy_reset(dc, qcom_bam_reset);
    device_class_set_props(dc, qcom_bam_properties);
}

static const TypeInfo qcom_bam_info = {
    .name = TYPE_QCOM_BAM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(QcomBamState),
    .class_init = qcom_bam_class_init,
};

static void qcom_bam_register_types(void)
{
    type_register_static(&qcom_bam_info);
}

type_init(qcom_bam_register_types)
