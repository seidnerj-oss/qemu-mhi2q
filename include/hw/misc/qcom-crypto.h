/*
 * Qualcomm crypto engine, version 5.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_CRYPTO_H
#define HW_MISC_QCOM_CRYPTO_H

#include "crypto/aes.h"
#include "hw/core/sysbus.h"
#include "hw/dma/qcom_bam.h"
#include "qom/object.h"

/*
 * sysbus MMIO region 0: registers
 * Link "bam": the DMA engine that can move the data, on its pipes 0 (input) and
 * 1 (output)
 */
#define TYPE_QCOM_CRYPTO "qcom-crypto"
OBJECT_DECLARE_SIMPLE_TYPE(QcomCryptoState, QCOM_CRYPTO)

#define QCOM_CRYPTO_MMIO_SIZE   0x4000
#define QCOM_CRYPTO_BLOCK_SIZE  16
#define QCOM_CRYPTO_HASH_BLOCK  64

struct QcomCryptoState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    QcomBamState *bam;
    AES_KEY encrypt_key;        /* of the operation that runs */
    AES_KEY decrypt_key;

    uint32_t regs[QCOM_CRYPTO_MMIO_SIZE / 4];
    bool started;               /* an operation has run with this setup */
    bool done;
    bool error;
    uint32_t position;          /* bytes of input taken */
    uint8_t in[QCOM_CRYPTO_BLOCK_SIZE];
    uint8_t out[QCOM_CRYPTO_BLOCK_SIZE];
    uint32_t in_used;           /* bytes from the BAM */
    uint32_t out_left;          /* bytes that the guest has not read */
    uint8_t hash[QCOM_CRYPTO_HASH_BLOCK];
    uint32_t hash_used;
    bool running;               /* guards against DMA to the registers */
};

#endif /* HW_MISC_QCOM_CRYPTO_H */
