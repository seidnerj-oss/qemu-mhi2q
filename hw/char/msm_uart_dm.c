/*
 * Qualcomm MSM UART_DM (GSBI UART, data mover variant, register layout v1.3)
 *
 * The transmitter is modeled as an always-empty FIFO: characters written to
 * TF go straight to the chardev, and TX_READY is raised once the number of
 * characters announced in NCF_TX has been written. The receiver keeps a
 * byte FIFO that RF drains four characters at a time; RXSTALE is raised as
 * soon as input arrives, as if the stale timer had already expired, and
 * also when the stale event is enabled or re-armed (STALE_ENABLE, a DMRX
 * write) while characters are still waiting, since the hardware timer would
 * expire for those too.
 *
 * A stale event flushes the waiting characters, up to the count armed in
 * DMRX, as one transfer: RX_TOTAL_SNAP counts them and the last RF word of
 * the transfer holds only its 1-3 tail characters, so characters that arrive
 * while the guest reads it start a new word, as on hardware. The snapshot
 * stays fixed until the guest re-arms.
 *
 * A full FIFO holds the chardev back until the guest reads RF: the chardev
 * delivers at host speed, so dropping input as an overrun would lose bytes
 * that no real line at the guest's baud rate would. A guest that misses an
 * interrupt does not stall it for good, since every new cause pulses the
 * line. No overrun or other receive error is modeled.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/char/msm_uart_dm.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "trace.h"

#define R_MR1           0x00
#define R_MR2           0x04
#define R_SR_CSR        0x08    /* read: SR, write: CSR */
#define R_CR_MISR       0x10    /* read: MISR, write: CR */
#define R_IMR_ISR       0x14    /* read: ISR, write: IMR */
#define R_IPR           0x18
#define R_TFWR          0x1c
#define R_RFWR          0x20
#define R_HCR           0x24
#define R_DMRX          0x34
#define R_RX_TOTAL_SNAP 0x38
#define R_DMEN          0x3c
#define R_NCF_TX        0x40
#define R_BADR          0x44
#define R_TXFS          0x4c
#define R_RXFS          0x50
#define R_TF_RF         0x70    /* 0x70..0x7c: four FIFO words */

#define SR_RXRDY        BIT(0)
#define SR_TXRDY        BIT(2)
#define SR_TXEMT        BIT(3)

#define ISR_TXLEV       BIT(0)
#define ISR_RXSTALE     BIT(3)
#define ISR_RXLEV       BIT(4)
#define ISR_TX_READY    BIT(7)

#define CR_RX_EN        BIT(0)
#define CR_RX_DIS       BIT(1)
#define CR_TX_EN        BIT(2)
#define CR_TX_DIS       BIT(3)
#define CR_CMD(v)       (((v) >> 4) & 0xff)

enum {
    CMD_RESET_RX = 1,
    CMD_RESET_TX = 2,
    CMD_RESET_STALE = 8,
    CMD_RESET_TX_READY = 0x30,
    CMD_FORCE_STALE = 0x40,
    CMD_STALE_ENABLE = 0x50,
    CMD_STALE_DISABLE = 0x60,
};

static void msm_uart_dm_update(MSMUartDMState *s)
{
    uint32_t isr = s->isr & ~(ISR_TXLEV | ISR_RXLEV);
    uint32_t causes;
    bool was, level;

    /* The modeled TX FIFO is always empty, so it is always below TFWR. */
    isr |= ISR_TXLEV;
    if (s->rx_count && s->rx_count / 4 >= MAX(s->rfwr, 1)) {
        isr |= ISR_RXLEV;
    }
    s->isr = isr;
    causes = s->isr & s->imr;
    level = causes != 0;
    was = s->irq_causes != 0;
    /*
     * The guest configures this interrupt edge-triggered. A cause that
     * appears while the line is already high (TX_READY from another CPU
     * holding it while the RX handler clears and re-arms RXSTALE) gives
     * no edge, and the event is lost for good. On hardware such events
     * are spread out in time and the line drops between them; here each
     * new cause pulses the line instead.
     */
    if (was && (causes & ~s->irq_causes)) {
        trace_msm_uart_dm_irq(s->iomem.addr, 0, s->isr, s->imr, s->rx_count);
        qemu_set_irq(s->irq, 0);
        was = false;
    }
    if (level != was) {
        trace_msm_uart_dm_irq(s->iomem.addr, level, s->isr, s->imr,
                              s->rx_count);
    }
    s->irq_causes = causes;
    qemu_set_irq(s->irq, level);
}

