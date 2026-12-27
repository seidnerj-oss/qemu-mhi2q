/*
 * Qualcomm Krait processor subsystem ACC (per-CPU power control)
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MSM_KPSS_ACC_H
#define HW_MISC_MSM_KPSS_ACC_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM_KPSS_ACC "msm-kpss-acc"
OBJECT_DECLARE_SIMPLE_TYPE(MSMKpssAccState, MSM_KPSS_ACC)

#define MSM_KPSS_ACC_REGS   (0x1000 / 4)

struct MSMKpssAccState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq release;
    uint32_t regs[MSM_KPSS_ACC_REGS];
};

#endif
