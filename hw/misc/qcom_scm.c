/*
 * Qualcomm TrustZone secure channel manager (SCM), emulated
 *
 * On Qualcomm SoCs the non-secure OS asks the TrustZone firmware for
 * secure services with SMC. This device stands in for that firmware: the
 * board points MVBAR at the small monitor at offset 0, whose SMC handler
 * stores r0-r5 into the registers at offset 0x100 and returns the results
 * from offset 0x120 in r0-r2. The call itself is decoded here.
 *
 * Supported: the legacy register-buffer convention (r0 = 1, r2 = physical
 * address of the command) for the boot service's set cold-boot address
 * call, which secondary CPU bring-up uses. Released CPUs (GPIO input n)
 * start in non-secure SVC at that address, as TrustZone would start them.
 * Every other call is logged and fails with SCM_EOPNOTSUPP.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/misc/qcom_scm.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "system/address-spaces.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/cpu.h"
#include "target/arm/multiprocessing.h"

#define R_ARGS          0x00    /* r0-r5; the write of r5 makes the call */
#define R_RES           0x20    /* r0-r2 after the call */

#define SCM_LEGACY_CALL         1
#define SCM_EOPNOTSUPP          ((uint32_t)-4)

/* Legacy command buffer header */
#define CMD_LEN                 0x00
#define CMD_BUF_OFFSET          0x04
#define CMD_RESP_HDR_OFFSET     0x08
#define CMD_ID                  0x0c
#define RESP_IS_COMPLETE        0x08

#define SCM_SVC_BOOT            1
#define SCM_BOOT_ADDR           1

/* Cold-boot address flags of SCM_BOOT_ADDR, by CPU (none for CPU 0) */
static const uint32_t cold_boot_flag[QCOM_SCM_MAX_CPUS] = {
    0, 0x01, 0x08, 0x20,
};

/*
 * Monitor vectors (MVBAR): SMC enters at +8. The handler uses its own
 * banked SP as the register block pointer, so no non-secure register
 * other than the returned r0-r2 changes.
 */
static const uint32_t monitor_code[] = {
    0xeafffffe,     /* b .                      reset */
    0xeafffffe,     /* b .                      undefined */
    0xea000004,     /* b smc                    SMC */
    0xeafffffe,     /* b .                      prefetch abort */
    0xeafffffe,     /* b .                      data abort */
    0xeafffffe,     /* b .                      reserved */
    0xeafffffe,     /* b .                      IRQ */
    0xeafffffe,     /* b .                      FIQ */
    0xe28fd0d8,     /* smc: add sp, pc, #0xd8   sp = regs (+0x100) */
    0xe88d003f,     /* stm sp, {r0-r5} */
    0xe59d0020,     /* ldr r0, [sp, #0x20] */
    0xe59d1024,     /* ldr r1, [sp, #0x24] */
    0xe59d2028,     /* ldr r2, [sp, #0x28] */
    0xe1b0f00e,     /* movs pc, lr */
};

static uint32_t qcom_scm_ldl(hwaddr addr)
{
    return address_space_ldl_le(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, NULL);
}

static uint32_t qcom_scm_boot_addr(QcomScmState *s, uint32_t flags,
                                   uint32_t addr)
{
    uint32_t known = 0;

    for (int i = 1; i < s->num_cpu; i++) {
        if (flags & cold_boot_flag[i]) {
            s->cold_boot_addr[i] = addr;
            known |= cold_boot_flag[i];
        }
    }
    if (flags & ~known) {
        qemu_log_mask(LOG_UNIMP, "qcom-scm: boot address flags 0x%x "
                      "ignored (warm boot)\n", flags & ~known);
    }
    return 0;
}

static uint32_t qcom_scm_legacy_call(QcomScmState *s, hwaddr cmd)
{
    uint32_t id = qcom_scm_ldl(cmd + CMD_ID);
    hwaddr buf = cmd + qcom_scm_ldl(cmd + CMD_BUF_OFFSET);
    uint32_t resp = qcom_scm_ldl(cmd + CMD_RESP_HDR_OFFSET);
    uint32_t ret;

    switch (id) {
    case (SCM_SVC_BOOT << 10) | SCM_BOOT_ADDR:
        ret = qcom_scm_boot_addr(s, qcom_scm_ldl(buf), qcom_scm_ldl(buf + 4));
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-scm: service %u command %u\n",
                      id >> 10, id & 0x3ff);
        return SCM_EOPNOTSUPP;
    }
    if (resp) {
        address_space_stl_le(&address_space_memory,
                             cmd + resp + RESP_IS_COMPLETE, 1,
                             MEMTXATTRS_UNSPECIFIED, NULL);
    }
    return ret;
}

static void qcom_scm_call(QcomScmState *s)
{
    s->res[0] = 0;
    s->res[1] = s->args[1];
    s->res[2] = s->args[2];
    if (s->args[0] == SCM_LEGACY_CALL) {
        s->res[0] = qcom_scm_legacy_call(s, s->args[2]);
    } else {
        qemu_log_mask(LOG_UNIMP, "qcom-scm: call 0x%08x\n", s->args[0]);
        s->res[0] = SCM_EOPNOTSUPP;
    }
}

