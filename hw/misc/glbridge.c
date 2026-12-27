/*
 * Experimental GLES forwarding aperture (emulator-only host service)
 *
 * A guest shim that replaces the firmware's EGL/GLES libraries sends GL
 * command records through this aperture to a host renderer on a chardev,
 * and reads replies back. It models no real hardware; both MHI2 machines
 * map it only when the user passes -chardev ...,id=glbridge.
 *
 * MMIO (GLBRIDGE_MMIO_SIZE bytes):
 *   0x00 R   magic "GLBR" (0x474c4252)
 *   0x04 W   send N bytes from the TX window at 0x1000 (N <= 4096)
 *   0x08 R   min(RX bytes pending, 4096)
 *   0x0c R   pop one RX byte
 *   0x10 R   try to take the record lock: 0 = taken, 1 = busy or TX full
 *        W   release the record lock
 *   0x14 W   drop N RX bytes (N <= 4096)
 *   0x18 R   bulk window size
 *   0x1c W   send N bytes from the bulk TX window (RAM offset 0)
 *   0x20 R   RX bytes pending
 *   0x24 W   drop N RX bytes (any size)
 *   0x1000-0x1fff  TX window
 *   0x2000-0x2fff  RX bytes, readable in place
 * RAM (GLBRIDGE_RAM_SIZE bytes): bulk TX window, then the RX buffer.
 *
 * Based on hw/arm/mhi2_harman.c from iscle/qemu-mhi2.
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/misc/glbridge.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "system/address-spaces.h"

#define GLBRIDGE_MAGIC          0x474c4252
/* Existing guest shims limit one locked record to 16 MiB plus its header. */
#define GLBRIDGE_MAX_RECORD     (16 * MiB + 20)
#define GLBRIDGE_TX_BYTES       (2 * GLBRIDGE_MAX_RECORD)

#define R_MAGIC         0x00
#define R_SEND          0x04
#define R_RX_AVAIL      0x08
#define R_RX_POP        0x0c
#define R_LOCK          0x10
#define R_RX_DROP       0x14
#define R_BULK_SIZE     0x18
#define R_BULK_SEND     0x1c
#define R_RX_COUNT      0x20
#define R_RX_DROP_ANY   0x24
#define TX_WINDOW       0x1000
#define RX_WINDOW       0x2000

static gboolean glbridge_writable(void *unused, GIOCondition condition,
                                  void *opaque);

static void glbridge_drain(GLBridgeState *s)
{
    unsigned budget = 256 * KiB;

    while (s->tx_count && budget && qemu_chr_fe_backend_open(&s->chr)) {
        unsigned n = MIN(budget, MIN(s->tx_count,
                                     GLBRIDGE_TX_BYTES - s->tx_head));
        int written = qemu_chr_fe_write(&s->chr, s->pending + s->tx_head, n);

        if (written <= 0) {
            break;
        }
        s->tx_head = (s->tx_head + written) % GLBRIDGE_TX_BYTES;
        s->tx_count -= written;
        budget -= written;
    }
    if (s->tx_count && !s->watch && qemu_chr_fe_backend_open(&s->chr)) {
        s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                         glbridge_writable, s);
    }
}

static gboolean glbridge_writable(void *unused, GIOCondition condition,
                                  void *opaque)
{
    GLBridgeState *s = opaque;

    s->watch = 0;
    if (!(condition & G_IO_HUP)) {
        glbridge_drain(s);
    }
    return G_SOURCE_REMOVE;
}

static int64_t glbridge_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
}

/*
 * The first chunk sent under a lock starts with the record header
 * {119, 8, pid, context, op, length}.
 */
static void glbridge_note_header(GLBridgeState *s, const uint8_t *data,
                                 unsigned length)
{
    if (!s->debug || !s->want_header || length < 24) {
        return;
    }
    s->want_header = false;
    s->holder_pid = ldl_le_p(data + 8);
    s->holder_op = ldl_le_p(data + 16);
}

