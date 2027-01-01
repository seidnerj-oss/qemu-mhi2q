/*
 * Qualcomm shared memory (SMEM) as the boot loader leaves it, and the power
 * management processor (RPM) that takes requests through it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/atomic.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/qcom-smem.h"
#include "system/address-spaces.h"
#include "trace.h"

/*
 * Shared memory (SMEM) as the boot loader leaves it for the processors: a
 * header in the first pages and an information record in the last page, whose
 * address is in a pair of TCSR registers.  See the "qcom,smem" driver of Linux
 * for the structures.
 */
#define SMEM_INFO_PAGE_SIZE     0x1000
#define SMEM_INFO_OFFSET        0x20 /* in that page */
#define SMEM_INFO_MAGIC         0x49494953 /* "SIII" */
#define SMEM_VERSION_SBL        7
#define SMEM_GLOBAL_HEAP_V11    (11 << 16)

typedef struct QEMU_PACKED SmemTocEntry {
    uint32_t allocated;
    uint32_t offset;
    uint32_t size;
    uint32_t aux_base;
} SmemTocEntry;

typedef struct QEMU_PACKED SmemHeader {
    uint32_t proc_comm[16];
    uint32_t version[32];
    uint32_t initialized;
    uint32_t free_offset;
    uint32_t available;
    uint32_t reserved;
    SmemTocEntry toc[512];
} SmemHeader;

/* The items that exist from the start; the guest allocates the others. */
static const struct {
    uint16_t item;
    uint16_t offset;
    uint16_t size;
} smem_fixed_items[] = {
    { 0, offsetof(SmemHeader, proc_comm), sizeof_field(SmemHeader, proc_comm) },
    { 1, offsetof(SmemHeader, initialized), 16 },
    { 2, offsetof(SmemHeader, toc), sizeof_field(SmemHeader, toc) },
    { 3, offsetof(SmemHeader, version), sizeof_field(SmemHeader, version) },
    { 4, 0x20d0, 0x08 },
    { 5, 0x20d8, 0x04 },
    { 6, 0x20dc, 0xc8 },
    { 7, 0x21a4, 0x20 },
    { 8, 0x21c4, 0x04 },
};
#define SMEM_HEAP_START         0x21c8

/*
 * The power management processor (RPM).  The guest waits until the RPM has made
 * the channel for requests, so create that channel in shared memory, with the
 * RPM's half about to open.  Requests are acknowledged but change nothing.
 * See the "qcom,smd" driver of Linux for the structures.
 *
 * The number of a channel selects its table entry and its two memory items.
 * Number 0 belongs to the data channel between the modem and the application
 * processor, so the RPM has the next ones.
 */
#define SMEM_ITEM_SMD_TABLE     13
#define SMEM_ITEM_SMD_INFO      14
#define SMEM_ITEM_SMD_FIFO      338
#define SMD_RPM_CHANNEL         1 /* the first one */
#define SMD_FLAG_PACKET         (1 << 9)
#define SMD_STATE_OPENING       1
#define SMD_STATE_OPENED        2
#define SMD_RPM_FIFO_SIZE       1024

typedef struct QEMU_PACKED SmdTableEntry {
    char name[20];
    uint32_t cid;
    uint32_t flags;
    uint32_t ref_count;
} SmdTableEntry;

/* One direction of a channel, in the layout with word-sized flags */
typedef struct QEMU_PACKED SmdHalf {
    uint32_t state;
    uint32_t dsr;
    uint32_t cts;
    uint32_t cd;
    uint32_t ri;
    uint32_t head_moved;
    uint32_t tail_moved;
    uint32_t state_changed;
    uint32_t block_read_intr;
    uint32_t tail;
    uint32_t head;
} SmdHalf;

typedef struct QEMU_PACKED SmdRpmChannel {
    SmdHalf client;
    SmdHalf rpm;
    uint8_t fifo[2][SMD_RPM_FIFO_SIZE];
} SmdRpmChannel;

/* The processors that have a channel to the RPM */
static const uint32_t rpm_edges[] = {
    QCOM_SMD_EDGE_MODEM_RPM, QCOM_SMD_EDGE_APPS_RPM,
};

typedef struct QEMU_PACKED SmdRpmItems {
    SmdTableEntry table[64];
    SmdRpmChannel channel[ARRAY_SIZE(rpm_edges)];
} SmdRpmItems;