static uint64_t qcom_scm_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomScmState *s = opaque;

    if (addr < R_RES) {
        return addr / 4 < ARRAY_SIZE(s->args) ? s->args[addr / 4] : 0;
    }
    addr = (addr - R_RES) / 4;
    return addr < ARRAY_SIZE(s->res) ? s->res[addr] : 0;
}

static void qcom_scm_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    QcomScmState *s = opaque;

    if (addr / 4 < ARRAY_SIZE(s->args)) {
        s->args[addr / 4] = value;
        if (addr / 4 == ARRAY_SIZE(s->args) - 1) {
            qcom_scm_call(s);
        }
    }
}

static const MemoryRegionOps qcom_scm_ops = {
    .read = qcom_scm_read,
    .write = qcom_scm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* Monitor state the power-on reset cleared, as on the boot CPU. */
static void qcom_scm_set_monitor(CPUState *cs, run_on_cpu_data data)
{
    CPUARMState *env = &ARM_CPU(cs)->env;

    env->cp15.mvbar = data.host_ulong;
    env->cp15.scr_el3 |= SCR_FW | SCR_AW;
}

/* TrustZone starts a released CPU at its cold-boot address. */
static void qcom_scm_cpu_release(void *opaque, int n, int level)
{
    QcomScmState *s = opaque;
    CPUState *cs = qemu_get_cpu(n);
    uint64_t mvbar;

    if (!level || !cs) {
        return;
    }
    if (!s->cold_boot_addr[n]) {
        qemu_log_mask(LOG_GUEST_ERROR, "qcom-scm: CPU %d released without "
                      "a cold-boot address\n", n);
        return;
    }
    mvbar = ARM_CPU(cs)->env.cp15.mvbar;
    if (arm_set_cpu_on(arm_cpu_mp_affinity(ARM_CPU(cs)), s->cold_boot_addr[n],
                       0, 1, false) == QEMU_ARM_POWERCTL_RET_SUCCESS) {
        /* Runs after the power-on reset queued above. */
        async_run_on_cpu(cs, qcom_scm_set_monitor,
                         RUN_ON_CPU_HOST_ULONG(mvbar));
    }
}

static void qcom_scm_reset(DeviceState *dev)
{
    QcomScmState *s = QCOM_SCM(dev);

    memset(s->args, 0, sizeof(s->args));
    memset(s->res, 0, sizeof(s->res));
    memset(s->cold_boot_addr, 0, sizeof(s->cold_boot_addr));
}

static void qcom_scm_realize(DeviceState *dev, Error **errp)
{
    QcomScmState *s = QCOM_SCM(dev);
    uint8_t *code;

    if (!s->num_cpu || s->num_cpu > QCOM_SCM_MAX_CPUS) {
        error_setg(errp, "qcom-scm: num-cpu must be 1..%d",
                   QCOM_SCM_MAX_CPUS);
        return;
    }
    memory_region_init(&s->container, OBJECT(s), TYPE_QCOM_SCM,
                       QCOM_SCM_SIZE);
    if (!memory_region_init_rom(&s->monitor, OBJECT(s), "qcom-scm.monitor",
                                QCOM_SCM_MONITOR_SIZE, errp)) {
        return;
    }
    code = memory_region_get_ram_ptr(&s->monitor);
    for (int i = 0; i < ARRAY_SIZE(monitor_code); i++) {
        stl_le_p(code + 4 * i, monitor_code[i]);
    }
    memory_region_add_subregion(&s->container, 0, &s->monitor);
    memory_region_init_io(&s->iomem, OBJECT(s), &qcom_scm_ops, s,
                          "qcom-scm.regs",
                          QCOM_SCM_SIZE - QCOM_SCM_MONITOR_SIZE);
    memory_region_add_subregion(&s->container, QCOM_SCM_MONITOR_SIZE,
                                &s->iomem);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->container);
    qdev_init_gpio_in_named(dev, qcom_scm_cpu_release, "cpu-release",
                            s->num_cpu);
}

static const VMStateDescription vmstate_qcom_scm = {
    .name = TYPE_QCOM_SCM,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(args, QcomScmState, 6),
        VMSTATE_UINT32_ARRAY(res, QcomScmState, 3),
        VMSTATE_UINT32_ARRAY(cold_boot_addr, QcomScmState, QCOM_SCM_MAX_CPUS),
        VMSTATE_END_OF_LIST()
    }
};

static const Property qcom_scm_properties[] = {
    DEFINE_PROP_UINT32("num-cpu", QcomScmState, num_cpu, 0),
};

static void qcom_scm_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = qcom_scm_realize;
    dc->vmsd = &vmstate_qcom_scm;
    device_class_set_legacy_reset(dc, qcom_scm_reset);
    device_class_set_props(dc, qcom_scm_properties);
}

static const TypeInfo qcom_scm_info = {
    .name = TYPE_QCOM_SCM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(QcomScmState),
    .class_init = qcom_scm_class_init,
};

static void qcom_scm_register_types(void)
{
    type_register_static(&qcom_scm_info);
}

type_init(qcom_scm_register_types)
