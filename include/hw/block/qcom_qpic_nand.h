/*
 * Qualcomm QPIC NAND flash controller, with one flash chip behind it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_QCOM_QPIC_NAND_H
#define HW_BLOCK_QCOM_QPIC_NAND_H

#include "hw/core/sysbus.h"
#include "hw/dma/qcom_bam.h"
#include "qom/object.h"
#include "system/block-backend.h"

/*
 * sysbus MMIO region 0: registers
 * Link "bam": the DMA engine that moves the data and issues commands
 */
#define TYPE_QCOM_QPIC_NAND "qcom-qpic-nand"
OBJECT_DECLARE_SIMPLE_TYPE(QcomQpicNandState, QCOM_QPIC_NAND)

#define QCOM_QPIC_NAND_MMIO_SIZE    0x1000
#define QCOM_QPIC_NAND_BUFFER_SIZE  1088 /* more than the largest codeword */

struct QcomQpicNandState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    QcomBamState *bam;
    uint8_t first_pipe;         /* of the three that the guest uses */
    BlockBackend *blk;

    /* The flash chip */
    uint32_t chip_id;
    uint32_t page_size;
    uint32_t spare_size;
    uint32_t pages_per_block;
    uint32_t blocks;

    uint32_t regs[QCOM_QPIC_NAND_MMIO_SIZE / 4];
    uint32_t codeword;          /* next one of the page */
    bool page_erased;           /* all codewords up to now */
    bool command_open;          /* the BAM waits for the end of EXEC */

    /* Data on its way to memory (read) or from it (program) */
    uint8_t buffer[QCOM_QPIC_NAND_BUFFER_SIZE];
    uint32_t buffer_len;
    uint32_t buffer_pos;
    bool programming;
    bool running;               /* guards against DMA to the registers */
};

/*
 * Read the first @len bytes of user data of a page, with the codewords as
 * boot loaders lay them out (for 8-bit error correction).  Returns false if
 * there is no such page.
 */
bool qcom_qpic_nand_read_page(QcomQpicNandState *s, uint32_t page, void *buf,
                              uint32_t len);

/*
 * Find the newest partition table of the flash and copy it to @buf, like the
 * boot loader.  Returns false if there is none.
 */
#define QCOM_QPIC_NAND_PARTITIONS_SIZE  (16 + 48 * 28)
bool qcom_qpic_nand_find_partitions(QcomQpicNandState *s, void *buf);

#endif /* HW_BLOCK_QCOM_QPIC_NAND_H */