/* Precedes the data of each packet in a FIFO */
typedef struct QEMU_PACKED SmdPacketHeader {
    uint32_t length;
    uint32_t unused[4];
} SmdPacketHeader;

#define SMD_RPM_ADDR(channel, field) \
    ((channel) + offsetof(SmdRpmChannel, field))

/* See the "qcom,smd-rpm" driver of Linux. */
#define RPM_SERVICE_REQUEST     0x00716572 /* "req" */
#define RPM_MSG_ID              0x2367736d /* "msg#" */
#define RPM_SET_SLEEP           1

typedef struct QEMU_PACKED RpmRequest {
    uint32_t service;
    uint32_t length;        /* of what follows */
    uint32_t msg_id;
    uint32_t set;
    uint32_t type;
    uint32_t id;
    uint32_t data_length;
} RpmRequest;

typedef struct QEMU_PACKED RpmReply {
    uint32_t service;
    uint32_t length;        /* of what follows */
    uint32_t key;
    uint32_t key_length;
    uint32_t msg_id;
} RpmReply;

/*
 * Regulators, clocks and bus ports, by the names that Linux uses.  "blat" is
 * the latency that a bus port needs; guests send it like its bandwidth, and
 * only wait for the acknowledgment.
 */
static const char rpm_resources[][5] = {
    "smpa", "ldoa", "clk0", "clk1", "clk2", "clka", "qpic", "bmas", "bslv",
    "blat",
};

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

/* Copy between @buf and a FIFO, which wraps around at its end. */
static void smd_fifo_rw(hwaddr fifo, uint32_t pos, void *buf, uint32_t len,
                        bool is_write)
{
    pos %= SMD_RPM_FIFO_SIZE;
    while (len) {
        uint32_t n = MIN(len, SMD_RPM_FIFO_SIZE - pos);

        address_space_rw(&address_space_memory, fifo + pos,
                         MEMTXATTRS_UNSPECIFIED, buf, n, is_write);
        buf += n;
        len -= n;
        pos = 0;
    }
}

static int rpm_channel_index(uint32_t edge)
{
    for (int i = 0; i < ARRAY_SIZE(rpm_edges); i++) {
        if (rpm_edges[i] == edge) {
            return i;
        }
    }
    return -1;
}

static bool rpm_request_is_known(const RpmRequest *req, uint32_t length)
{
    if (length < sizeof(*req) ||
        le32_to_cpu(req->service) != RPM_SERVICE_REQUEST ||
        le32_to_cpu(req->length) != length - offsetof(RpmRequest, msg_id) ||
        le32_to_cpu(req->data_length) != length - sizeof(*req) ||
        le32_to_cpu(req->set) > RPM_SET_SLEEP) {
        return false;
    }
    for (int i = 0; i < ARRAY_SIZE(rpm_resources); i++) {
        if (!memcmp(&req->type, rpm_resources[i], sizeof(req->type))) {
            return true;
        }
    }
    return false;
}

