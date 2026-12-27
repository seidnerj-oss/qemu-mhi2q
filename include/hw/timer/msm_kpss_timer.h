/*
 * Qualcomm Krait processor subsystem (KPSS) timer: per-CPU GPT0, GPT1 and
 * DGT counters plus the per-CPU watchdog registers.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_TIMER_MSM_KPSS_TIMER_H
#define HW_TIMER_MSM_KPSS_TIMER_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_MSM_KPSS_TIMER "msm-kpss-timer"
OBJECT_DECLARE_SIMPLE_TYPE(MSMKpssTimerState, MSM_KPSS_TIMER)

#define MSM_KPSS_TIMER_MAX_CPUS 4

enum {
    MSM_KPSS_GPT0,
    MSM_KPSS_GPT1,
    MSM_KPSS_DGT,
    MSM_KPSS_NUM_COUNTERS,
};

typedef struct MSMKpssCounter {
    QEMUTimer *timer;
    qemu_irq irq;
    uint32_t match;
    uint32_t enable;
    /* Count value at load_ns; the counter runs only while enabled. */
    uint32_t count;
    int64_t load_ns;
    uint32_t freq_hz;
} MSMKpssCounter;

typedef struct MSMKpssCpu {
    MSMKpssCounter counter[MSM_KPSS_NUM_COUNTERS];
    uint32_t dgt_clk_ctl;
    uint32_t wdt[8];
} MSMKpssCpu;

struct MSMKpssTimerState {
    SysBusDevice parent_obj;

    MemoryRegion banked;
    MemoryRegion percpu[MSM_KPSS_TIMER_MAX_CPUS];
    uint32_t num_cpu;
    MSMKpssCpu cpu[MSM_KPSS_TIMER_MAX_CPUS];
};

#endif