static void glbridge_queue(GLBridgeState *s, const uint8_t *data,
                           unsigned length)
{
    unsigned tail, first;

    glbridge_note_header(s, data, length);
    if (s->debug && s->tx_count + length > s->tx_high + 4 * MiB) {
        s->tx_high = s->tx_count + length;
        fprintf(stderr, "glbridge: %" PRId64 " TX backlog %u bytes\n",
                glbridge_now() / 1000000, s->tx_high);
    } else if (s->debug && s->tx_count + length < s->tx_high / 2) {
        s->tx_high = 0;
    }

    if (length > GLBRIDGE_TX_BYTES - s->tx_count) {
        error_report("glbridge: TX exceeds reserved record capacity");
        return;
    }
    tail = (s->tx_head + s->tx_count) % GLBRIDGE_TX_BYTES;
    first = MIN(length, GLBRIDGE_TX_BYTES - tail);
    memcpy(s->pending + tail, data, first);
    memcpy(s->pending, data + first, length - first);
    s->tx_count += length;
    glbridge_drain(s);
}

static void glbridge_clear(GLBridgeState *s)
{
    if (s->watch) {
        g_source_remove(s->watch);
        s->watch = 0;
    }
    s->tx_head = s->tx_count = 0;
    s->rx_count = 0;
    s->locked = false;
}

static void glbridge_drop_rx(GLBridgeState *s, unsigned n)
{
    s->rx_count -= n;
    memmove(s->rx, s->rx + n, s->rx_count);
    qemu_chr_fe_accept_input(&s->chr);
}

static void glbridge_event(void *opaque, QEMUChrEvent event)
{
    GLBridgeState *s = opaque;

    if (event == CHR_EVENT_OPENED) {
        glbridge_drain(s);
    } else if (event == CHR_EVENT_CLOSED) {
        glbridge_clear(s);
    }
}

static int glbridge_can_receive(void *opaque)
{
    GLBridgeState *s = opaque;

    return GLBRIDGE_BULK_BYTES - s->rx_count;
}

static void glbridge_receive(void *opaque, const uint8_t *buf, int size)
{
    GLBridgeState *s = opaque;

    memcpy(s->rx + s->rx_count, buf, size);
    s->rx_count += size;
}

static uint64_t glbridge_read(void *opaque, hwaddr addr, unsigned size)
{
    GLBridgeState *s = opaque;

    switch (addr) {
    case R_MAGIC:
        return GLBRIDGE_MAGIC;
    case R_LOCK: {
        /*
         * Apply backpressure before accepting a record, without sleeping
         * under the BQL. The guest's lock retry yields its CPU.
         */
        bool held = s->locked ||
                    s->tx_count > GLBRIDGE_TX_BYTES - GLBRIDGE_MAX_RECORD;
        if (!held) {
            s->locked = true;
        }
        if (s->debug) {
            int64_t now = glbridge_now();
            if (!held) {
                if (s->rx_count) {
                    fprintf(stderr, "glbridge: %" PRId64 " lock granted with "
                            "%u stale RX bytes\n", now / 1000000, s->rx_count);
                }
                s->lock_ns = now;
                s->want_header = true;
                s->holder_pid = s->holder_op = 0;
                s->busy_since_ns = 0;
            } else if (!s->busy_since_ns) {
                s->busy_since_ns = s->busy_logged_ns = now;
            } else if (now - s->busy_logged_ns > NANOSECONDS_PER_SECOND) {
                s->busy_logged_ns = now;
                fprintf(stderr, "glbridge: %" PRId64 " lock busy for %" PRId64
                        " ms: holder pid %u op %u held %" PRId64 " ms, "
                        "TX %u, RX %u\n", now / 1000000,
                        (now - s->busy_since_ns) / 1000000, s->holder_pid,
                        s->holder_op, (now - s->lock_ns) / 1000000,
                        s->tx_count, s->rx_count);
            }
        }
        return held;
    }
    case R_RX_AVAIL:
        return MIN(s->rx_count, GLBRIDGE_TX_WINDOW);
    case R_BULK_SIZE:
        return GLBRIDGE_BULK_BYTES;
    case R_RX_COUNT:
        return s->rx_count;
    case R_RX_POP:
        if (s->rx_count) {
            uint8_t value = s->rx[0];

            glbridge_drop_rx(s, 1);
            return value;
        }
        return 0;
    }
    if (addr >= RX_WINDOW && addr - RX_WINDOW + size <= s->rx_count) {
        uint64_t value = 0;

        for (unsigned i = 0; i < size; i++) {
            value |= (uint64_t)s->rx[addr - RX_WINDOW + i] << (8 * i);
        }
        return value;
    }
    return 0;
}