/* Take one request and reply to it.  Returns false if there is none. */
static bool rpm_receive(hwaddr ch)
{
    uint32_t tail = smd_ld(SMD_RPM_ADDR(ch, client.tail)) % SMD_RPM_FIFO_SIZE;
    uint32_t used = (smd_ld(SMD_RPM_ADDR(ch, client.head)) - tail) %
                    SMD_RPM_FIFO_SIZE;
    uint32_t head = smd_ld(SMD_RPM_ADDR(ch, rpm.head)) % SMD_RPM_FIFO_SIZE;
    uint32_t room = (smd_ld(SMD_RPM_ADDR(ch, rpm.tail)) - head - 1) %
                    SMD_RPM_FIFO_SIZE;
    struct QEMU_PACKED {
        SmdPacketHeader h;
        RpmReply r;
    } reply = {
        .h.length = cpu_to_le32(sizeof(RpmReply)),
        .r = {
            .service = cpu_to_le32(RPM_SERVICE_REQUEST),
            .length = cpu_to_le32(sizeof(RpmReply) - offsetof(RpmReply, key)),
            .key = cpu_to_le32(RPM_MSG_ID),
            .key_length = cpu_to_le32(sizeof(reply.r.msg_id)),
        },
    };
    SmdPacketHeader h;
    RpmRequest req = {};
    uint32_t length;
    bool known;

    /* Read the data only after the index that announces it. */
    smp_rmb();
    if (used < sizeof(h) || room < sizeof(reply)) {
        return false;
    }
    smd_fifo_rw(SMD_RPM_ADDR(ch, fifo[0]), tail, &h, sizeof(h), false);
    length = le32_to_cpu(h.length);
    if (length > used - sizeof(h)) {
        return false;
    }
    smd_fifo_rw(SMD_RPM_ADDR(ch, fifo[0]), tail + sizeof(h), &req,
                MIN(length, sizeof(req)), false);
    smd_st(SMD_RPM_ADDR(ch, client.tail),
           (tail + sizeof(h) + length) % SMD_RPM_FIFO_SIZE);
    smd_st(SMD_RPM_ADDR(ch, rpm.tail_moved), 1);

    known = rpm_request_is_known(&req, length);
    trace_qcom_smd_rpm_request(le32_to_cpu(req.msg_id), le32_to_cpu(req.set),
                              le32_to_cpu(req.type), le32_to_cpu(req.id),
                              length, known);
    if (!known) {
        qemu_log_mask(LOG_UNIMP, "qcom-smd-rpm: no answer to request: service "
                      "0x%" PRIx32 " set %" PRIu32 " type 0x%" PRIx32 " id %" PRIu32
                      " length %" PRIu32 "\n", le32_to_cpu(req.service),
                      le32_to_cpu(req.set), le32_to_cpu(req.type),
                      le32_to_cpu(req.id), length);
        return true;
    }
    reply.r.msg_id = req.msg_id;
    smd_fifo_rw(SMD_RPM_ADDR(ch, fifo[1]), head, &reply, sizeof(reply), true);
    /* Write the index only after the data that it announces. */
    smp_wmb();
    smd_st(SMD_RPM_ADDR(ch, rpm.head),
           (head + sizeof(reply)) % SMD_RPM_FIFO_SIZE);
    smd_st(SMD_RPM_ADDR(ch, rpm.head_moved), 1);
    return true;
}

static void rpm_doorbell(void *opaque, int n, int level)
{
    QcomSmdRpmState *s = opaque;
    hwaddr ch = s->smem_base + SMEM_HEAP_START +
                offsetof(SmdRpmItems, channel[rpm_channel_index(s->edge)]);
    bool notify = false;
    uint32_t client;

    if (!level) {
        return;
    }
    client = smd_ld(SMD_RPM_ADDR(ch, client.state));
    if (client != SMD_STATE_OPENING && client != SMD_STATE_OPENED) {
        return;
    }
    if (smd_ld(SMD_RPM_ADDR(ch, rpm.state)) != SMD_STATE_OPENED) {
        smd_st(SMD_RPM_ADDR(ch, rpm.state), SMD_STATE_OPENED);
        smd_st(SMD_RPM_ADDR(ch, rpm.state_changed), 1);
        notify = true;
    }
    smd_st(SMD_RPM_ADDR(ch, client.state_changed), 0);
    smd_st(SMD_RPM_ADDR(ch, client.head_moved), 0);
    /* A request that arrives from now on sets the flag again. */
    smp_mb();
    while (rpm_receive(ch)) {
        notify = true;
    }
    if (notify) {
        qemu_irq_pulse(s->irq);
    }
}

static void smem_add_item(SmemHeader *h, int item, uint32_t offset,
                          uint32_t size)
{
    h->toc[item].allocated = cpu_to_le32(1);
    h->toc[item].offset = cpu_to_le32(offset);
    h->toc[item].size = cpu_to_le32(size);
}

