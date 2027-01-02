/*
 * Qualcomm SPMI PMIC arbiter, version 2, with a PM8019 behind it.
 *
 * Every PMIC peripheral has 256 registers and its own arbiter channel.  The
 * channel table in the core registers says which one.  A write to the command
 * register of a channel runs a transaction of up to 8 bytes, which completes
 * at once here.  The PMIC has an identity and stores what is written to it;
 * its regulators and clocks do nothing.  Its two voltage converters measure
 * fixed voltages and raise an interrupt after each conversion.  Its real-time
 * clock counts seconds from the start of the machine, and has one alarm.
 *
 * A peripheral has up to 8 interrupts.  The arbiter collects them for each
 * channel, and tells the execution environment that owns the channel.  Here
 * one environment, which the board selects, owns all of them.
 *
 * The register layouts are those of the "qcom,spmi-pmic-arb",
 * "qcom,spmi-vadc" and "qcom,pm8941-rtc" drivers of Linux.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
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

/* Interrupts: a page for each channel, then the summary of each environment */
#define INTR_SIZE           0x200000
#define INTR_ENABLE         0x0
#define INTR_ENABLE_BIT     BIT(0)
#define INTR_STATUS         0x4
#define INTR_CLEAR          0x8
#define INTR_SUMMARY        0x100000

#define CNFG_SIZE           0x2100
#define CNFG_OWNER          0x700
/*
 * A binary tree that finds the channel of a peripheral.  Each word tests one
 * bit of the peripheral's number, and has a result for each value of the bit:
 * a channel, or with the flag set the next word.
 */
#define CNFG_TREE           0xb00
#define TREE_BIT_SHIFT      18
#define TREE_0_NEXT         BIT(17)
#define TREE_0_SHIFT        9
#define TREE_1_NEXT         BIT(8)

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
#define PERIPH_TYPE         0x04
#define PERIPH_SUBTYPE      0x05
#define PERIPH_RO_REGS      6

/* The interrupt registers of a peripheral, one bit for each interrupt */
#define PERIPH_INT_RT_STS   0x10
#define PERIPH_INT_CLR      0x14
#define PERIPH_INT_EN_SET   0x15
#define PERIPH_INT_EN_CLR   0x16
#define PERIPH_INT_LATCHED  0x18
#define PERIPH_INT_PENDING  0x19

#define PMIC_TYPE           0x104
#define PMIC_TYPE_QCOM      0x51
#define PMIC_SUBTYPE        0x105
#define PMIC_SUBTYPE_PM8019 0x03
#define PMIC_REV4           0x103

#define PPID(slave, periph) ((slave) << 8 | (periph))
#define PPID_VADC_FIRST     PPID(0, 0x31)
#define PPID_VADC_LAST      PPID(0, 0x32)
#define PPID_RTC            PPID(0, 0x60)
#define PPID_RTC_ALARM      PPID(0, 0x61)

/* Voltage converters */
#define VADC_TYPE           8
#define VADC_SUBTYPE        1
#define VADC_STATUS1        0x08
#define VADC_STATUS1_EOC    BIT(0)
#define VADC_STATUS2        0x09
#define VADC_MODE_CTL       0x40
#define VADC_MODE_MASK      0x18
#define VADC_EN_CTL1        0x46
#define VADC_EN             BIT(7)
#define VADC_CH_SEL         0x48
#define VADC_CONV_REQ       0x52
#define VADC_CONV_REQ_SET   BIT(7)
#define VADC_DATA0          0x60
#define VADC_DATA1          0x61
#define VADC_INT_EOC        BIT(0)

/*
 * Real-time clock: one peripheral for the counter and one for the alarm.  The
 * type is an assumption; guests check only the subtypes.
 */
#define RTC_TYPE            0x07
#define RTC_SUBTYPE         0x01
#define RTC_ALARM_SUBTYPE   0x03
#define RTC_WDATA0          0x40
#define RTC_CTL             0x46
#define RTC_CTL_EN          BIT(7)
#define RTC_RDATA0          0x48
#define RTC_ALARM0          0x40
#define RTC_ALARM_CTL       0x46
#define RTC_ALARM_EN        BIT(7)
#define RTC_ALARM_CTL2      0x48
#define RTC_ALARM_CLEAR     BIT(0)
#define RTC_INT_ALARM       BIT(1)

