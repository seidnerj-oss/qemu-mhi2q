/*
 * Qualcomm APQ8064 PCIe root complex (Synopsys DesignWare) with the MHI2
 * RCC endpoint on its link.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_APQ8064_PCIE_H
#define HW_MISC_APQ8064_PCIE_H

#include "hw/core/sysbus.h"
#include "hw/misc/mhi2_rcc_ep.h"

#define TYPE_APQ8064_PCIE "apq8064-pcie"
OBJECT_DECLARE_SIMPLE_TYPE(APQ8064PCIeState, APQ8064_PCIE)

/* sysbus MMIO regions, in index order */
#define APQ8064_PCIE_DBI        0x1b500000
#define APQ8064_PCIE_ELBI       0x1b502000
#define APQ8064_PCIE_PARF       0x1b600000
#define APQ8064_PCIE_AXI        0x08000000
#define APQ8064_PCIE_AXI_SIZE   0x08000000
#define APQ8064_PCIE_REG_SIZE   0x2000
/* GIC SPI of the DWC MSI controller (QNX vector 0x10e cascades from it) */
#define APQ8064_PCIE_MSI_SPI    238

#define APQ8064_PCIE_ATU_REGIONS 8
#define APQ8064_PCIE_MSI_GROUPS  8

typedef struct APQ8064PCIeATU {
    uint32_t ctrl1, ctrl2, lbase, ubase, limit, ltarget, utarget;
} APQ8064PCIeATU;

struct APQ8064PCIeState {
    SysBusDevice parent_obj;
    MemoryRegion dbi_mr, elbi_mr, parf_mr, axi_mr;
    qemu_irq msi_irq;
    uint32_t dbi[APQ8064_PCIE_REG_SIZE / 4];
    uint32_t elbi[APQ8064_PCIE_REG_SIZE / 4];
    uint32_t parf[APQ8064_PCIE_REG_SIZE / 4];
    uint32_t viewport;
    APQ8064PCIeATU atu[APQ8064_PCIE_ATU_REGIONS];
    uint32_t msi_enable[APQ8064_PCIE_MSI_GROUPS];
    uint32_t msi_mask[APQ8064_PCIE_MSI_GROUPS];
    uint32_t msi_status[APQ8064_PCIE_MSI_GROUPS];
    bool link_up;
    MHI2RCCEndpoint ep;
};

#endif
