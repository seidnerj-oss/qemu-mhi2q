/*
 * The far end of one Qualcomm shared memory (SMD) channel.
 *
 * Shared memory holds a table of channels.  The number of a channel selects
 * its entry and two memory items: the two halves of its state, and the two
 * FIFOs.  The application processor, which this device stands in for, has the
 * first half and writes to the first FIFO.  See the "qcom,smem" and "qcom,smd"
 * drivers of Linux for the structures.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/misc/qcom-smd-peer.h"
#include "system/address-spaces.h"
#include "trace.h"

#define SMEM_TOC                0xd0
#define SMEM_ITEM_SMD_TABLE     13
#define SMEM_ITEM_SMD_INFO      14
#define SMEM_ITEM_SMD_FIFO      338

typedef struct QEMU_PACKED SmemTocEntry {
    uint32_t allocated;
    uint32_t offset;
    uint32_t size;
    uint32_t aux_base;
} SmemTocEntry;

#define SMD_CHANNELS            64
#define SMD_FLAGS_EDGE_MASK     0xff
#define SMD_EDGE_APPS_MODEM     0

typedef struct QEMU_PACKED SmdTableEntry {
    char name[20];
    uint32_t cid;
    uint32_t flags;
    uint32_t ref_count;
} SmdTableEntry;

enum {
    SMD_STATE_CLOSED,
    SMD_STATE_OPENING,
    SMD_STATE_OPENED,
};

/*
 * One direction of a channel, in the layout with byte-sized flags.  The writer
 * owns it, but the reader moves the tail and clears the three flags that
 * announce a change.
 */
typedef struct QEMU_PACKED SmdHalf {
    uint32_t state;
    uint8_t dsr;
    uint8_t cts;
    uint8_t cd;
    uint8_t ri;
    uint8_t head_moved;
    uint8_t tail_moved;
    uint8_t state_changed;
    uint8_t block_read_intr;
    uint32_t tail;
    uint32_t head;
} SmdHalf;

/* Where the channel is */
typedef struct SmdChannel {
    hwaddr own, guest;          /* the halves */
    hwaddr tx, rx;              /* the FIFOs, as this device sees them */
    uint32_t fifo_size;         /* of each */
} SmdChannel;

static uint32_t smd_ld(hwaddr addr)
{
    return address_space_ldl_le(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, NULL);
}

