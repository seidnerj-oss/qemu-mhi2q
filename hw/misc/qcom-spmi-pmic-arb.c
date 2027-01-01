/*
 * Qualcomm SPMI PMIC arbiter, version 2, with a PM8019 behind it.
 *
 * Every PMIC peripheral has 256 registers and its own arbiter channel.  The
 * channel table in the core registers says which one.  A write to the command
 * register of a channel runs a transaction of up to 8 bytes, which completes
 * at once here.  The PMIC has an identity and stores what is written to it;
 * its regulators, clocks and converters do nothing.
 *
 * The register layout is that of the "qcom,spmi-pmic-arb" driver of Linux.
 * Not modeled: interrupts from the PMIC, and channel ownership.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "hw/core/resettable.h"
#include "hw/misc/qcom-spmi-pmic-arb.h"
#include "migration/vmstate.h"
#include "trace.h"

#define CORE_SIZE           0x1000
#define CORE_VERSION        0x000
#define CORE_VERSION_V2     0x20010000
#define CORE_TABLE          0x800

/* Each channel has a page for every execution environment. */
#define EE_SIZE             0x1000
#define CHNLS_SIZE          0x800000

#define CHAN_CMD            0x00
#define CHAN_CONFIG         0x04
#define CHAN_STATUS         0x08
#define CHAN_WDATA0         0x10
#define CHAN_WDATA1         0x14
#define CHAN_RDATA0         0x18
#define CHAN_RDATA1         0x1c

#define STATUS_DONE         BIT(0)
#define STATUS_FAILURE      BIT(1)
#define STATUS_DENIED       BIT(2)

enum {
    OP_EXT_WRITEL = 0,
    OP_EXT_READL = 1,
    OP_EXT_WRITE = 2,
    OP_EXT_READ = 13,
    OP_WRITE = 14,
    OP_READ = 15,
    OP_ZERO_WRITE = 16,
};

/* Registers 0 to 5 of a peripheral hold its revision and type. */
#define PERIPH_RO_REGS      6

#define PMIC_TYPE           0x104
#define PMIC_TYPE_QCOM      0x51
#define PMIC_SUBTYPE        0x105
#define PMIC_SUBTYPE_PM8019 0x03
#define PMIC_REV4           0x103

#define PPID(slave, periph) ((slave) << 8 | (periph))

/* The peripherals of the PM8019, one channel each */
static const struct {
    uint16_t first;
    uint16_t last;
} pm8019_periphs[] = {
    { PPID(0, 0x01), PPID(0, 0x01) },   /* identity */
    { PPID(0, 0x08), PPID(0, 0x08) },   /* power on */
    { PPID(0, 0x31), PPID(0, 0x31) },   /* voltage ADC */
    { PPID(0, 0x34), PPID(0, 0x34) },   /* ADC thermal monitor */
    { PPID(0, 0x5b), PPID(0, 0x5d) },   /* clock dividers */
    { PPID(0, 0x60), PPID(0, 0x61) },   /* real-time clock */
    { PPID(0, 0xa0), PPID(0, 0xa5) },   /* multi-purpose pins */
    { PPID(0, 0xc0), PPID(0, 0xc5) },   /* GPIOs */
    { PPID(1, 0x14), PPID(1, 0x1f) },   /* switching regulators */
    { PPID(1, 0x40), PPID(1, 0x4f) },   /* linear regulators */
};

/* Returns the peripheral of a channel, or 0 if the channel is not in use. */
static uint16_t channel_ppid(unsigned chan)
{
    for (int i = 0; i < ARRAY_SIZE(pm8019_periphs); i++) {
        unsigned count = pm8019_periphs[i].last - pm8019_periphs[i].first + 1;

        if (chan < count) {
            return pm8019_periphs[i].first + chan;
        }
        chan -= count;
    }
    return 0;
}

