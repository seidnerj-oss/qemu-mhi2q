/*
 * Qualcomm SSBI controller in PMIC arbiter mode
 *
 * Software writes a command word to CMD: bit 24 selects a read, bits 23:8
 * hold the PMIC register address and bits 7:0 the data to write. It then
 * polls RD_STATUS until TRANS_DONE is set; for reads, bits 7:0 hold the
 * value. Transactions complete at once.
 *
 * The PMIC behind the bus is a plain byte register file that returns what
 * was last written, which is enough for boot firmware that configures
 * regulators and reads back its own settings. A real PMIC model (PM8921,
 * PM8821) would replace it.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/misc/msm_ssbi_pmic.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define R_CMD                   0x00
#define R_RD_STATUS             0x04

#define CMD_RDWRN               BIT(24)
#define CMD_ADDR(v)             (((v) >> 8) & 0xffff)
#define RD_STATUS_TRANS_DONE    BIT(27)

static uint64_t msm_ssbi_pmic_read(void *opaque, hwaddr addr, unsigned size)
{
    MSMSsbiPmicState *s = opaque;

    switch (addr) {
    case R_CMD:
        return s->cmd;
    case R_RD_STATUS:
        return s->rd_status;
    default:
        qemu_log_mask(LOG_UNIMP, "msm-ssbi-pmic: read of 0x%" HWADDR_PRIx
                      "\n", addr);
        return 0;
    }
}

static void msm_ssbi_pmic_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size)
{
    MSMSsbiPmicState *s = opaque;

    switch (addr) {
    case R_CMD:
        s->cmd = value;
        if (value & CMD_RDWRN) {
            s->rd_status = RD_STATUS_TRANS_DONE | s->regs[CMD_ADDR(value)];
        } else {
            s->regs[CMD_ADDR(value)] = value & 0xff;
            s->rd_status = RD_STATUS_TRANS_DONE;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "msm-ssbi-pmic: write 0x%" PRIx64
                      " to 0x%" HWADDR_PRIx "\n", value, addr);
        break;
    }
}

static const MemoryRegionOps msm_ssbi_pmic_ops = {
    .read = msm_ssbi_pmic_read,
    .write = msm_ssbi_pmic_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void msm_ssbi_pmic_reset(DeviceState *dev)
{
    MSMSsbiPmicState *s = MSM_SSBI_PMIC(dev);

    s->cmd = 0;
    s->rd_status = 0;
    memset(s->regs, 0, sizeof(s->regs));
}

static void msm_ssbi_pmic_init(Object *obj)
{
    MSMSsbiPmicState *s = MSM_SSBI_PMIC(obj);

    memory_region_init_io(&s->iomem, obj, &msm_ssbi_pmic_ops, s,
                          TYPE_MSM_SSBI_PMIC, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription vmstate_msm_ssbi_pmic = {
    .name = TYPE_MSM_SSBI_PMIC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cmd, MSMSsbiPmicState),
        VMSTATE_UINT32(rd_status, MSMSsbiPmicState),
        VMSTATE_UINT8_ARRAY(regs, MSMSsbiPmicState, MSM_SSBI_PMIC_NUM_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static void msm_ssbi_pmic_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, msm_ssbi_pmic_reset);
    dc->vmsd = &vmstate_msm_ssbi_pmic;
}

static const TypeInfo msm_ssbi_pmic_info = {
    .name = TYPE_MSM_SSBI_PMIC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MSMSsbiPmicState),
    .instance_init = msm_ssbi_pmic_init,
    .class_init = msm_ssbi_pmic_class_init,
};

static void msm_ssbi_pmic_register_types(void)
{
    type_register_static(&msm_ssbi_pmic_info);
}

type_init(msm_ssbi_pmic_register_types)
