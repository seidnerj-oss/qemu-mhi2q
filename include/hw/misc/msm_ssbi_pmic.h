/*
 * Qualcomm SSBI controller in PMIC arbiter mode, with a byte register file
 * standing in for the attached PMIC
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MSM_SSBI_PMIC_H
#define HW_MISC_MSM_SSBI_PMIC_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM_SSBI_PMIC "msm-ssbi-pmic"
OBJECT_DECLARE_SIMPLE_TYPE(MSMSsbiPmicState, MSM_SSBI_PMIC)

/* SSBI carries 16-bit register addresses. */
#define MSM_SSBI_PMIC_NUM_REGS 0x10000

struct MSMSsbiPmicState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t cmd;
    uint32_t rd_status;
    uint8_t regs[MSM_SSBI_PMIC_NUM_REGS];
};

#endif