/* Results for 0 V and for the supply of the converter */
#define VADC_CODE_MIN       0x6000
#define VADC_CODE_MAX       0xa800
#define VADC_SUPPLY_MV      1800

/* The peripherals of the PM8019, one channel each */
static const struct {
    uint16_t first;
    uint16_t last;
} pm8019_periphs[] = {
    { PPID(0, 0x01), PPID(0, 0x01) },   /* identity */
    { PPID(0, 0x08), PPID(0, 0x08) },   /* power on */
    { PPID_VADC_FIRST, PPID_VADC_LAST },/* voltage ADC, and that of the modem */
    { PPID(0, 0x34), PPID(0, 0x34) },   /* ADC thermal monitor */
    { PPID(0, 0x5b), PPID(0, 0x5d) },   /* clock dividers */
    { PPID_RTC, PPID_RTC_ALARM },       /* real-time clock */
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

static unsigned ppid_channel(uint16_t ppid)
{
    unsigned chan = 0;

    while (channel_ppid(chan) != ppid) {
        chan++;
        assert(chan < QCOM_SPMI_CHANNELS);
    }
    return chan;
}

/*
 * Fill the tree for the channels from first to last, whose peripherals are in
 * ascending order.  Returns the index of its first word.
 */
static unsigned build_tree(QcomSpmiPmicArbState *s, unsigned *count,
                           unsigned first, unsigned last)
{
    unsigned index = (*count)++;
    unsigned bit = 31 - clz32(channel_ppid(first) ^ channel_ppid(last));
    unsigned split = first;
    uint32_t val = bit << TREE_BIT_SHIFT;

    while (!(channel_ppid(split) & BIT(bit))) {
        split++;
    }
    if (split - first == 1) {
        val |= first << TREE_0_SHIFT;
    } else {
        val |= TREE_0_NEXT |
               build_tree(s, count, first, split - 1) << TREE_0_SHIFT;
    }
    if (split == last) {
        val |= last;
    } else {
        val |= TREE_1_NEXT | build_tree(s, count, split, last);
    }
    s->tree[index] = val;
    return index;
}

static bool channel_irq(const QcomSpmiPmicArbState *s, unsigned chan)
{
    return s->intr_status[chan] && (s->intr_enable[chan] & INTR_ENABLE_BIT);
}

static void update_irq(QcomSpmiPmicArbState *s)
{
    bool level = false;

    for (unsigned i = 0; i < QCOM_SPMI_CHANNELS; i++) {
        level |= channel_irq(s, i);
    }
    qemu_set_irq(s->irq, level);
}

static void periph_raise_irq(QcomSpmiPmicArbState *s, uint16_t ppid,
                             uint8_t mask)
{
    uint8_t *periph = &s->pmic[ppid << 8];

    mask &= periph[PERIPH_INT_EN_SET];
    periph[PERIPH_INT_LATCHED] |= mask;
    s->intr_status[ppid_channel(ppid)] |= mask;
    update_irq(s);
}

/*
 * The voltage at an input.  The references are those of the PMIC.  The others
 * are assumptions: a battery of 3.7 V, 25 degrees Celsius in the PMIC, and the
 * same for thermistors, which then halve the supply.
 */
static unsigned vadc_input_mv(uint8_t chan)
{
    switch (chan) {
    case 0x06:              /* battery, divided by 3 */
    case 0x07:              /* main supply, divided by 3 */
        return 3700 / 3;
    case 0x08:              /* PMIC temperature, 2 mV per kelvin */
        return 298 * 2;
    case 0x09:
        return 625;
    case 0x0a:
        return 1250;
    case 0x0e:              /* ground */
        return 0;
    case 0x0f:
        return VADC_SUPPLY_MV;
    default:
        return VADC_SUPPLY_MV / 2;
    }
}

static void vadc_convert(QcomSpmiPmicArbState *s, uint16_t ppid)
{
    uint8_t *periph = &s->pmic[ppid << 8];
    uint16_t code;

    if (!(periph[VADC_EN_CTL1] & VADC_EN)) {
        return;
    }
    code = VADC_CODE_MIN + vadc_input_mv(periph[VADC_CH_SEL]) *
           (VADC_CODE_MAX - VADC_CODE_MIN) / VADC_SUPPLY_MV;
    periph[VADC_DATA0] = code;
    periph[VADC_DATA1] = code >> 8;
    periph[VADC_STATUS1] = (periph[VADC_MODE_CTL] & VADC_MODE_MASK) |
                           VADC_STATUS1_EOC;
    periph[PERIPH_INT_RT_STS] |= VADC_INT_EOC;
    periph_raise_irq(s, ppid, VADC_INT_EOC);
}

static uint32_t rtc_count(const QcomSpmiPmicArbState *s)
{
    if (!(s->pmic[PPID_RTC << 8 | RTC_CTL] & RTC_CTL_EN)) {
        return s->rtc_stopped;
    }
    return (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->rtc_start_ns) /
           NANOSECONDS_PER_SECOND;
}

static void rtc_set_count(QcomSpmiPmicArbState *s, uint32_t count)
{
    s->rtc_stopped = count;
    s->rtc_start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                      count * (int64_t)NANOSECONDS_PER_SECOND;
}

/* The alarm goes off when the counter gets to its value, not after that. */
static void rtc_update_alarm(QcomSpmiPmicArbState *s)
{
    const uint8_t *alarm = &s->pmic[PPID_RTC_ALARM << 8];
    uint32_t count = ldl_le_p(&alarm[RTC_ALARM0]);

    if ((s->pmic[PPID_RTC << 8 | RTC_CTL] & RTC_CTL_EN) &&
        (alarm[RTC_ALARM_CTL] & RTC_ALARM_EN) && count >= rtc_count(s)) {
        timer_mod(&s->rtc_timer, s->rtc_start_ns +
                  count * (int64_t)NANOSECONDS_PER_SECOND);
    } else {
        timer_del(&s->rtc_timer);
    }
}

static void rtc_alarm(void *opaque)
{
    QcomSpmiPmicArbState *s = opaque;

    s->pmic[PPID_RTC_ALARM << 8 | PERIPH_INT_RT_STS] |= RTC_INT_ALARM;
    periph_raise_irq(s, PPID_RTC_ALARM, RTC_INT_ALARM);
}

/* Returns whether the register has an effect here. */
static bool rtc_write(QcomSpmiPmicArbState *s, uint16_t ppid, uint8_t addr,
                      uint8_t val)
{
    uint8_t *periph = &s->pmic[ppid << 8];
    uint32_t count = rtc_count(s);

    if (ppid == PPID_RTC) {
        switch (addr) {
        case RTC_WDATA0 ... RTC_WDATA0 + 3:
            periph[addr] = val;
            count = deposit32(count, (addr - RTC_WDATA0) * 8, 8, val);
            rtc_set_count(s, count);
            break;
        case RTC_CTL:
            if ((periph[addr] ^ val) & RTC_CTL_EN) {
                rtc_set_count(s, count);
            }
            periph[addr] = val;
            break;
        case RTC_RDATA0 ... RTC_RDATA0 + 3:
            return true;
        default:
            return false;
        }
    } else {
        switch (addr) {
        case RTC_ALARM0 ... RTC_ALARM0 + 3:
        case RTC_ALARM_CTL:
            periph[addr] = val;
            break;
        case RTC_ALARM_CTL2:
            if (val & RTC_ALARM_CLEAR) {
                periph[PERIPH_INT_RT_STS] &= ~RTC_INT_ALARM;
            }
            return true;
        default:
            return false;
        }
    }
    rtc_update_alarm(s);
    return true;
}

static void periph_write(QcomSpmiPmicArbState *s, uint16_t ppid, uint8_t addr,
                         uint8_t val)
{
    uint8_t *periph = &s->pmic[ppid << 8];
    bool is_vadc = ppid >= PPID_VADC_FIRST && ppid <= PPID_VADC_LAST;

    if (addr < PERIPH_RO_REGS) {
        return;
    }
    switch (addr) {
    case PERIPH_INT_RT_STS:
    case PERIPH_INT_LATCHED:
    case PERIPH_INT_PENDING:
        return;
    case PERIPH_INT_CLR:
        periph[PERIPH_INT_LATCHED] &= ~val;
        return;
    case PERIPH_INT_EN_SET:
    case PERIPH_INT_EN_CLR:
        if (addr == PERIPH_INT_EN_SET) {
            val |= periph[PERIPH_INT_EN_SET];
        } else {
            val = periph[PERIPH_INT_EN_SET] & ~val;
        }
        /* Both read as the enabled interrupts. */
        periph[PERIPH_INT_EN_SET] = val;
        periph[PERIPH_INT_EN_CLR] = val;
        return;
    }
    if (is_vadc) {
        switch (addr) {
        case VADC_STATUS1:
        case VADC_STATUS2:
        case VADC_DATA0:
        case VADC_DATA1:
            return;
        case VADC_CONV_REQ:
            if (val & VADC_CONV_REQ_SET) {
                vadc_convert(s, ppid);
            }
            return;
        }
    }
    if ((ppid == PPID_RTC || ppid == PPID_RTC_ALARM) &&
        rtc_write(s, ppid, addr, val)) {
        return;
    }
    periph[addr] = val;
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
        if (ppid == PPID_RTC) {
            stl_le_p(&periph[RTC_RDATA0], rtc_count(s));
        }
    }
    for (unsigned i = 0; i < len; i++) {
        uint8_t addr = reg + i;
        unsigned shift = (i % 4) * 8;

        if (!write) {
            c->rdata[i / 4] |= (uint32_t)periph[addr] << shift;
        } else {
            periph_write(s, ppid, addr,
                         op == OP_ZERO_WRITE ? 0 : c->wdata[i / 4] >> shift);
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

static uint64_t intr_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomSpmiPmicArbState *s = opaque;
    unsigned index = addr / 0x1000;
    unsigned reg = addr % 0x1000;

    if (addr < INTR_SUMMARY && index < QCOM_SPMI_CHANNELS) {
        switch (reg) {
        case INTR_ENABLE:
            return s->intr_enable[index];
        case INTR_STATUS:
            return s->intr_status[index];
        case INTR_CLEAR:
            return 0;
        }
    } else if (addr >= INTR_SUMMARY && reg < QCOM_SPMI_CHANNELS / 8) {
        uint32_t val = 0;

        if ((addr - INTR_SUMMARY) / 0x1000 == s->owner) {
            for (unsigned i = 0; i < 32; i++) {
                val |= (uint32_t)channel_irq(s, reg * 8 + i) << i;
            }
        }
        return val;
    }
    qemu_log_mask(LOG_UNIMP, "%s: offset 0x%" HWADDR_PRIx "\n", __func__, addr);
    return 0;
}

static void intr_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    QcomSpmiPmicArbState *s = opaque;
    unsigned index = addr / 0x1000;

    if (index < QCOM_SPMI_CHANNELS) {
        switch (addr % 0x1000) {
        case INTR_ENABLE:
            s->intr_enable[index] = val;
            update_irq(s);
            return;
        case INTR_CLEAR:
            s->intr_status[index] &= ~val;
            update_irq(s);
            return;
        }
    }
    qemu_log_mask(LOG_UNIMP, "%s: offset 0x%" HWADDR_PRIx " value 0x%" PRIx64
                  "\n", __func__, addr, val);
}

static uint64_t cnfg_read(void *opaque, hwaddr addr, unsigned size)
{
    if (addr >= CNFG_OWNER && addr < CNFG_OWNER + QCOM_SPMI_CHANNELS * 4) {
        return QCOM_SPMI_PMIC_ARB(opaque)->owner;
    }
    if (addr >= CNFG_TREE && addr < CNFG_TREE + QCOM_SPMI_CHANNELS * 4) {
        return QCOM_SPMI_PMIC_ARB(opaque)->tree[(addr - CNFG_TREE) / 4];
    }
    qemu_log_mask(LOG_UNIMP, "%s: offset 0x%" HWADDR_PRIx "\n", __func__, addr);
    return 0;
}

static void cnfg_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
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
QCOM_SPMI_OPS(intr);
QCOM_SPMI_OPS(cnfg);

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
    /* The real-time clock goes on, but without an alarm. */
    if (!(s->pmic[PPID_RTC << 8 | RTC_CTL] & RTC_CTL_EN)) {
        rtc_set_count(s, s->rtc_stopped);
    }
    memset(s->pmic, 0, sizeof(s->pmic));
    s->pmic[PPID_RTC << 8 | PERIPH_TYPE] = RTC_TYPE;
    s->pmic[PPID_RTC << 8 | PERIPH_SUBTYPE] = RTC_SUBTYPE;
    s->pmic[PPID_RTC << 8 | RTC_CTL] = RTC_CTL_EN;
    s->pmic[PPID_RTC_ALARM << 8 | PERIPH_TYPE] = RTC_TYPE;
    s->pmic[PPID_RTC_ALARM << 8 | PERIPH_SUBTYPE] = RTC_ALARM_SUBTYPE;
    rtc_update_alarm(s);
    s->pmic[PMIC_REV4] = 1;
    s->pmic[PMIC_TYPE] = PMIC_TYPE_QCOM;
    s->pmic[PMIC_SUBTYPE] = PMIC_SUBTYPE_PM8019;
    for (unsigned i = PPID_VADC_FIRST; i <= PPID_VADC_LAST; i++) {
        s->pmic[i << 8 | PERIPH_TYPE] = VADC_TYPE;
        s->pmic[i << 8 | PERIPH_SUBTYPE] = VADC_SUBTYPE;
    }
    memset(s->intr_enable, 0, sizeof(s->intr_enable));
    memset(s->intr_status, 0, sizeof(s->intr_status));
}

