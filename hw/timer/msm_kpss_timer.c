/*
 * Qualcomm Krait processor subsystem (KPSS) timer
 *
 * Each CPU has two general purpose timers (GPT0/1, 32768 Hz sleep clock), a
 * debug timer (DGT, 27 MHz divided by DGT_CLK_CTL) and a watchdog. MMIO
 * region 0 is the window that addresses the accessing CPU's own bank;
 * regions 1..num-cpu address one CPU's bank each. Counter blocks:
 *
 *   +0x04 GPT0, +0x14 GPT1, +0x24 DGT: MATCH, COUNT, ENABLE, CLEAR
 *   +0x34 DGT_CLK_CTL, +0x38..+0x57 watchdog, +0x88 STS (bit 8: GPT0 on)
 *
 * The watchdog only stores its registers; it never barks or bites.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/timer/msm_kpss_timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/cpu.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define ENABLE_EN               BIT(0)
#define ENABLE_CLR_ON_MATCH     BIT(1)

#define GPT_FREQ_HZ             32768
#define DGT_SOURCE_HZ           27000000

#define R_COUNTER_BASE          0x04
#define R_COUNTER_STRIDE        0x10
#define R_DGT_CLK_CTL           0x34
#define R_WDT_BASE              0x38
#define R_STS                   0x88

#define STS_GPT0_EN             BIT(8)

static uint32_t kpss_counter_value(MSMKpssCounter *c, int64_t now)
{
    if (!(c->enable & ENABLE_EN)) {
        return c->count;
    }
    return c->count + muldiv64(now - c->load_ns, c->freq_hz,
                               NANOSECONDS_PER_SECOND);
}

static void kpss_counter_sync(MSMKpssCounter *c, int64_t now)
{
    c->count = kpss_counter_value(c, now);
    c->load_ns = now;
}

static void kpss_counter_rearm(MSMKpssCounter *c)
{
    uint64_t ticks;

    if (!(c->enable & ENABLE_EN)) {
        timer_del(c->timer);
        return;
    }
    ticks = (uint32_t)(c->match - c->count);
    if (!ticks) {
        ticks = 1ULL << 32;
    }
    timer_mod(c->timer, c->load_ns +
              muldiv64(ticks, NANOSECONDS_PER_SECOND, c->freq_hz));
}

static void kpss_counter_expired(void *opaque)
{
    MSMKpssCounter *c = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    kpss_counter_sync(c, now);
    if (c->enable & ENABLE_CLR_ON_MATCH) {
        /*
         * Hardware clears COUNT at the match, so COUNT never passes MATCH.
         * This callback can run late (host load), possibly by more than a
         * period; keep only the time since the last match, or COUNT stays
         * past MATCH and the next match is a 32-bit wrap away (36 hours for
         * a GPT). Missed periods are dropped, as one late interrupt.
         */
        c->count = c->match ? (c->count - c->match) % c->match : 0;
    }
    qemu_irq_pulse(c->irq);
    kpss_counter_rearm(c);
}

static MSMKpssCpu *kpss_bank(MSMKpssTimerState *s, int cpu)
{
    return &s->cpu[cpu < s->num_cpu ? cpu : 0];
}

static uint64_t kpss_read(MSMKpssTimerState *s, int cpu, hwaddr addr)
{
    MSMKpssCpu *b = kpss_bank(s, cpu);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (addr >= R_COUNTER_BASE && addr < R_DGT_CLK_CTL) {
        MSMKpssCounter *c =
            &b->counter[(addr - R_COUNTER_BASE) / R_COUNTER_STRIDE];

        switch ((addr - R_COUNTER_BASE) % R_COUNTER_STRIDE) {
        case 0x0:
            return c->match;
        case 0x4:
            return kpss_counter_value(c, now);
        case 0x8:
            return c->enable;
        default:
            return 0;
        }
    }
    if (addr == R_DGT_CLK_CTL) {
        return b->dgt_clk_ctl;
    }
    if (addr >= R_WDT_BASE && addr < R_WDT_BASE + sizeof(b->wdt)) {
        return b->wdt[(addr - R_WDT_BASE) / 4];
    }
    if (addr == R_STS) {
        /*
         * Writes take effect at once, so no clear (bit 10) or match (bit 11)
         * update is pending. Bit 8 follows GPT0's enable: the QNX timer
         * callout waits for it after enabling and disabling GPT0. Status
         * bits for GPT1 and the DGT are UNVERIFIED and read as 0.
         */
        return (b->counter[0].enable & ENABLE_EN) ? STS_GPT0_EN : 0;
    }
    qemu_log_mask(LOG_UNIMP, "msm-kpss-timer: read of 0x%" HWADDR_PRIx "\n",
                  addr);
    return 0;
}

