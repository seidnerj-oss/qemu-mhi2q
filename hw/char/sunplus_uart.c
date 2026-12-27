/*
 * Sunplus SoC UART
 *
 * Register layout as used by the Sunplus serial driver:
 *   0x00 DATA   write: transmit a byte; read: pop a received byte
 *   0x04 LSR    bit0 TX FIFO not full, bit1 RX FIFO not empty,
 *               bit6 TX empty
 *   0x08 MSR    modem status (reads 0)
 *   0x0c LCR    line control (stored)
 *   0x10 MCR    modem control (stored)
 *   0x14 DIV_L  divisor low (stored)
 *   0x18 DIV_H  divisor high (stored)
 *   0x1c ISC    bit0 TX int status, bit1 RX int status,
 *               bit4 TX int enable, bit5 RX int enable
 *   0x20 TX_RESIDUE  bytes waiting in the TX FIFO (always 0 here)
 *   0x24 RX_RESIDUE  bytes waiting in the RX FIFO
 *
 * Transmission is immediate, so the TX FIFO is always empty.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "chardev/char-fe.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/fifo8.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "qom/object.h"

#define TYPE_SUNPLUS_UART "sunplus-uart"
OBJECT_DECLARE_SIMPLE_TYPE(SunplusUartState, SUNPLUS_UART)

#define SUP_DATA        0x00
#define SUP_LSR         0x04
#define SUP_MSR         0x08
#define SUP_LCR         0x0c
#define SUP_MCR         0x10
#define SUP_DIV_L       0x14
#define SUP_DIV_H       0x18
#define SUP_ISC         0x1c
#define SUP_TX_RESIDUE  0x20
#define SUP_RX_RESIDUE  0x24

#define LSR_TX          (1 << 0)
#define LSR_RX          (1 << 1)
#define LSR_TXEMPTY     (1 << 6)

#define ISC_TX          (1 << 0)
#define ISC_RX          (1 << 1)
#define ISC_TXM         (1 << 4)
#define ISC_RXM         (1 << 5)

#define RX_FIFO_SIZE    16

struct SunplusUartState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    CharFrontend chr;
    qemu_irq irq;
    Fifo8 rx_fifo;

    uint32_t lcr;
    uint32_t mcr;
    uint32_t div_l;
    uint32_t div_h;
    uint32_t isc_en;
};

static uint32_t sunplus_uart_isc(SunplusUartState *s)
{
    uint32_t v = s->isc_en;

    if (s->isc_en & ISC_TXM) {
        v |= ISC_TX;
    }
    if ((s->isc_en & ISC_RXM) && !fifo8_is_empty(&s->rx_fifo)) {
        v |= ISC_RX;
    }
    return v;
}

static void sunplus_uart_update(SunplusUartState *s)
{
    qemu_set_irq(s->irq, !!(sunplus_uart_isc(s) & (ISC_TX | ISC_RX)));
}

static uint64_t sunplus_uart_read(void *opaque, hwaddr addr, unsigned size)
{
    SunplusUartState *s = opaque;
    uint64_t v = 0;

    switch (addr) {
    case SUP_DATA:
        if (!fifo8_is_empty(&s->rx_fifo)) {
            v = fifo8_pop(&s->rx_fifo);
            qemu_chr_fe_accept_input(&s->chr);
            sunplus_uart_update(s);
        }
        break;
    case SUP_LSR:
        v = LSR_TX | LSR_TXEMPTY;
        if (!fifo8_is_empty(&s->rx_fifo)) {
            v |= LSR_RX;
        }
        break;
    case SUP_MSR:
        break;
    case SUP_LCR:
        v = s->lcr;
        break;
    case SUP_MCR:
        v = s->mcr;
        break;
    case SUP_DIV_L:
        v = s->div_l;
        break;
    case SUP_DIV_H:
        v = s->div_h;
        break;
    case SUP_ISC:
        v = sunplus_uart_isc(s);
        break;
    case SUP_TX_RESIDUE:
        break;
    case SUP_RX_RESIDUE:
        v = fifo8_num_used(&s->rx_fifo);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sunplus-uart: read of unknown offset 0x%"
                      HWADDR_PRIx "\n", addr);
    }
    return v;
}

static void sunplus_uart_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    SunplusUartState *s = opaque;
    uint8_t ch;

    switch (addr) {
    case SUP_DATA:
        ch = val;
        qemu_chr_fe_write_all(&s->chr, &ch, 1);
        sunplus_uart_update(s);
        break;
    case SUP_LCR:
        s->lcr = val;
        break;
    case SUP_MCR:
        s->mcr = val;
        break;
    case SUP_DIV_L:
        s->div_l = val;
        break;
    case SUP_DIV_H:
        s->div_h = val;
        break;
    case SUP_ISC:
        s->isc_en = val & (ISC_TXM | ISC_RXM);
        sunplus_uart_update(s);
        break;
    case SUP_LSR:
    case SUP_MSR:
    case SUP_TX_RESIDUE:
    case SUP_RX_RESIDUE:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sunplus-uart: write of unknown offset 0x%"
                      HWADDR_PRIx " = 0x%" PRIx64 "\n", addr, val);
    }
}

static const MemoryRegionOps sunplus_uart_ops = {
    .read = sunplus_uart_read,
    .write = sunplus_uart_write,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static int sunplus_uart_can_rx(void *opaque)
{
    SunplusUartState *s = opaque;

    return fifo8_num_free(&s->rx_fifo);
}

static void sunplus_uart_rx(void *opaque, const uint8_t *buf, int size)
{
    SunplusUartState *s = opaque;

    fifo8_push_all(&s->rx_fifo, buf, size);
    sunplus_uart_update(s);
}

static void sunplus_uart_reset(DeviceState *dev)
{
    SunplusUartState *s = SUNPLUS_UART(dev);

    fifo8_reset(&s->rx_fifo);
    s->lcr = 0;
    s->mcr = 0;
    s->div_l = 0;
    s->div_h = 0;
    s->isc_en = 0;
    sunplus_uart_update(s);
}

static void sunplus_uart_realize(DeviceState *dev, Error **errp)
{
    SunplusUartState *s = SUNPLUS_UART(dev);

    fifo8_create(&s->rx_fifo, RX_FIFO_SIZE);
    qemu_chr_fe_set_handlers(&s->chr, sunplus_uart_can_rx, sunplus_uart_rx,
                             NULL, NULL, s, NULL, true);
}

static void sunplus_uart_init(Object *obj)
{
    SunplusUartState *s = SUNPLUS_UART(obj);

    memory_region_init_io(&s->iomem, obj, &sunplus_uart_ops, s,
                          TYPE_SUNPLUS_UART, 0x80);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription vmstate_sunplus_uart = {
    .name = TYPE_SUNPLUS_UART,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO8(rx_fifo, SunplusUartState),
        VMSTATE_UINT32(lcr, SunplusUartState),
        VMSTATE_UINT32(mcr, SunplusUartState),
        VMSTATE_UINT32(div_l, SunplusUartState),
        VMSTATE_UINT32(div_h, SunplusUartState),
        VMSTATE_UINT32(isc_en, SunplusUartState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property sunplus_uart_properties[] = {
    DEFINE_PROP_CHR("chardev", SunplusUartState, chr),
};

static void sunplus_uart_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sunplus_uart_realize;
    device_class_set_legacy_reset(dc, sunplus_uart_reset);
    dc->vmsd = &vmstate_sunplus_uart;
    device_class_set_props(dc, sunplus_uart_properties);
}

static const TypeInfo sunplus_uart_info = {
    .name = TYPE_SUNPLUS_UART,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SunplusUartState),
    .instance_init = sunplus_uart_init,
    .class_init = sunplus_uart_class_init,
};

static void sunplus_uart_register_types(void)
{
    type_register_static(&sunplus_uart_info);
}

type_init(sunplus_uart_register_types)
