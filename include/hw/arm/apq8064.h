/*
 * Qualcomm APQ8064 (Snapdragon S4 Pro, quad Krait 300) SoC
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_APQ8064_H
#define HW_ARM_APQ8064_H

#include "qom/object.h"
#include "hw/core/sysbus.h"
#include "hw/intc/arm_gic.h"
#include "hw/char/msm_uart_dm.h"
#include "hw/timer/msm_kpss_timer.h"
#include "hw/timer/msm_timetick.h"
#include "hw/misc/msm_ssbi_pmic.h"
#include "hw/misc/qcom_scm.h"
#include "hw/misc/msm_kpss_acc.h"
#include "hw/sd/qcom_sdcc.h"
#include "hw/dma/qcom_bam.h"
#include "target/arm/cpu.h"

#define APQ8064_NUM_CPUS        4
/*
 * Shared peripheral interrupts; the QGIC2 has 288 lines in total. QNX
 * startup also writes the registers of the 32 lines just past the count
 * GICD_TYPER reports, whatever it is; those writes are ignored.
 */
#define APQ8064_NUM_SPI         256

/* GSBI blocks that carry a UART_DM in this SoC's firmware tables. */
#define APQ8064_NUM_GSBI_UARTS  6

#define APQ8064_DDR_BASE        0x80000000ULL

#define APQ8064_TIMETICK        0x00062000
#define APQ8064_TIMETICK_HZ     6750000
#define APQ8064_SSBI_PM8921     0x00500000
#define APQ8064_SSBI_PM8821     0x00c00000
/*
 * Not on the SoC: where the emulated TrustZone monitor lives. A hole below
 * DDR, clear of the PCIe AXI window (0x08000000-0x0fffffff).
 */
#define APQ8064_SCM             0x7ff00000
#define APQ8064_KPSS_ACC        0x02088000
#define APQ8064_KPSS_STRIDE     0x10000
#define APQ8064_SDC1            0x12400000
#define APQ8064_SDC1_BAM        0x12402000
#define APQ8064_SDC1_BAM_PIPES  6
#define APQ8064_SDC1_IRQ        104
#define APQ8064_SDC1_BAM_IRQ    98
/*
 * SDC2 and SDC3 carry the two SD card slots (devb-sdmmc "sdio idx=1/2").
 * Addresses and SDCC interrupts are the ones their driver uses; the BAM
 * interrupts are UNVERIFIED (the driver polls).
 */
#define APQ8064_SDC2            0x12140000
#define APQ8064_SDC2_BAM        0x12142000
#define APQ8064_SDC2_IRQ        103
#define APQ8064_SDC2_BAM_IRQ    97
#define APQ8064_SDC3            0x12180000
#define APQ8064_SDC3_BAM        0x12182000
#define APQ8064_SDC3_IRQ        102
#define APQ8064_SDC3_BAM_IRQ    96
/* SDC4 is the WLAN/BT SDIO slot; io-sdiorm-mib2-qc takes irq=0x85. */
#define APQ8064_SDC4            0x121c0000
#define APQ8064_SDC4_BAM        0x121c2000
#define APQ8064_SDC4_IRQ        101
#define APQ8064_SDC4_BAM_IRQ    95

#define TYPE_APQ8064 "apq8064"
OBJECT_DECLARE_SIMPLE_TYPE(APQ8064State, APQ8064)

struct APQ8064State {
    SysBusDevice parent_obj;

    ARMCPU cpus[APQ8064_NUM_CPUS];
    GICState gic;
    MSMKpssTimerState timer;
    MSMUartDMState uart[APQ8064_NUM_GSBI_UARTS];

    QcomScmState scm;
    MSMKpssAccState acc[APQ8064_NUM_CPUS];

    uint64_t ram_size;
    /* SDC1 carries the eMMC; boards attach the card to its "sd-bus". */
    QcomSdccState sdc1;
    QcomBamState sdc1_bam;
    /* SDC2 (SD1 slot) and SDC3 (SD2 slot); boards attach SD cards. */
    QcomSdccState sdc2;
    QcomBamState sdc2_bam;
    QcomSdccState sdc3;
    QcomBamState sdc3_bam;
    /* SDC4 has no card: the emulator has no WLAN/BT chip. */
    QcomSdccState sdc4;
    QcomBamState sdc4_bam;

    /* RPM stand-in: acknowledges requests rung on the APCS IPC doorbell. */
    bool rpm;
    MemoryRegion apcs_ipc;
    uint8_t *rpm_ram;
    qemu_irq rpm_ack_irq;

    /* PCIe root complex with the RCC endpoint on its link. */
    bool pcie;
};

/* Index into APQ8064State::uart for each GSBI that has a UART_DM. */
enum {
    APQ8064_GSBI3_UART,
    APQ8064_GSBI4_UART,
    APQ8064_GSBI5_UART,
    APQ8064_GSBI6_UART,
    APQ8064_GSBI7_UART,
    APQ8064_GSBI9_UART,
};

#endif
