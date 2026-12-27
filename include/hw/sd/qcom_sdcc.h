/*
 * Qualcomm SDCC host controller with DML (data mover lite)
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SD_QCOM_SDCC_H
#define HW_SD_QCOM_SDCC_H

#include "hw/core/sysbus.h"
#include "hw/sd/sd.h"
#include "hw/dma/qcom_bam.h"
#include "qemu/fifo32.h"
#include "qom/object.h"

#define TYPE_QCOM_SDCC "qcom-sdcc"
OBJECT_DECLARE_SIMPLE_TYPE(QcomSdccState, QCOM_SDCC)

#define QCOM_SDCC_FIFO_WORDS    16
#define QCOM_SDCC_DML_REGS      11
#define QCOM_SDCC_DMA_CHUNK     512

struct QcomSdccState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    SDBus sdbus;
    qemu_irq irq;
    QcomBamState *bam;

    uint32_t power;
    uint32_t clock;
    uint32_t cmdarg;
    uint32_t cmd;
    uint32_t respcmd;
    uint32_t response[4];
    uint32_t datatimer;
    uint32_t datalength;
    uint32_t datactrl;
    uint32_t datacnt;
    uint32_t status;
    uint32_t mask[2];
    Fifo32 fifo;

    uint32_t dml[QCOM_SDCC_DML_REGS];
    bool producer_active;
    bool consumer_active;
    /* Card data read for the BAM but not yet accepted by it */
    uint8_t dma_buf[QCOM_SDCC_DMA_CHUNK];
    uint32_t dma_len;
    uint32_t dma_pos;
};

#endif
