/*
 * The far end of one Qualcomm shared memory (SMD) channel.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_SMD_PEER_H
#define HW_MISC_QCOM_SMD_PEER_H

#include "chardev/char-fe.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"

/*
 * Stands in for the processor at the other side of a channel: it opens its half
 * when the guest opens the channel, and connects the data to a character
 * device.  On a channel that carries packets, the data includes the header that
 * precedes each packet in the FIFO.  The device touches nothing but shared
 * memory and two signals, so that an emulated processor can take its place.
 *
 * While the character device takes no more data, the rest stays in the FIFO, as
 * if the processor did not read the channel.
 *
 * Property "smem-base": address of shared memory
 * Property "channel": name of the channel
 * Property "chardev": where the data goes and comes from
 * GPIO input 0: doorbell, rung by the guest (each rising edge)
 * sysbus IRQ 0: pulsed when the guest has to look at the channel
 */
#define TYPE_QCOM_SMD_PEER "qcom-smd-peer"
OBJECT_DECLARE_SIMPLE_TYPE(QcomSmdPeerState, QCOM_SMD_PEER)

struct QcomSmdPeerState {
    SysBusDevice parent_obj;

    uint64_t smem_base;
    char *channel;
    CharFrontend chr;
    qemu_irq irq;
    guint watch;                /* waits until the character device has room */
};

#endif /* HW_MISC_QCOM_SMD_PEER_H */