/* End the current transfer: everything waiting is readable, tail included. */
static void msm_uart_dm_stale(MSMUartDMState *s, const char *why)
{
    /*
     * A transfer ends at the character count armed in DMRX; characters
     * beyond it wait for the next transfer (the guest's DMRX re-arm). The
     * QNX driver arms 256 and reads RX_TOTAL_SNAP / 4 words, so a snapshot
     * above DMRX would hand it more than one transfer. DMRX 0 (never armed)
     * does not limit the transfer.
     */
    uint32_t armed = s->dmrx & 0xffffff;

    s->rx_snap = armed ? MIN(s->rx_count, armed) : s->rx_count;
    s->rx_flushed = s->rx_snap;
    s->isr |= ISR_RXSTALE;
    trace_msm_uart_dm_stale(s->iomem.addr, why, s->rx_snap);
}

/* The stale timer runs out for characters already waiting in the FIFO. */
static void msm_uart_dm_stale_pending(MSMUartDMState *s)
{
    if (s->stale_enabled && s->rx_count) {
        msm_uart_dm_stale(s, "pending");
    }
}

static void msm_uart_dm_command(MSMUartDMState *s, uint32_t value)
{
    if (value & CR_RX_EN) {
        s->rx_enabled = true;
    }
    if (value & CR_RX_DIS) {
        s->rx_enabled = false;
    }
    if (value & CR_TX_EN) {
        s->tx_enabled = true;
    }
    if (value & CR_TX_DIS) {
        s->tx_enabled = false;
    }

    switch (CR_CMD(value)) {
    case 0:
        break;
    case CMD_RESET_RX:
        s->rx_head = s->rx_count = s->rx_flushed = 0;
        s->isr &= ~ISR_RXSTALE;
        qemu_chr_fe_accept_input(&s->chr);
        break;
    case CMD_RESET_TX:
        s->tx_remaining = 0;
        break;
    case CMD_RESET_STALE:
        s->isr &= ~ISR_RXSTALE;
        break;
    case CMD_RESET_TX_READY:
        s->isr &= ~ISR_TX_READY;
        break;
    case CMD_FORCE_STALE:
        msm_uart_dm_stale(s, "force");
        break;
    case CMD_STALE_ENABLE:
        s->stale_enabled = true;
        msm_uart_dm_stale_pending(s);
        break;
    case CMD_STALE_DISABLE:
        s->stale_enabled = false;
        break;
    default:
        /* Break, error, CTS and RFR commands have no effect on a chardev. */
        break;
    }
}

static uint32_t msm_uart_dm_pop(MSMUartDMState *s)
{
    uint32_t word = 0;
    /* The last word of a flushed transfer holds only its tail. */
    unsigned n = s->rx_flushed ? MIN(s->rx_flushed, 4) : 4;

    s->rx_flushed -= s->rx_flushed ? n : 0;
    for (int i = 0; i < n && s->rx_count; i++) {
        word |= (uint32_t)s->rx_fifo[s->rx_head] << (8 * i);
        s->rx_head = (s->rx_head + 1) % MSM_UART_DM_FIFO_SIZE;
        s->rx_count--;
    }
    trace_msm_uart_dm_rf(s->iomem.addr, word, s->rx_count);
    qemu_chr_fe_accept_input(&s->chr);
    return word;
}

/*
 * Version 1.4 has its registers at new offsets too.  See the "msm_serial"
 * driver of Linux and its early console.
 */
static hwaddr msm_uart_dm_old_offset(hwaddr addr, bool is_write)
{
    switch (addr) {
    case 0xa0:                  /* CSR */
        return is_write ? R_SR_CSR : addr;
    case 0xa4:                  /* SR */
        return is_write ? addr : R_SR_CSR;
    case 0xa8:                  /* CR */
        return is_write ? R_CR_MISR : addr;
    case 0xac:                  /* MISR */
        return is_write ? addr : R_CR_MISR;
    case 0xb0:                  /* IMR */
        return is_write ? R_IMR_ISR : addr;
    case 0xb4:                  /* ISR */
        return is_write ? addr : R_IMR_ISR;
    case 0xbc:                  /* RX_TOTAL_SNAP */
        return is_write ? addr : R_RX_TOTAL_SNAP;
    case 0x100 ... 0x13c:       /* TF */
        return is_write ? R_TF_RF : addr;
    case 0x140 ... 0x17c:       /* RF */
        return is_write ? addr : R_TF_RF;
    }
    return addr;
}

