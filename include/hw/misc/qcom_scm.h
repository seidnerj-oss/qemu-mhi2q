/*
 * Qualcomm TrustZone secure channel manager (SCM), emulated
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_SCM_H
#define HW_MISC_QCOM_SCM_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_QCOM_SCM "qcom-scm"
OBJECT_DECLARE_SIMPLE_TYPE(QcomScmState, QCOM_SCM)

#define QCOM_SCM_MAX_CPUS       4
#define QCOM_SCM_MONITOR_SIZE   0x100
#define QCOM_SCM_SIZE           0x200

struct QcomScmState {
    SysBusDevice parent_obj;

    MemoryRegion container;
    MemoryRegion monitor;
    MemoryRegion iomem;
    uint32_t num_cpu;

    uint32_t args[6];
    uint32_t res[3];
    uint32_t cold_boot_addr[QCOM_SCM_MAX_CPUS];
};

#endif
