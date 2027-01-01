/*
 * What starts the modem DSP of a Qualcomm chip: its boot ROM and the small
 * program (MBA) that checks the modem's image.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_MSS_LOADER_H
#define HW_MISC_QCOM_MSS_LOADER_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

/*
 * The application processor loads both programs into RAM and tells the DSP
 * about it through a block of registers.  This device answers there as the boot
 * ROM and the MBA would.  It checks no signature, and it runs neither program.
 * The reset and the clocks of the DSP are not modeled.
 *
 * QEMU interface:
 *  + Property "link": the qcom-proc-link device that starts the modem
 *  + sysbus MMIO 0: the registers
 */
#define TYPE_QCOM_MSS_LOADER "qcom-mss-loader"
OBJECT_DECLARE_SIMPLE_TYPE(QcomMssLoaderState, QCOM_MSS_LOADER)

#define QCOM_MSS_LOADER_SIZE    0x40

struct QcomMssLoaderState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    uint32_t regs[QCOM_MSS_LOADER_SIZE / 4];
    uint32_t entry;             /* of the modem's image */
    uint32_t image_size;        /* in memory, from its header */

    DeviceState *link;
};

#endif
