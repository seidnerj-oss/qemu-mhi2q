/*
 * The connection between two processors of one Qualcomm chip that run in two
 * QEMU processes.
 *
 * The two machines share their RAM.  This device carries the rest: the
 * interrupts that they send each other, the hardware locks, and resets.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_QCOM_PROC_LINK_H
#define HW_MISC_QCOM_PROC_LINK_H

#include "chardev/char-fe.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"
#include "system/hostmem.h"

/* Interrupts in each direction, in the order of the GPIO lines */
enum {
    QCOM_PROC_LINK_SMD,
    QCOM_PROC_LINK_SMSM,
    QCOM_PROC_LINK_SMP2P,
    QCOM_PROC_LINK_LINES,
};

#define QCOM_PROC_LINK_LOCKS        8
#define QCOM_PROC_LINK_LOCKS_SIZE   0x8000

/*
 * The two processes map one control file.  It holds a word of pending events
 * for each of them and the owners of the locks.  A byte on the character
 * device only says that there are new events; its value has no meaning.
 *
 * One machine, the owner, writes the first contents of the shared RAM when it
 * resets.  The CPU of the other one waits for that at each reset.  When one
 * machine resets, so does the other.
 *
 * QEMU interface:
 *  + Property "owner": this machine prepares the shared RAM
 *  + Property "wait-for-boot": the CPU only runs after qcom_proc_link_boot() in
 *    the owner; without it, as soon as the shared RAM is ready
 *  + Property "control": the memory backend of the control file
 *  + Property "chardev": the connection to the other process
 *  + Unnamed GPIO inputs: interrupts to the other processor
 *  + GPIO outputs "interrupt": interrupts from the other processor (pulses)
 *  + GPIO output "start": the CPU may run (a pulse, not used in the owner)
 *  + sysbus MMIO 0: the hardware locks
 */
#define TYPE_QCOM_PROC_LINK "qcom-proc-link"
OBJECT_DECLARE_SIMPLE_TYPE(QcomProcLinkState, QCOM_PROC_LINK)

typedef struct QcomProcLinkControl QcomProcLinkControl;

struct QcomProcLinkState {
    SysBusDevice parent_obj;

    MemoryRegion locks;
    qemu_irq interrupt[QCOM_PROC_LINK_LINES];
    qemu_irq start;
    QEMUTimer *timer;
    QcomProcLinkControl *control;
    bool running;               /* since the last reset */
    bool booted;
    bool reset_by_peer;         /* requested, but not done yet */
    bool start_after_reset;
    bool boot_after_reset;

    bool owner;
    bool wait_for_boot;
    HostMemoryBackend *backend;
    CharFrontend chr;
};

/*
 * Create the link of a machine and map its locks.  Both names are ids: of a
 * character device, and of a shared memory backend for the control file.
 * Exits with a message if one is missing, or if the RAM is not shared.
 */
DeviceState *qcom_proc_link_create(MachineState *ms, const char *chardev,
                                   const char *control, bool owner,
                                   bool wait_for_boot, hwaddr locks_base);

/* In the owner: start the CPU of the other machine at @entry. */
void qcom_proc_link_boot(DeviceState *dev, uint32_t entry);

/* In the other machine: that address. */
uint32_t qcom_proc_link_entry(DeviceState *dev);

#endif