static void kpss_write(MSMKpssTimerState *s, int cpu, hwaddr addr,
                       uint32_t value)
{
    MSMKpssCpu *b = kpss_bank(s, cpu);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (addr >= R_COUNTER_BASE && addr < R_DGT_CLK_CTL) {
        MSMKpssCounter *c =
            &b->counter[(addr - R_COUNTER_BASE) / R_COUNTER_STRIDE];

        kpss_counter_sync(c, now);
        switch ((addr - R_COUNTER_BASE) % R_COUNTER_STRIDE) {
        case 0x0:
            c->match = value;
            break;
        case 0x4:
            /* COUNT_VAL is read-only. */
            break;
        case 0x8:
            c->enable = value & (ENABLE_EN | ENABLE_CLR_ON_MATCH);
            break;
        case 0xc:
            c->count = 0;
            break;
        }
        kpss_counter_rearm(c);
        return;
    }
    if (addr == R_DGT_CLK_CTL) {
        MSMKpssCounter *c = &b->counter[MSM_KPSS_DGT];

        kpss_counter_sync(c, now);
        b->dgt_clk_ctl = value & 3;
        c->freq_hz = DGT_SOURCE_HZ / (b->dgt_clk_ctl + 1);
        kpss_counter_rearm(c);
        return;
    }
    if (addr >= R_WDT_BASE && addr < R_WDT_BASE + sizeof(b->wdt)) {
        b->wdt[(addr - R_WDT_BASE) / 4] = value;
        return;
    }
    qemu_log_mask(LOG_UNIMP, "msm-kpss-timer: write 0x%x to 0x%" HWADDR_PRIx
                  "\n", value, addr);
}

static int kpss_current_cpu(void)
{
    return current_cpu ? current_cpu->cpu_index : 0;
}

static uint64_t kpss_banked_read(void *opaque, hwaddr addr, unsigned size)
{
    return kpss_read(opaque, kpss_current_cpu(), addr);
}

static void kpss_banked_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    kpss_write(opaque, kpss_current_cpu(), addr, value);
}

static const MemoryRegionOps kpss_banked_ops = {
    .read = kpss_banked_read,
    .write = kpss_banked_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* Per-CPU windows: the bank index is the region's position in s->percpu. */
static uint64_t kpss_percpu_read(void *opaque, hwaddr addr, unsigned size)
{
    MemoryRegion *mr = opaque;
    MSMKpssTimerState *s = MSM_KPSS_TIMER(mr->owner);

    return kpss_read(s, mr - s->percpu, addr);
}

static void kpss_percpu_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    MemoryRegion *mr = opaque;
    MSMKpssTimerState *s = MSM_KPSS_TIMER(mr->owner);

    kpss_write(s, mr - s->percpu, addr, value);
}

static const MemoryRegionOps kpss_percpu_ops = {
    .read = kpss_percpu_read,
    .write = kpss_percpu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void msm_kpss_timer_reset(DeviceState *dev)
{
    MSMKpssTimerState *s = MSM_KPSS_TIMER(dev);

    for (int i = 0; i < s->num_cpu; i++) {
        MSMKpssCpu *b = &s->cpu[i];

        b->dgt_clk_ctl = 0;
        memset(b->wdt, 0, sizeof(b->wdt));
        for (int j = 0; j < MSM_KPSS_NUM_COUNTERS; j++) {
            MSMKpssCounter *c = &b->counter[j];

            timer_del(c->timer);
            c->match = c->enable = c->count = 0;
            c->load_ns = 0;
            c->freq_hz = j == MSM_KPSS_DGT ? DGT_SOURCE_HZ : GPT_FREQ_HZ;
        }
    }
}

static void msm_kpss_timer_realize(DeviceState *dev, Error **errp)
{
    MSMKpssTimerState *s = MSM_KPSS_TIMER(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!s->num_cpu || s->num_cpu > MSM_KPSS_TIMER_MAX_CPUS) {
        error_setg(errp, "num-cpu must be between 1 and %d",
                   MSM_KPSS_TIMER_MAX_CPUS);
        return;
    }

    memory_region_init_io(&s->banked, OBJECT(dev), &kpss_banked_ops, s,
                          "msm-kpss-timer", 0x100);
    sysbus_init_mmio(sbd, &s->banked);
    for (int i = 0; i < s->num_cpu; i++) {
        memory_region_init_io(&s->percpu[i], OBJECT(dev), &kpss_percpu_ops,
                              &s->percpu[i], "msm-kpss-timer-cpu", 0x100);
        sysbus_init_mmio(sbd, &s->percpu[i]);
    }
    for (int i = 0; i < s->num_cpu; i++) {
        for (int j = 0; j < MSM_KPSS_NUM_COUNTERS; j++) {
            MSMKpssCounter *c = &s->cpu[i].counter[j];

            c->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, kpss_counter_expired,
                                    c);
            sysbus_init_irq(sbd, &c->irq);
        }
    }
}

static const Property msm_kpss_timer_properties[] = {
    DEFINE_PROP_UINT32("num-cpu", MSMKpssTimerState, num_cpu, 1),
};

static void msm_kpss_timer_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = msm_kpss_timer_realize;
    device_class_set_legacy_reset(dc, msm_kpss_timer_reset);
    device_class_set_props(dc, msm_kpss_timer_properties);
}

static const TypeInfo msm_kpss_timer_info = {
    .name = TYPE_MSM_KPSS_TIMER,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MSMKpssTimerState),
    .class_init = msm_kpss_timer_class_init,
};

static void msm_kpss_timer_register_types(void)
{
    type_register_static(&msm_kpss_timer_info);
}

type_init(msm_kpss_timer_register_types)