static void smd_st(hwaddr addr, uint32_t val)
{
    address_space_stl_le(&address_space_memory, addr, val,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

static void smd_st_flag(hwaddr addr, uint8_t val)
{
    address_space_stb(&address_space_memory, addr, val, MEMTXATTRS_UNSPECIFIED,
                      NULL);
}

#define HALF_LD(half, field) smd_ld((half) + offsetof(SmdHalf, field))
#define HALF_ST(half, field, val) \
    smd_st((half) + offsetof(SmdHalf, field), (val))
#define HALF_ST_FLAG(half, field, val) \
    smd_st_flag((half) + offsetof(SmdHalf, field), (val))

/* Find an item of shared memory that has at least this size. */
static bool smem_find(QcomSmdPeerState *s, uint32_t item, uint32_t min_size,
                      hwaddr *addr, uint32_t *size)
{
    SmemTocEntry e;

    address_space_read(&address_space_memory,
                       s->smem_base + SMEM_TOC + item * sizeof(e),
                       MEMTXATTRS_UNSPECIFIED, &e, sizeof(e));
    *addr = s->smem_base + le32_to_cpu(e.offset);
    *size = le32_to_cpu(e.size);
    return e.allocated && *size >= min_size;
}

static bool smd_find_channel(QcomSmdPeerState *s, SmdChannel *c)
{
    hwaddr table;
    uint32_t size;

    if (!smem_find(s, SMEM_ITEM_SMD_TABLE, SMD_CHANNELS * sizeof(SmdTableEntry),
                   &table, &size)) {
        return false;
    }
    for (int i = 0; i < SMD_CHANNELS; i++) {
        SmdTableEntry e;
        address_space_read(&address_space_memory, table + i * sizeof(e),
                           MEMTXATTRS_UNSPECIFIED, &e, sizeof(e));
        if (!e.ref_count || strncmp(e.name, s->channel, sizeof(e.name)) ||
            (le32_to_cpu(e.flags) & SMD_FLAGS_EDGE_MASK) !=
            SMD_EDGE_APPS_MODEM) {
            continue;
        }
        if (!smem_find(s, SMEM_ITEM_SMD_INFO + i, 2 * sizeof(SmdHalf),
                       &c->own, &size) ||
            !smem_find(s, SMEM_ITEM_SMD_FIFO + i, 2, &c->tx, &size)) {
            return false;
        }
        c->guest = c->own + sizeof(SmdHalf);
        c->fifo_size = size / 2;
        c->rx = c->tx + c->fifo_size;
        return true;
    }
    return false;
}

static bool smd_is_open(SmdChannel *c)
{
    return HALF_LD(c->own, state) == SMD_STATE_OPENED &&
           HALF_LD(c->guest, state) == SMD_STATE_OPENED;
}

static void smd_set_state(SmdChannel *c, uint32_t state)
{
    bool on = state == SMD_STATE_OPENED;

    if (on) {
        HALF_ST(c->own, head, 0);
        HALF_ST(c->own, tail, 0);
        HALF_ST_FLAG(c->own, head_moved, 0);
        HALF_ST_FLAG(c->own, tail_moved, 0);
        /* Ask for the doorbell whenever the guest has read something. */
        HALF_ST_FLAG(c->own, block_read_intr, 0);
    }
    HALF_ST_FLAG(c->own, dsr, on);
    HALF_ST_FLAG(c->own, cts, on);
    HALF_ST_FLAG(c->own, cd, on);
    /* The guest may use the half as soon as it sees the new state. */
    smp_wmb();
    HALF_ST(c->own, state, state);
    HALF_ST_FLAG(c->own, state_changed, 1);
}

/* Follow the state of the guest's half.  Returns whether ours has changed. */
static bool smd_follow_state(QcomSmdPeerState *s, SmdChannel *c)
{
    uint32_t guest = HALF_LD(c->guest, state);
    bool want = guest == SMD_STATE_OPENING || guest == SMD_STATE_OPENED;
    bool is = HALF_LD(c->own, state) == SMD_STATE_OPENED;

    if (want == is) {
        return false;
    }
    smd_set_state(c, want ? SMD_STATE_OPENED : SMD_STATE_CLOSED);
    trace_qcom_smd_peer_state(s->channel, want);
    return true;
}

static void smd_peer_update(QcomSmdPeerState *s);

static gboolean smd_peer_can_write(void *do_not_use, GIOCondition cond,
                                   void *opaque)
{
    QcomSmdPeerState *s = opaque;

    s->watch = 0;
    smd_peer_update(s);
    return G_SOURCE_REMOVE;
}

/*
 * Pass on what the guest has written, as far as the character device takes it.
 * Returns whether it took anything.
 */
static bool smd_drain(QcomSmdPeerState *s, SmdChannel *c)
{
    uint32_t tail = HALF_LD(c->guest, tail) % c->fifo_size;
    uint32_t head = HALF_LD(c->guest, head) % c->fifo_size;
    bool any = false;

    /* Read the data only after the index that announces it. */
    smp_rmb();
    while (tail != head) {
        uint8_t buf[256];
        int n = MIN(sizeof(buf), (head > tail ? head : c->fifo_size) - tail);

        address_space_read(&address_space_memory, c->rx + tail,
                           MEMTXATTRS_UNSPECIFIED, buf, n);
        if (qemu_chr_fe_backend_connected(&s->chr)) {
            n = qemu_chr_fe_write(&s->chr, buf, n);
        }
        if (n <= 0) {
            if (!s->watch) {
                s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                                 smd_peer_can_write, s);
            }
            break;
        }
        trace_qcom_smd_peer_data(s->channel, "from", n);
        tail = (tail + n) % c->fifo_size;
        any = true;
    }
    if (any) {
        HALF_ST(c->guest, tail, tail);
        HALF_ST_FLAG(c->own, tail_moved, 1);
    }
    return any;
}

static void smd_peer_update(QcomSmdPeerState *s)
{
    SmdChannel c;
    bool notify, open;

    if (!smd_find_channel(s, &c)) {
        return;
    }
    HALF_ST_FLAG(c.guest, state_changed, 0);
    HALF_ST_FLAG(c.guest, head_moved, 0);
    HALF_ST_FLAG(c.guest, tail_moved, 0);
    /* What changes from now on sets a flag again. */
    smp_mb();
    notify = smd_follow_state(s, &c);
    open = smd_is_open(&c);
    if (open && smd_drain(s, &c)) {
        notify = true;
    }
    if (notify) {
        qemu_irq_pulse(s->irq);
    }
    if (open) {
        /* The guest may have made room. */
        qemu_chr_fe_accept_input(&s->chr);
    }
}

static void smd_peer_doorbell(void *opaque, int n, int level)
{
    if (level) {
        smd_peer_update(opaque);
    }
}

static uint32_t smd_room(SmdChannel *c)
{
    uint32_t used = (HALF_LD(c->own, head) % c->fifo_size + c->fifo_size -
                     HALF_LD(c->own, tail) % c->fifo_size) % c->fifo_size;

    return c->fifo_size - 1 - used;
}

static int smd_peer_can_receive(void *opaque)
{
    QcomSmdPeerState *s = opaque;
    SmdChannel c;

    if (!smd_find_channel(s, &c) || !smd_is_open(&c)) {
        return 0;
    }
    return MIN(smd_room(&c), INT_MAX);
}

static void smd_peer_receive(void *opaque, const uint8_t *buf, int size)
{
    QcomSmdPeerState *s = opaque;
    SmdChannel c;
    uint32_t head;

    if (!smd_find_channel(s, &c) || !smd_is_open(&c) || size > smd_room(&c)) {
        return; /* it has changed since smd_peer_can_receive() */
    }
    trace_qcom_smd_peer_data(s->channel, "to", size);
    head = HALF_LD(c.own, head) % c.fifo_size;
    while (size) {
        uint32_t n = MIN(size, c.fifo_size - head);

        address_space_write(&address_space_memory, c.tx + head,
                            MEMTXATTRS_UNSPECIFIED, buf, n);
        buf += n;
        size -= n;
        head = (head + n) % c.fifo_size;
    }
    /* Write the index only after the data that it announces. */
    smp_wmb();
    HALF_ST(c.own, head, head);
    HALF_ST_FLAG(c.own, head_moved, 1);
    qemu_irq_pulse(s->irq);
}

static void smd_peer_realize(DeviceState *dev, Error **errp)
{
    QcomSmdPeerState *s = QCOM_SMD_PEER(dev);

    QEMU_BUILD_BUG_ON(sizeof(SmdHalf) != 20);

    if (!s->channel || !*s->channel ||
        strlen(s->channel) > sizeof_field(SmdTableEntry, name)) {
        error_setg(errp, "qcom-smd-peer: 'channel' must have 1 to %zu "
                   "characters", sizeof_field(SmdTableEntry, name));
        return;
    }
    qemu_chr_fe_set_handlers(&s->chr, smd_peer_can_receive, smd_peer_receive,
                             NULL, NULL, s, NULL, true);
}

static void smd_peer_instance_init(Object *obj)
{
    QcomSmdPeerState *s = QCOM_SMD_PEER(obj);

    qdev_init_gpio_in(DEVICE(obj), smd_peer_doorbell, 1);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property smd_peer_properties[] = {
    DEFINE_PROP_UINT64("smem-base", QcomSmdPeerState, smem_base, 0),
    DEFINE_PROP_STRING("channel", QcomSmdPeerState, channel),
    DEFINE_PROP_CHR("chardev", QcomSmdPeerState, chr),
};

static void smd_peer_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = smd_peer_realize;
    device_class_set_props(dc, smd_peer_properties);
}

static const TypeInfo smd_peer_types[] = {
    {
        .name = TYPE_QCOM_SMD_PEER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomSmdPeerState),
        .instance_init = smd_peer_instance_init,
        .class_init = smd_peer_class_init,
    },
};

DEFINE_TYPES(smd_peer_types)