static void qcom_spmi_reset_exit(Object *obj, ResetType type)
{
    update_irq(QCOM_SPMI_PMIC_ARB(obj));
}

static void qcom_spmi_init(Object *obj)
{
    QcomSpmiPmicArbState *s = QCOM_SPMI_PMIC_ARB(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    unsigned channels = 0, words = 0;

    while (channel_ppid(channels)) {
        channels++;
    }
    build_tree(s, &words, 0, channels - 1);
    timer_init_ns(&s->rtc_timer, QEMU_CLOCK_VIRTUAL, rtc_alarm, s);

    memory_region_init_io(&s->core, obj, &core_ops, s,
                          "qcom-spmi.core", CORE_SIZE);
    memory_region_init_io(&s->chnls, obj, &chnls_ops, s,
                          "qcom-spmi.chnls", CHNLS_SIZE);
    memory_region_init_io(&s->obsrvr, obj, &obsrvr_ops, s,
                          "qcom-spmi.obsrvr", CHNLS_SIZE);
    memory_region_init_io(&s->intr, obj, &intr_ops, s,
                          "qcom-spmi.intr", INTR_SIZE);
    memory_region_init_io(&s->cnfg, obj, &cnfg_ops, s,
                          "qcom-spmi.cnfg", CNFG_SIZE);
    sysbus_init_mmio(sbd, &s->core);
    sysbus_init_mmio(sbd, &s->chnls);
    sysbus_init_mmio(sbd, &s->obsrvr);
    sysbus_init_mmio(sbd, &s->intr);
    sysbus_init_mmio(sbd, &s->cnfg);
    sysbus_init_irq(sbd, &s->irq);
}

static void qcom_spmi_finalize(Object *obj)
{
    timer_del(&QCOM_SPMI_PMIC_ARB(obj)->rtc_timer);
}

static const Property qcom_spmi_properties[] = {
    /* The execution environment that gets the interrupts */
    DEFINE_PROP_UINT8("owner", QcomSpmiPmicArbState, owner, 0),
};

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
        VMSTATE_UINT32_ARRAY(intr_enable, QcomSpmiPmicArbState,
                             QCOM_SPMI_CHANNELS),
        VMSTATE_UINT8_ARRAY(intr_status, QcomSpmiPmicArbState,
                            QCOM_SPMI_CHANNELS),
        VMSTATE_INT64(rtc_start_ns, QcomSpmiPmicArbState),
        VMSTATE_UINT32(rtc_stopped, QcomSpmiPmicArbState),
        VMSTATE_TIMER(rtc_timer, QcomSpmiPmicArbState),
        VMSTATE_END_OF_LIST()
    }
};

static void qcom_spmi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Qualcomm SPMI PMIC arbiter with a PM8019";
    dc->vmsd = &vmstate_qcom_spmi;
    device_class_set_props(dc, qcom_spmi_properties);
    RESETTABLE_CLASS(oc)->phases.hold = qcom_spmi_reset_hold;
    RESETTABLE_CLASS(oc)->phases.exit = qcom_spmi_reset_exit;
}

static const TypeInfo qcom_spmi_types[] = {
    {
        .name = TYPE_QCOM_SPMI_PMIC_ARB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomSpmiPmicArbState),
        .instance_init = qcom_spmi_init,
        .instance_finalize = qcom_spmi_finalize,
        .class_init = qcom_spmi_class_init,
    },
};

DEFINE_TYPES(qcom_spmi_types)