static uint64_t msm_uart_dm_read(void *opaque, hwaddr addr, unsigned size)
{
    MSMUartDMState *s = opaque;
    uint64_t value = 0;

    addr = msm_uart_dm_old_offset(addr, false);
    switch (addr) {
    case R_MR1:
        value = s->mr1;
        break;
    case R_MR2:
        value = s->mr2;
        break;
    case R_SR_CSR:
        value = SR_TXRDY | SR_TXEMT | (s->rx_count ? SR_RXRDY : 0);
        break;
    case R_CR_MISR:
        value = s->isr & s->imr;
        break;
    case R_IMR_ISR:
        value = s->isr;
        break;
    case R_IPR:
        value = s->ipr;
        break;
    case R_TFWR:
        value = s->tfwr;
        break;
    case R_RFWR:
        value = s->rfwr;
        break;
    case R_HCR:
        value = s->hcr;
        break;
    case R_DMRX:
        value = s->dmrx;
        break;
    case R_RX_TOTAL_SNAP:
        value = s->rx_snap;
        break;
    case R_DMEN:
        value = s->dmen;
        break;
    case R_NCF_TX:
        value = s->tx_remaining;
        break;
    case R_BADR:
        value = s->badr;
        break;
    case R_TXFS:
        value = 0;
        break;
    case R_RXFS:
        /*
         * Full words: state LSB in bits 0-6, MSB from bit 14 up (a full
         * FIFO holds 128 words, one more than bits 0-6 can count);
         * leftover bytes of a partial word in bits 7-9.
         */
        value = ((s->rx_count / 4) & 0x7f) | ((s->rx_count / 4) >> 7 << 14) |
                ((s->rx_count % 4) << 7);
        break;
    case R_TF_RF ... R_TF_RF + 0xc:
        value = msm_uart_dm_pop(s);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "msm-uart-dm: read of 0x%" HWADDR_PRIx "\n",
                      addr);
        break;
    }
    if (addr < R_TF_RF) {
        trace_msm_uart_dm_read(s->iomem.addr, addr, value);
    }
    msm_uart_dm_update(s);
    return value;
}

static void msm_uart_dm_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    MSMUartDMState *s = opaque;

    addr = msm_uart_dm_old_offset(addr, true);
    if (addr < R_TF_RF) {
        trace_msm_uart_dm_write(s->iomem.addr, addr, value);
    }
    switch (addr) {
    case R_MR1:
        s->mr1 = value;
        break;
    case R_MR2:
        s->mr2 = value;
        break;
    case R_SR_CSR:
        s->csr = value;
        break;
    case R_CR_MISR:
        msm_uart_dm_command(s, value);
        break;
    case R_IMR_ISR:
        s->imr = value;
        break;
    case R_IPR:
        s->ipr = value;
        break;
    case R_TFWR:
        s->tfwr = value;
        break;
    case R_RFWR:
        s->rfwr = value;
        break;
    case R_HCR:
        s->hcr = value;
        break;
    case R_DMRX:
        s->dmrx = value;
        s->rx_snap = 0;
        msm_uart_dm_stale_pending(s);
        break;
    case R_DMEN:
        s->dmen = value;
        break;
    case R_NCF_TX:
        s->tx_remaining = value & 0xffffff;
        break;
    case R_BADR:
        s->badr = value;
        break;
    case R_TF_RF ... R_TF_RF + 0xc: {
        uint8_t bytes[4];
        unsigned n = MIN(s->tx_remaining, 4);

        for (unsigned i = 0; i < n; i++) {
            bytes[i] = value >> (8 * i);
        }
        if (n) {
            /* Drop output when the transmitter is disabled, like hardware. */
            if (s->tx_enabled) {
                qemu_chr_fe_write_all(&s->chr, bytes, n);
            }
            s->tx_remaining -= n;
            if (!s->tx_remaining) {
                s->isr |= ISR_TX_READY;
            }
        }
        break;
    }
    default:
        qemu_log_mask(LOG_UNIMP, "msm-uart-dm: write 0x%" PRIx64
                      " to 0x%" HWADDR_PRIx "\n", value, addr);
        break;
    }
    msm_uart_dm_update(s);
}

