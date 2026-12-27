/*
 * MHI2 RCC PCIe endpoint (TI 104c:b800) shared by the host bridge models.
 * Endpoint ABI recovered from the firmware's devnp-mib-{mmx,rcc}.so,
 * devb-eide-mmx, devp-iso-mmx-mib2 and mmx-pcie-init.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_MHI2_RCC_EP_H
#define HW_MISC_MHI2_RCC_EP_H

#include "qemu/units.h"
#include "hw/ide/ide-internal.h"
#include "net/net.h"
#include "chardev/char-fe.h"

#define MHI2_RCC_TX_BYTES (2 * MiB + 8)

typedef struct MHI2RCCOutput {
    CharFrontend chr;
    uint8_t bytes[MHI2_RCC_TX_BYTES];
    unsigned head, count;
} MHI2RCCOutput;

/* Called with the MSI vector (message data plus the source offset). */
typedef void MHI2RCCMSIFn(void *opaque, unsigned vector);

typedef struct MHI2RCCEndpoint {
    DeviceState *owner;
    MHI2RCCMSIFn *msi;
    void *msi_opaque;
    uint32_t config[256 / 4];
    uint32_t app[0x1000 / 4];
    uint32_t shared[0x4000 / 4];
    uint8_t ata_mailbox[0x4000];
    IDEBus ata_bus;
    char *ata_drive;
    IDEDMA ata_dma;
    IDEState *ata_active;
    BlockCompletionFunc *ata_dma_cb;
    uint32_t ata_timing[0x80 / 4];
    struct { uint32_t addr, size; } ata_prd[64];
    unsigned ata_prd_count, ata_prd_index, ata_prd_offset;
    uint8_t ata_bm_cmd, ata_bm_status;
    bool ata_dma_read;
    bool bar_probe[4];
    uint32_t most[0x1000 / 4];
    uint8_t most_pending;
    MHI2RCCOutput most_video;
    NICConf conf;
    NICState *nic;
    QEMUTimer *poll;
    unsigned tx_head, rx_head;
    bool link_notified;
    MHI2RCCOutput peer;
    uint8_t pending[65536];
    unsigned pending_len;
} MHI2RCCEndpoint;

/* instance_init of the owner: IDE bus and poll timer. */
void mhi2_rcc_ep_init(MHI2RCCEndpoint *ep, DeviceState *owner,
                      MHI2RCCMSIFn *msi, void *msi_opaque);
/* realize of the owner: DVD, NIC and the optional rcceth/mostvideo peers. */
bool mhi2_rcc_ep_realize(MHI2RCCEndpoint *ep, const char *nic_model,
                         Error **errp);
void mhi2_rcc_ep_reset(MHI2RCCEndpoint *ep);

/* For VMSTATE_STRUCT in the owner's state. */
extern const VMStateDescription vmstate_mhi2_rcc_ep;

/* Type 0 configuration space, dword registers 0..0xffc. */
uint32_t mhi2_rcc_ep_cfg_read(MHI2RCCEndpoint *ep, unsigned reg);
void mhi2_rcc_ep_cfg_write(MHI2RCCEndpoint *ep, unsigned reg, uint32_t value);
/* Memory space at a PCI bus address; false when no BAR decodes it. */
bool mhi2_rcc_ep_mem_read(MHI2RCCEndpoint *ep, uint64_t addr, uint32_t *value);
bool mhi2_rcc_ep_mem_write(MHI2RCCEndpoint *ep, uint64_t addr, uint32_t value);

#endif