static void glbridge_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    GLBridgeState *s = opaque;

    if (addr == R_LOCK) {
        if (s->debug && s->locked) {
            int64_t held = glbridge_now() - s->lock_ns;
            if (held > 250 * 1000000LL) {
                fprintf(stderr, "glbridge: %" PRId64 " pid %u op %u held the "
                        "lock %" PRId64 " ms (TX %u, RX %u)\n",
                        glbridge_now() / 1000000, s->holder_pid, s->holder_op,
                        held / 1000000, s->tx_count, s->rx_count);
            }
        }
        s->locked = false;
    } else if (((addr == R_RX_DROP && value <= GLBRIDGE_TX_WINDOW) ||
                addr == R_RX_DROP_ANY) && value <= s->rx_count) {
        glbridge_drop_rx(s, value);
    } else if (addr >= TX_WINDOW && addr + size <= RX_WINDOW) {
        for (unsigned i = 0; i < size; i++) {
            s->tx[addr - TX_WINDOW + i] = value >> (i * 8);
        }
    } else if (addr == R_SEND && value <= sizeof(s->tx)) {
        glbridge_queue(s, s->tx, value);
    } else if (addr == R_BULK_SEND && value <= GLBRIDGE_BULK_BYTES) {
        glbridge_queue(s, s->bulk_tx, value);
    }
}

static const MemoryRegionOps glbridge_ops = {
    .read = glbridge_read,
    .write = glbridge_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void glbridge_reset(DeviceState *dev)
{
    glbridge_clear(GLBRIDGE(dev));
}

static void glbridge_realize(DeviceState *dev, Error **errp)
{
    GLBridgeState *s = GLBRIDGE(dev);

    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "glbridge needs a chardev");
        return;
    }
    memory_region_init_io(&s->mmio, OBJECT(dev), &glbridge_ops, s,
                          "glbridge", GLBRIDGE_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    /*
     * RAM staging avoids trapping each pixel word through MMIO. Control
     * registers still serialize complete records and bound both lengths.
     */
    if (!memory_region_init_ram(&s->ram, OBJECT(dev), "glbridge-bulk",
                                GLBRIDGE_RAM_SIZE, errp)) {
        return;
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->ram);
    s->bulk_tx = memory_region_get_ram_ptr(&s->ram);
    s->rx = s->bulk_tx + GLBRIDGE_BULK_BYTES;
    s->pending = g_malloc(GLBRIDGE_TX_BYTES);
    s->debug = getenv("GLBRIDGE_DEBUG") != NULL;
    qemu_chr_fe_set_handlers(&s->chr, glbridge_can_receive, glbridge_receive,
                             glbridge_event, NULL, s, NULL, true);
}

static void glbridge_unrealize(DeviceState *dev)
{
    GLBridgeState *s = GLBRIDGE(dev);

    glbridge_clear(s);
    qemu_chr_fe_deinit(&s->chr, false);
    g_free(s->pending);
    s->pending = NULL;
}

static const Property glbridge_properties[] = {
    DEFINE_PROP_CHR("chardev", GLBridgeState, chr),
};

static void glbridge_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Experimental GLES forwarding aperture (host service)";
    dc->realize = glbridge_realize;
    dc->unrealize = glbridge_unrealize;
    device_class_set_legacy_reset(dc, glbridge_reset);
    device_class_set_props(dc, glbridge_properties);
    /* Not migratable: in-flight records live in the host renderer. */
    dc->user_creatable = false;
}

static const TypeInfo glbridge_info = {
    .name = TYPE_GLBRIDGE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(GLBridgeState),
    .class_init = glbridge_class_init,
};

static void glbridge_register_types(void)
{
    type_register_static(&glbridge_info);
}

type_init(glbridge_register_types)

GLBridgeState *glbridge_create_if_requested(void)
{
    Chardev *chr = qemu_chr_find("glbridge");
    DeviceState *dev;

    if (!chr) {
        return NULL;
    }
    dev = qdev_new(TYPE_GLBRIDGE);
    qdev_prop_set_chr(dev, "chardev", chr);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, GLBRIDGE_MMIO_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, GLBRIDGE_RAM_BASE);
    return GLBRIDGE(dev);
}
