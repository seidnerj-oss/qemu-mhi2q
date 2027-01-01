/*
 * Qualcomm BAM (Bus Access Manager) DMA engine
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DMA_QCOM_BAM_H
#define HW_DMA_QCOM_BAM_H

#include "hw/core/sysbus.h"
#include "system/memory.h"
#include "qom/object.h"

#define TYPE_QCOM_BAM "qcom-bam"
OBJECT_DECLARE_SIMPLE_TYPE(QcomBamState, QCOM_BAM)

#define QCOM_BAM_MAX_PIPES 20

/* Called when the guest adds descriptors to, or enables, a pipe. */
typedef void QcomBamNotify(void *opaque, unsigned pipe);

typedef struct QcomBamPipe {
    uint32_t ctrl;
    uint32_t irq_sts;
    uint32_t irq_en;
    uint32_t evnt_reg;      /* guest write offset into the descriptor FIFO */
    uint32_t sw_ofsts;      /* hardware read offset into the descriptor FIFO */
    uint32_t desc_fifo_addr;
    uint32_t fifo_sizes;
    uint32_t data_fifo_addr;
    uint32_t evnt_gen_trshld;
    uint32_t evnt_dest_addr;
    uint32_t desc_done;     /* bytes already moved for the head descriptor */
} QcomBamPipe;

struct QcomBamState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *dma_mr;
    AddressSpace dma_as;
    qemu_irq irq;
    uint32_t num_pipes;
    uint32_t revision;      /* value of the register */
    bool layout_v1_7;
    bool enabled;           /* from reset */
    uint8_t ee;

    uint32_t ctrl;
    uint32_t desc_cnt_trshld;
    uint32_t irq_en;
    uint32_t irq_srcs_msk;
    uint32_t cnfg_bits;
    QcomBamPipe pipe[QCOM_BAM_MAX_PIPES];

    QcomBamNotify *notify;
    void *notify_opaque;
};

/* An access to a register of the peripheral */
typedef struct QcomBamCommand {
    uint32_t addr;          /* the low 24 bits */
    uint32_t data;          /* to write, or the address to store the result */
    uint32_t mask;
    bool is_read;
} QcomBamCommand;

void qcom_bam_set_notify(QcomBamState *s, QcomBamNotify *notify, void *opaque);

/*
 * Peripheral to memory: store up to @len bytes through the pipe's
 * descriptors. @eot closes the open descriptor once the bytes are stored,
 * as the peripheral's end-of-transfer signal does. Returns the number of
 * bytes accepted; fewer than @len means the pipe ran out of descriptors.
 */
size_t qcom_bam_produce(QcomBamState *s, unsigned pipe, const void *buf,
                        size_t len, bool eot);

/*
 * Memory to peripheral: fetch up to @len bytes from the pipe's
 * descriptors. Stops after a descriptor flagged end-of-transfer and sets
 * *@eot. Returns the number of bytes fetched.
 */
size_t qcom_bam_consume(QcomBamState *s, unsigned pipe, void *buf,
                        size_t len, bool *eot);

/*
 * Get the next command of the pipe without ending it. Returns false if there
 * is none.
 */
bool qcom_bam_peek_command(QcomBamState *s, unsigned pipe, QcomBamCommand *c);

/* End that command; a read stores @value in memory. */
void qcom_bam_complete_command(QcomBamState *s, unsigned pipe, uint32_t value);

#endif
