/*
 * Experimental GLES forwarding aperture (emulator-only host service)
 *
 * Based on hw/arm/mhi2_harman.c from iscle/qemu-mhi2.
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_GLBRIDGE_H
#define HW_MISC_GLBRIDGE_H

#include "hw/core/sysbus.h"
#include "chardev/char-fe.h"
#include "qemu/units.h"
#include "qom/object.h"

#define TYPE_GLBRIDGE "glbridge"
OBJECT_DECLARE_SIMPLE_TYPE(GLBridgeState, GLBRIDGE)

/* Guest-visible layout; the QNX guest shim hard-codes these. */
#define GLBRIDGE_MMIO_SIZE      0x3000
#define GLBRIDGE_BULK_BYTES     (1 * MiB)
#define GLBRIDGE_RAM_SIZE       (2 * GLBRIDGE_BULK_BYTES)
#define GLBRIDGE_TX_WINDOW      4096

/* Board addresses used by both MHI2 machines (free on Tegra30 and APQ8064). */
#define GLBRIDGE_MMIO_BASE      0x5f000000
#define GLBRIDGE_RAM_BASE       0x5e000000

struct GLBridgeState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    MemoryRegion ram;
    CharFrontend chr;

    uint8_t tx[GLBRIDGE_TX_WINDOW];
    uint8_t *bulk_tx, *rx;
    unsigned rx_count;
    bool locked;
    uint8_t *pending;
    unsigned tx_head, tx_count;
    guint watch;

    /* GLBRIDGE_DEBUG: who holds the record lock, and for how long. */
    bool debug, want_header;
    uint32_t holder_pid, holder_op;
    int64_t lock_ns, busy_since_ns, busy_logged_ns;
    unsigned tx_high;
};

/*
 * Create the aperture when the user passed -chardev ...,id=glbridge and map
 * it at the standard addresses. Returns NULL when no such chardev exists.
 */
GLBridgeState *glbridge_create_if_requested(void);

#endif
