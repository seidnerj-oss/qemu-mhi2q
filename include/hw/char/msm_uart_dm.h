/*
 * Qualcomm MSM UART_DM (GSBI UART, data mover variant)
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_CHAR_MSM_UART_DM_H
#define HW_CHAR_MSM_UART_DM_H

#include "hw/core/sysbus.h"
#include "chardev/char-fe.h"
#include "qom/object.h"

#define TYPE_MSM_UART_DM "msm-uart-dm"
OBJECT_DECLARE_SIMPLE_TYPE(MSMUartDMState, MSM_UART_DM)

#define MSM_UART_DM_FIFO_SIZE 512

struct MSMUartDMState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    CharFrontend chr;
    qemu_irq irq;

    uint32_t mr1, mr2, csr, imr, ipr, tfwr, rfwr, hcr, dmen, dmrx, badr;
    uint32_t isr;
    uint32_t tx_remaining;
    uint32_t rx_snap;
    bool rx_enabled, tx_enabled, stale_enabled;
    uint32_t irq_causes;    /* ISR & IMR as last driven on the line */

    uint8_t rx_fifo[MSM_UART_DM_FIFO_SIZE];
    uint32_t rx_head, rx_count;
    uint32_t rx_flushed;    /* stale-flushed characters not yet read */
};

#endif
