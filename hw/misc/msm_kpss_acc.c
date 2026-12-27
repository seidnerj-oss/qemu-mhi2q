/*
 * Qualcomm Krait processor subsystem ACC (per-CPU power control)
 *
 * Software brings a Krait core up by stepping APCS_CPU_PWR_CTL through
 * clamp, reset and power-up states. The core leaves reset once
 * CORE_PWRD_UP is set with the clamps and resets released; this device
 * then raises its "release" output, which the SoC routes to whatever
 * starts the CPU (TrustZone on hardware). Other registers read back what
 * was written.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/misc/msm_kpss_acc.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/module.h"

#define R_APCS_CPU_PWR_CTL  (0x04 / 4)

#define PWR_CTL_CLAMP       BIT(0)
#define PWR_CTL_CORE_RST    BIT(4)
#define PWR_CTL_COREPOR_RST BIT(5)
#define PWR_CTL_CORE_PWRD_UP BIT(7)

static bool msm_kpss_acc_running(uint32_t pwr_ctl)
{
    return (pwr_ctl & (PWR_CTL_CORE_PWRD_UP | PWR_CTL_CLAMP |
                       PWR_CTL_CORE_RST | PWR_CTL_COREPOR_RST)) ==
           PWR_CTL_CORE_PWRD_UP;
}

static uint64_t msm_kpss_acc_read(void *opaque, hwaddr addr, unsigned size)
{
    MSMKpssAccState *s = opaque;

    return s->regs[addr / 4];
}

static void msm_kpss_acc_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size)
{
    MSMKpssAccState *s = opaque;

    s->regs[addr / 4] = value;
    if (addr / 4 == R_APCS_CPU_PWR_CTL) {
        qemu_set_irq(s->release, msm_kpss_acc_running(value));
    }
}

static const MemoryRegionOps msm_kpss_acc_ops = {
    .read = msm_kpss_acc_read,
    .write = msm_kpss_acc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void msm_kpss_acc_reset(DeviceState *dev)
{
    MSMKpssAccState *s = MSM_KPSS_ACC(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static void msm_kpss_acc_init(Object *obj)
{
    MSMKpssAccState *s = MSM_KPSS_ACC(obj);

    memory_region_init_io(&s->iomem, obj, &msm_kpss_acc_ops, s,
                          TYPE_MSM_KPSS_ACC, sizeof(s->regs));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_out_named(DEVICE(obj), &s->release, "release", 1);
}

static const VMStateDescription vmstate_msm_kpss_acc = {
    .name = TYPE_MSM_KPSS_ACC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, MSMKpssAccState, MSM_KPSS_ACC_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static void msm_kpss_acc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_msm_kpss_acc;
    device_class_set_legacy_reset(dc, msm_kpss_acc_reset);
}

static const TypeInfo msm_kpss_acc_info = {
    .name = TYPE_MSM_KPSS_ACC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MSMKpssAccState),
    .instance_init = msm_kpss_acc_init,
    .class_init = msm_kpss_acc_class_init,
};

static void msm_kpss_acc_register_types(void)
{
    type_register_static(&msm_kpss_acc_info);
}

type_init(msm_kpss_acc_register_types)
