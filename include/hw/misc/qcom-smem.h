/*
 * Qualcomm shared memory (SMEM) as the boot loader leaves it, and the power
 * management processor (RPM) that takes requests through it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_SMEM_H
#define HW_MISC_QCOM_SMEM_H

#include "exec/hwaddr.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"

/* Pairs of processors that a channel connects, by the numbers in its entry */
#define QCOM_SMD_EDGE_APPS_RPM      15
#define QCOM_SMD_EDGE_MODEM_RPM     16

/* Items of shared memory, by number */
#define QCOM_SMEM_ITEM_PARTITIONS   9
#define QCOM_SMEM_ITEM_SOCINFO      137
#define QCOM_SMEM_ITEM_SMSM_SIZE    419

typedef struct QcomSmemItem {
    uint32_t item;
    const void *data;
    uint32_t size;
} QcomSmemItem;

/*
 * Write the first contents of shared memory at each reset: a request channel
 * for both processors that have one to the RPM, and the given items.  Returns
 * the address of the record that describes the memory; guests find it in a
 * register of the chip.
 */
hwaddr qcom_smem_init(hwaddr base, uint32_t size, const QcomSmemItem *items,
                      unsigned int count);

/* The address that qcom_smem_init() returns, if another machine calls it. */
hwaddr qcom_smem_info_addr(hwaddr base, uint32_t size);

/*
 * The RPM, as one processor sees it.  It acknowledges requests for regulators,
 * clocks and bandwidth, but they change nothing.
 *
 * QEMU interface:
 *  + Property "smem-base": the address of shared memory
 *  + Property "edge": QCOM_SMD_EDGE_*_RPM
 *  + Unnamed GPIO input: the processor's interrupt to the RPM
 *  + sysbus IRQ 0: the RPM's interrupt to the processor (a pulse)
 */
#define TYPE_QCOM_SMD_RPM "qcom-smd-rpm"
OBJECT_DECLARE_SIMPLE_TYPE(QcomSmdRpmState, QCOM_SMD_RPM)

struct QcomSmdRpmState {
    SysBusDevice parent_obj;

    qemu_irq irq;
    uint64_t smem_base;
    uint32_t edge;
};

#endif