/* Returns the offset of the first free byte after the channels. */
static uint32_t smem_init_rpm_channels(hwaddr base, SmemHeader *h)
{
    g_autofree SmdRpmItems *smd = g_new0(SmdRpmItems, 1);

    QEMU_BUILD_BUG_ON(sizeof(smd->table) != 0x800);
    QEMU_BUILD_BUG_ON(sizeof(SmdHalf) != 44);

    smem_add_item(h, SMEM_ITEM_SMD_TABLE,
                  SMEM_HEAP_START + offsetof(SmdRpmItems, table),
                  sizeof(smd->table));
    for (int i = 0; i < ARRAY_SIZE(rpm_edges); i++) {
        int cid = SMD_RPM_CHANNEL + i;
        SmdTableEntry *entry = &smd->table[cid];
        SmdRpmChannel *ch = &smd->channel[i];
        uint32_t offset = SMEM_HEAP_START + offsetof(SmdRpmItems, channel[i]);

        pstrcpy(entry->name, sizeof(entry->name), "rpm_requests");
        entry->cid = cpu_to_le32(cid);
        entry->flags = cpu_to_le32(rpm_edges[i] | SMD_FLAG_PACKET);
        entry->ref_count = cpu_to_le32(1);

        ch->rpm.state = cpu_to_le32(SMD_STATE_OPENING);
        ch->rpm.dsr = cpu_to_le32(1);
        ch->rpm.cts = cpu_to_le32(1);
        ch->rpm.cd = cpu_to_le32(1);
        ch->rpm.state_changed = cpu_to_le32(1);

        smem_add_item(h, SMEM_ITEM_SMD_INFO + cid,
                      offset + offsetof(SmdRpmChannel, client),
                      sizeof(ch->client) + sizeof(ch->rpm));
        smem_add_item(h, SMEM_ITEM_SMD_FIFO + cid,
                      offset + offsetof(SmdRpmChannel, fifo),
                      sizeof(ch->fifo));
    }
    rom_add_blob_fixed("qcom-smem.smd-rpm", smd, sizeof(*smd),
                       base + SMEM_HEAP_START);
    return SMEM_HEAP_START + sizeof(*smd);
}

hwaddr qcom_smem_info_addr(hwaddr base, uint32_t size)
{
    return base + size - SMEM_INFO_PAGE_SIZE + SMEM_INFO_OFFSET;
}

hwaddr qcom_smem_init(hwaddr base, uint32_t size, const QcomSmemItem *items,
                      unsigned int count)
{
    g_autofree SmemHeader *h = g_new0(SmemHeader, 1);
    uint32_t info[4] = {
        cpu_to_le32(SMEM_INFO_MAGIC),
        cpu_to_le32(size),
        cpu_to_le32(base),
    };
    hwaddr info_addr = qcom_smem_info_addr(base, size);
    uint32_t free_offset;

    QEMU_BUILD_BUG_ON(sizeof(SmemHeader) != 0x20d0);

    h->version[SMEM_VERSION_SBL] = cpu_to_le32(SMEM_GLOBAL_HEAP_V11);
    h->initialized = cpu_to_le32(1);
    for (int i = 0; i < ARRAY_SIZE(smem_fixed_items); i++) {
        smem_add_item(h, smem_fixed_items[i].item, smem_fixed_items[i].offset,
                      smem_fixed_items[i].size);
    }
    free_offset = smem_init_rpm_channels(base, h);
    for (unsigned int i = 0; i < count; i++) {
        /* Guests allocate in steps of 8 bytes. */
        free_offset = ROUND_UP(free_offset, 8);
        smem_add_item(h, items[i].item, free_offset, items[i].size);
        rom_add_blob_fixed("qcom-smem.item", items[i].data, items[i].size,
                           base + free_offset);
        free_offset += items[i].size;
    }
    free_offset = ROUND_UP(free_offset, 8);
    h->free_offset = cpu_to_le32(free_offset);
    h->available = cpu_to_le32(size - SMEM_INFO_PAGE_SIZE - free_offset);

    rom_add_blob_fixed("qcom-smem.header", h, sizeof(*h), base);
    rom_add_blob_fixed("qcom-smem.info", info, sizeof(info), info_addr);
    return info_addr;
}

static void qcom_smd_rpm_realize(DeviceState *dev, Error **errp)
{
    QcomSmdRpmState *s = QCOM_SMD_RPM(dev);

    if (rpm_channel_index(s->edge) < 0) {
        error_setg(errp, "edge %u has no channel to the RPM", s->edge);
        return;
    }
    qdev_init_gpio_in(dev, rpm_doorbell, 1);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
}

static const Property qcom_smd_rpm_properties[] = {
    DEFINE_PROP_UINT64("smem-base", QcomSmdRpmState, smem_base, 0),
    DEFINE_PROP_UINT32("edge", QcomSmdRpmState, edge, 0),
};

static void qcom_smd_rpm_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    /* All state is in shared memory. */
    dc->realize = qcom_smd_rpm_realize;
    device_class_set_props(dc, qcom_smd_rpm_properties);
}

static const TypeInfo qcom_smd_rpm_info = {
    .name = TYPE_QCOM_SMD_RPM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(QcomSmdRpmState),
    .class_init = qcom_smd_rpm_class_init,
};

static void qcom_smem_register_types(void)
{
    type_register_static(&qcom_smd_rpm_info);
}

type_init(qcom_smem_register_types)
