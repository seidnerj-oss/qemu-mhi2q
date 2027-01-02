/*
 * Qualcomm SPMI PMIC arbiter, version 2, with a PM8019 behind it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_SPMI_PMIC_ARB_H
#define HW_MISC_QCOM_SPMI_PMIC_ARB_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

/*
 * sysbus MMIO regions:
 *  0: core registers with the channel table
 *  1: channels, for reads and writes
 *  2: observer channels, for reads only
 *  3: interrupts
 *  4: configuration, with the owners of the channels
 *
 * sysbus IRQ 0: interrupts for the environment in the property "owner"
 */
#define TYPE_QCOM_SPMI_PMIC_ARB "qcom-spmi-pmic-arb"
OBJECT_DECLARE_SIMPLE_TYPE(QcomSpmiPmicArbState, QCOM_SPMI_PMIC_ARB)

#define QCOM_SPMI_CHANNELS      128
#define QCOM_SPMI_EES           8
#define QCOM_SPMI_SLAVES        2
#define QCOM_SPMI_SLAVE_SIZE    0x10000

/* The registers of one channel, for one execution environment */
typedef struct QcomSpmiChannel {
    uint32_t config;
    uint32_t status;
    uint32_t wdata[2];
    uint32_t rdata[2];
} QcomSpmiChannel;

#define QCOM_SPMI_BANK_SIZE     (QCOM_SPMI_CHANNELS * QCOM_SPMI_EES)

struct QcomSpmiPmicArbState {
    SysBusDevice parent_obj;

    MemoryRegion core;
    MemoryRegion chnls;
    MemoryRegion obsrvr;
    MemoryRegion intr;
    MemoryRegion cnfg;
    qemu_irq irq;
    uint8_t owner;

    QcomSpmiChannel rw[QCOM_SPMI_BANK_SIZE];
    QcomSpmiChannel obs[QCOM_SPMI_BANK_SIZE];
    uint8_t pmic[QCOM_SPMI_SLAVES * QCOM_SPMI_SLAVE_SIZE];
    uint32_t intr_enable[QCOM_SPMI_CHANNELS];
    uint8_t intr_status[QCOM_SPMI_CHANNELS];
    uint32_t tree[QCOM_SPMI_CHANNELS];

    /* Real-time clock: when it was 0, and its value while it is stopped */
    int64_t rtc_start_ns;
    uint32_t rtc_stopped;
    QEMUTimer rtc_timer;
};

#endif /* HW_MISC_QCOM_SPMI_PMIC_ARB_H */
