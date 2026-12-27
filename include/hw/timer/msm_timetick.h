/*
 * Qualcomm free-running timetick counter (RPM-owned sleep timer)
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_TIMER_MSM_TIMETICK_H
#define HW_TIMER_MSM_TIMETICK_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM_TIMETICK "msm-timetick"
OBJECT_DECLARE_SIMPLE_TYPE(MSMTimetickState, MSM_TIMETICK)

struct MSMTimetickState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t freq_hz;

    uint32_t match;
    uint32_t enable;
    /* Count value at load_ns; the counter runs only while enabled. */
    uint32_t count;
    int64_t load_ns;
};

#endif