static uint32_t spmi_transaction(QcomSpmiPmicArbState *s, QcomSpmiChannel *c,
                                 uint16_t ppid, uint32_t cmd, bool observer)
{
    unsigned op = extract32(cmd, 27, 5);
    uint8_t reg = extract32(cmd, 4, 8);
    unsigned len = extract32(cmd, 0, 3) + 1;
    uint8_t *periph = &s->pmic[ppid << 8];
    bool write = false;

    if (!ppid) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: command on an unused channel\n", __func__);
        return STATUS_DONE | STATUS_FAILURE;
    }

    switch (op) {
    case OP_EXT_READ:
    case OP_EXT_READL:
    case OP_READ:
        break;
    case OP_EXT_WRITE:
    case OP_EXT_WRITEL:
    case OP_WRITE:
    case OP_ZERO_WRITE:
        write = true;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "%s: operation %u\n", __func__, op);
        return STATUS_DONE | STATUS_FAILURE;
    }
    if (write && observer) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: write on an observer channel\n", __func__);
        return STATUS_DONE | STATUS_DENIED;
    }

    if (!write) {
        memset(c->rdata, 0, sizeof(c->rdata));
    }
    for (unsigned i = 0; i < len; i++) {
        uint8_t addr = reg + i;
        unsigned shift = (i % 4) * 8;

        if (!write) {
            c->rdata[i / 4] |= (uint32_t)periph[addr] << shift;
        } else if (addr >= PERIPH_RO_REGS) {
            periph[addr] = op == OP_ZERO_WRITE ? 0 : c->wdata[i / 4] >> shift;
        }
    }
    trace_qcom_spmi_transaction(write ? "write" : "read", ppid >> 8,
                                (ppid & 0xff) << 8 | reg, len,
                                write ? c->wdata[0] : c->rdata[0],
                                write ? c->wdata[1] : c->rdata[1]);
    return STATUS_DONE;
}

/* Returns NULL for a channel that this arbiter does not have. */
static QcomSpmiChannel *find_channel(QcomSpmiChannel *bank, hwaddr addr)
{
    unsigned index = addr / EE_SIZE;

    return index < QCOM_SPMI_BANK_SIZE ? &bank[index] : NULL;
}

static uint64_t channel_read(QcomSpmiChannel *bank, hwaddr addr)
{
    const QcomSpmiChannel *c = find_channel(bank, addr);

    if (c) {
        switch (addr % EE_SIZE) {
        case CHAN_CMD:
            return 0;
        case CHAN_CONFIG:
            return c->config;
        case CHAN_STATUS:
            return c->status;
        case CHAN_WDATA0:
            return c->wdata[0];
        case CHAN_WDATA1:
            return c->wdata[1];
        case CHAN_RDATA0:
            return c->rdata[0];
        case CHAN_RDATA1:
            return c->rdata[1];
        }
    }
    qemu_log_mask(LOG_UNIMP, "%s: offset 0x%" HWADDR_PRIx "\n", __func__, addr);
    return 0;
}

static void channel_write(QcomSpmiPmicArbState *s, QcomSpmiChannel *bank,
                          hwaddr addr, uint32_t val)
{
    QcomSpmiChannel *c = find_channel(bank, addr);

    if (c) {
        switch (addr % EE_SIZE) {
        case CHAN_CMD:
            c->status = spmi_transaction(s, c,
                                         channel_ppid(addr / EE_SIZE /
                                                      QCOM_SPMI_EES),
                                         val, bank == s->obs);
            return;
        case CHAN_CONFIG:
            c->config = val;
            return;
        case CHAN_WDATA0:
            c->wdata[0] = val;
            return;
        case CHAN_WDATA1:
            c->wdata[1] = val;
            return;
        }
    }
    qemu_log_mask(LOG_UNIMP, "%s: offset 0x%" HWADDR_PRIx " value 0x%" PRIx32
                  "\n", __func__, addr, val);
}

static uint64_t chnls_read(void *opaque, hwaddr addr, unsigned size)
{
    return channel_read(QCOM_SPMI_PMIC_ARB(opaque)->rw, addr);
}

static void chnls_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    QcomSpmiPmicArbState *s = opaque;

    channel_write(s, s->rw, addr, val);
}

static uint64_t obsrvr_read(void *opaque, hwaddr addr, unsigned size)
{
    return channel_read(QCOM_SPMI_PMIC_ARB(opaque)->obs, addr);
}

static void obsrvr_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    QcomSpmiPmicArbState *s = opaque;

    channel_write(s, s->obs, addr, val);
}

