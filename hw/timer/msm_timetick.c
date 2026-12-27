/*
 * Qualcomm free-running timetick counter (RPM-owned sleep timer)
 *
 * A counter with the GPT register layout (MATCH, COUNT, ENABLE, CLEAR)
 * that the RPM starts before the application processor boots, so it comes
 * out of reset enabled. Boot code and drivers read COUNT for delays. The
 * match interrupt belongs to the RPM and is not modeled.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/timer/msm_timetick.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"

#define R_MATCH     0x00
#define R_COUNT     0x04
#define R_ENABLE    0x08
#define R_CLEAR     0x0c

#define ENABLE_EN   BIT(0)

static uint32_t msm_timetick_count(MSMTimetickState *s, int64_t now)
{
    if (!(s->enable & ENABLE_EN)) {
        return s->count;
    }
    return s->count + muldiv64(now - s->load_ns, s->freq_hz,
                               NANOSECONDS_PER_SECOND);
}

static void msm_timetick_load(MSMTimetickState *s, uint32_t count)
{
    s->count = count;
    s->load_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static uint64_t msm_timetick_read(void *opaque, hwaddr addr, unsigned size)
{
    MSMTimetickState *s = opaque;

    switch (addr) {
    case R_MATCH:
        return s->match;
    case R_COUNT:
        return msm_timetick_count(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    case R_ENABLE:
        return s->enable;
    case R_CLEAR:
        return 0;
    }
    qemu_log_mask(LOG_UNIMP, "msm-timetick: read 0x%" HWADDR_PRIx "\n", addr);
    return 0;
}

static void msm_timetick_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size)
{
    MSMTimetickState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    switch (addr) {
    case R_MATCH:
        s->match = value;
        break;
    case R_ENABLE:
        msm_timetick_load(s, msm_timetick_count(s, now));
        s->enable = value & ENABLE_EN;
        break;
    case R_CLEAR:
        msm_timetick_load(s, 0);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "msm-timetick: write 0x%" HWADDR_PRIx
                      " = 0x%08" PRIx64 "\n", addr, value);
    }
}

static const MemoryRegionOps msm_timetick_ops = {
    .read = msm_timetick_read,
    .write = msm_timetick_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void msm_timetick_reset(DeviceState *dev)
{
    MSMTimetickState *s = MSM_TIMETICK(dev);

    s->match = 0;
    s->enable = ENABLE_EN;
    msm_timetick_load(s, 0);
}

static void msm_timetick_realize(DeviceState *dev, Error **errp)
{
    MSMTimetickState *s = MSM_TIMETICK(dev);

    if (!s->freq_hz) {
        error_setg(errp, "msm-timetick: freq-hz must be set");
        return;
    }
    memory_region_init_io(&s->iomem, OBJECT(s), &msm_timetick_ops, s,
                          TYPE_MSM_TIMETICK, 0x20);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
}

static const VMStateDescription vmstate_msm_timetick = {
    .name = TYPE_MSM_TIMETICK,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(match, MSMTimetickState),
        VMSTATE_UINT32(enable, MSMTimetickState),
        VMSTATE_UINT32(count, MSMTimetickState),
        VMSTATE_INT64(load_ns, MSMTimetickState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property msm_timetick_properties[] = {
    DEFINE_PROP_UINT32("freq-hz", MSMTimetickState, freq_hz, 0),
};

static void msm_timetick_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = msm_timetick_realize;
    dc->vmsd = &vmstate_msm_timetick;
    device_class_set_legacy_reset(dc, msm_timetick_reset);
    device_class_set_props(dc, msm_timetick_properties);
}

static const TypeInfo msm_timetick_info = {
    .name = TYPE_MSM_TIMETICK,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MSMTimetickState),
    .class_init = msm_timetick_class_init,
};

static void msm_timetick_register_types(void)
{
    type_register_static(&msm_timetick_info);
}

type_init(msm_timetick_register_types)