static const MemoryRegionOps msm_uart_dm_ops = {
    .read = msm_uart_dm_read,
    .write = msm_uart_dm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* The QNX kernel's debug output callout polls SR with byte loads. */
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static int msm_uart_dm_can_receive(void *opaque)
{
    MSMUartDMState *s = opaque;

    if (!s->rx_enabled) {
        return 0;
    }
    /*
     * A full FIFO takes nothing more; RF reads resume input through
     * qemu_chr_fe_accept_input(). The chardev delivers at host speed, so
     * dropping here would lose bytes no real line at the guest's baud rate
     * loses.
     */
    return MSM_UART_DM_FIFO_SIZE - s->rx_count;
}

static void msm_uart_dm_receive(void *opaque, const uint8_t *buf, int size)
{
    MSMUartDMState *s = opaque;

    /* can_receive never offers more than the free FIFO space. */
    assert(size <= MSM_UART_DM_FIFO_SIZE - s->rx_count);
    for (int i = 0; i < size; i++) {
        s->rx_fifo[(s->rx_head + s->rx_count) % MSM_UART_DM_FIFO_SIZE] = buf[i];
        s->rx_count++;
    }
    trace_msm_uart_dm_receive(s->iomem.addr, size, s->rx_count,
                              s->stale_enabled, s->isr, s->imr);
    /* A raised snapshot stays fixed until the guest re-arms. */
    if (s->stale_enabled && !(s->isr & ISR_RXSTALE)) {
        msm_uart_dm_stale(s, "receive");
    }
    msm_uart_dm_update(s);
}

static void msm_uart_dm_reset(DeviceState *dev)
{
    MSMUartDMState *s = MSM_UART_DM(dev);

    s->mr1 = s->mr2 = s->csr = s->imr = s->ipr = s->hcr = 0;
    s->dmen = s->dmrx = s->badr = 0;
    s->tfwr = s->rfwr = 0;
    s->isr = 0;
    s->tx_remaining = s->rx_snap = 0;
    s->rx_head = s->rx_count = s->rx_flushed = 0;
    /*
     * The boot loader leaves the console enabled. Startup code that only
     * prints never issues the enable commands itself.
     */
    s->rx_enabled = s->tx_enabled = true;
    s->stale_enabled = false;
    s->irq_causes = 0;
    msm_uart_dm_update(s);
}

static void msm_uart_dm_realize(DeviceState *dev, Error **errp)
{
    MSMUartDMState *s = MSM_UART_DM(dev);

    qemu_chr_fe_set_handlers(&s->chr, msm_uart_dm_can_receive,
                             msm_uart_dm_receive, NULL, NULL, s, NULL, true);
}

static void msm_uart_dm_init(Object *obj)
{
    MSMUartDMState *s = MSM_UART_DM(obj);

    memory_region_init_io(&s->iomem, obj, &msm_uart_dm_ops, s,
                          TYPE_MSM_UART_DM, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static int msm_uart_dm_post_load(void *opaque, int version_id)
{
    MSMUartDMState *s = opaque;

    s->irq_causes = s->isr & s->imr;
    return 0;
}

static const VMStateDescription vmstate_msm_uart_dm = {
    .name = TYPE_MSM_UART_DM,
    .version_id = 2,
    .minimum_version_id = 1,
    .post_load = msm_uart_dm_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mr1, MSMUartDMState),
        VMSTATE_UINT32(mr2, MSMUartDMState),
        VMSTATE_UINT32(csr, MSMUartDMState),
        VMSTATE_UINT32(imr, MSMUartDMState),
        VMSTATE_UINT32(ipr, MSMUartDMState),
        VMSTATE_UINT32(tfwr, MSMUartDMState),
        VMSTATE_UINT32(rfwr, MSMUartDMState),
        VMSTATE_UINT32(hcr, MSMUartDMState),
        VMSTATE_UINT32(dmen, MSMUartDMState),
        VMSTATE_UINT32(dmrx, MSMUartDMState),
        VMSTATE_UINT32(badr, MSMUartDMState),
        VMSTATE_UINT32(isr, MSMUartDMState),
        VMSTATE_UINT32(tx_remaining, MSMUartDMState),
        VMSTATE_UINT32(rx_snap, MSMUartDMState),
        VMSTATE_BOOL(rx_enabled, MSMUartDMState),
        VMSTATE_BOOL(tx_enabled, MSMUartDMState),
        VMSTATE_BOOL(stale_enabled, MSMUartDMState),
        VMSTATE_UINT8_ARRAY(rx_fifo, MSMUartDMState, MSM_UART_DM_FIFO_SIZE),
        VMSTATE_UINT32(rx_head, MSMUartDMState),
        VMSTATE_UINT32(rx_count, MSMUartDMState),
        VMSTATE_UINT32_V(rx_flushed, MSMUartDMState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const Property msm_uart_dm_properties[] = {
    DEFINE_PROP_CHR("chardev", MSMUartDMState, chr),
};

static void msm_uart_dm_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = msm_uart_dm_realize;
    device_class_set_legacy_reset(dc, msm_uart_dm_reset);
    dc->vmsd = &vmstate_msm_uart_dm;
    device_class_set_props(dc, msm_uart_dm_properties);
}

static const TypeInfo msm_uart_dm_info = {
    .name = TYPE_MSM_UART_DM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MSMUartDMState),
    .instance_init = msm_uart_dm_init,
    .class_init = msm_uart_dm_class_init,
};

static void msm_uart_dm_register_types(void)
{
    type_register_static(&msm_uart_dm_info);
}

type_init(msm_uart_dm_register_types)