static uint64_t core_read(void *opaque, hwaddr addr, unsigned size)
{
    if (addr == CORE_VERSION) {
        return CORE_VERSION_V2;
    }
    if (addr >= CORE_TABLE && addr < CORE_TABLE + QCOM_SPMI_CHANNELS * 4) {
        return channel_ppid((addr - CORE_TABLE) / 4) << 8;
    }
    qemu_log_mask(LOG_UNIMP, "%s: offset 0x%" HWADDR_PRIx "\n", __func__, addr);
    return 0;
}

static void core_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "%s: offset 0x%" HWADDR_PRIx " value 0x%" PRIx64
                  "\n", __func__, addr, val);
}

#define QCOM_SPMI_OPS(name)                     \
    static const MemoryRegionOps name##_ops = { \
        .read = name##_read,                    \
        .write = name##_write,                  \
        .endianness = DEVICE_LITTLE_ENDIAN,     \
        .valid.min_access_size = 4,             \
        .valid.max_access_size = 4,             \
    }

QCOM_SPMI_OPS(core);
QCOM_SPMI_OPS(chnls);
QCOM_SPMI_OPS(obsrvr);

static void qcom_spmi_reset_hold(Object *obj, ResetType type)
{
    QcomSpmiPmicArbState *s = QCOM_SPMI_PMIC_ARB(obj);

    memset(s->rw, 0, sizeof(s->rw));
    memset(s->obs, 0, sizeof(s->obs));
    /* An idle channel reads as done: guests check that before a command. */
    for (int i = 0; i < QCOM_SPMI_BANK_SIZE; i++) {
        s->rw[i].status = STATUS_DONE;
        s->obs[i].status = STATUS_DONE;
    }
    memset(s->pmic, 0, sizeof(s->pmic));
    s->pmic[PMIC_REV4] = 1;
    s->pmic[PMIC_TYPE] = PMIC_TYPE_QCOM;
    s->pmic[PMIC_SUBTYPE] = PMIC_SUBTYPE_PM8019;
}

static void qcom_spmi_init(Object *obj)
{
    QcomSpmiPmicArbState *s = QCOM_SPMI_PMIC_ARB(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->core, obj, &core_ops, s,
                          "qcom-spmi.core", CORE_SIZE);
    memory_region_init_io(&s->chnls, obj, &chnls_ops, s,
                          "qcom-spmi.chnls", CHNLS_SIZE);
    memory_region_init_io(&s->obsrvr, obj, &obsrvr_ops, s,
                          "qcom-spmi.obsrvr", CHNLS_SIZE);
    sysbus_init_mmio(sbd, &s->core);
    sysbus_init_mmio(sbd, &s->chnls);
    sysbus_init_mmio(sbd, &s->obsrvr);
}

static const VMStateDescription vmstate_qcom_spmi_channel = {
    .name = "qcom-spmi-pmic-arb/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(config, QcomSpmiChannel),
        VMSTATE_UINT32(status, QcomSpmiChannel),
        VMSTATE_UINT32_ARRAY(wdata, QcomSpmiChannel, 2),
        VMSTATE_UINT32_ARRAY(rdata, QcomSpmiChannel, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_qcom_spmi = {
    .name = TYPE_QCOM_SPMI_PMIC_ARB,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(rw, QcomSpmiPmicArbState, QCOM_SPMI_BANK_SIZE, 1,
                             vmstate_qcom_spmi_channel, QcomSpmiChannel),
        VMSTATE_STRUCT_ARRAY(obs, QcomSpmiPmicArbState, QCOM_SPMI_BANK_SIZE, 1,
                             vmstate_qcom_spmi_channel, QcomSpmiChannel),
        VMSTATE_BUFFER(pmic, QcomSpmiPmicArbState),
        VMSTATE_END_OF_LIST()
    }
};

static void qcom_spmi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Qualcomm SPMI PMIC arbiter with a PM8019";
    dc->vmsd = &vmstate_qcom_spmi;
    RESETTABLE_CLASS(oc)->phases.hold = qcom_spmi_reset_hold;
}

static const TypeInfo qcom_spmi_types[] = {
    {
        .name = TYPE_QCOM_SPMI_PMIC_ARB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomSpmiPmicArbState),
        .instance_init = qcom_spmi_init,
        .class_init = qcom_spmi_class_init,
    },
};

DEFINE_TYPES(qcom_spmi_types)
