/*
 * Qualcomm APQ8064 (Snapdragon S4 Pro) SoC
 *
 * Addresses come from the SoC's own hardware tables shipped in firmware
 * (HWIOBaseMap in the DAL configuration and the GSBI table in QNX startup).
 * Interrupt numbers marked UNVERIFIED have not been confirmed against a
 * running unit yet.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/unimp.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "hw/arm/apq8064.h"
#include "target/arm/cpregs.h"
#include "hw/core/irq.h"
#include "hw/misc/apq8064_pcie.h"
#include "net/net.h"
#include "trace.h"

/* Krait 300 r1p0, as reported by APQ8064 parts. UNVERIFIED for this board. */
#define APQ8064_KRAIT_MIDR      0x511f06f0

#define APQ8064_QGIC_DIST       0x02000000
#define APQ8064_QGIC_CPU        0x02002000
#define APQ8064_KPSS_TIMER      0x0200a000
#define APQ8064_KPSS_TIMER_CPU0 0x0208a000
#define APQ8064_KPSS_CPU_STRIDE 0x10000

/*
 * KPSS timer interrupts are per-CPU PPIs. Order GPT0, GPT1, DGT; the
 * upstream Linux apq8064 device tree lists DGT, GPT0, GPT1 as PPI 1, 2, 3.
 */
static const int apq8064_kpss_ppi[MSM_KPSS_NUM_COUNTERS] = { 18, 19, 17 };

/*
 * GSBI UART_DM interrupts (SPI numbers) from the base-to-IRQ table in the
 * firmware's devc-sermsm8x60, which agrees with the upstream Linux device
 * tree where both list a port. GSBI6 is from the Linux tree only; GSBI9
 * is in neither and stays unconnected (-1).
 */
static const struct {
    hwaddr gsbi;
    int spi;
} apq8064_gsbi_uart[APQ8064_NUM_GSBI_UARTS] = {
    [APQ8064_GSBI3_UART] = { 0x16200000, 150 },
    [APQ8064_GSBI4_UART] = { 0x16300000, 152 },
    [APQ8064_GSBI5_UART] = { 0x16400000, 154 },
    [APQ8064_GSBI6_UART] = { 0x16500000, 156 },
    [APQ8064_GSBI7_UART] = { 0x16600000, 158 },
    [APQ8064_GSBI9_UART] = { 0x1a100000, -1 },
};
#define APQ8064_GSBI_UART_OFFSET 0x40000

/* TLMM: GPIO_IN_OUT(n) bit 0 is the pin's input level. */
#define APQ8064_TLMM                    0x00800000
#define APQ8064_TLMM_GPIO_IN_OUT(n)     (0x1004 + 0x10 * (n))
#define APQ8064_GPIO_ULP_DETECT         77
#define APQ8064_CLK_CTL                 0x00900000
#define APQ8064_CLK_CTL_STATUS_3420     0x3420
#define APQ8064_PLL_STATUS_ACTIVE       BIT(16)
/* TSENS sits in the GCC: TSENS_INT_STATUS bit 7 is "readings ready". */
#define APQ8064_TSENS_INT_STATUS        0x363c
#define APQ8064_TSENS_TRDY              BIT(7)

/* GCC PLL status registers qcore polls after voting a PLL on. */
static const hwaddr apq8064_gcc_pll_status[] = {
    0x30d8, 0x30f8,
    0x3158,         /* PLL8 */
    0x31d8,         /* PLL14 */
};
#define APQ8064_RPM_MSG_RAM             0x00108000
/* Status page word where the supported-resource bitmap starts. */
#define APQ8064_RPM_SUPPORTED           3
/* Entries in qcore's RPM resource name table. */
#define APQ8064_RPM_RESOURCES           91

/*
 * RPM request/ack words in the apps control page (msg RAM +0x400), as
 * qcore uses them: REQ_CTX at word 3 and three REQ_SEL words from word 11,
 * ACK_CTX at word 15 and three ACK_SEL words from word 23. After the ack
 * qcore waits for the RPM to clear the request words.
 */
#define APQ8064_RPM_CTRL                0x400
#define APQ8064_RPM_REQ_CTX             3
#define APQ8064_RPM_REQ_SEL             11
#define APQ8064_RPM_ACK_CTX             15
#define APQ8064_RPM_ACK_SEL             23
#define APQ8064_RPM_SEL_WORDS           3
#define APQ8064_APCS_IPC                0x02011008
#define APQ8064_APCS_IPC_RPM            BIT(2)
#define APQ8064_RPM_ACK_SPI             19

/*
 * Blocks that firmware configures with read-modify-write sequences before
 * any model exists for them. Backing them with RAM lets those sequences
 * read back what they wrote; anything not listed falls through to the
 * logging "unimplemented" background region.
 */
static const struct {
    const char *name;
    hwaddr base;
    uint64_t size;
} apq8064_regfiles[] = {
    { "imem",           0x2a000000, 0x40000 },
    { "rpm-msg-ram",    APQ8064_RPM_MSG_RAM, 0x5000 },
    /* SFPB hardware mutexes at +0x604 + 4n: a write takes, reads back */
    { "sfpb",           0x01200000, 0x1000 },
    { "mpm",            0x00200000, 0x1000 },
    { "tlmm",           APQ8064_TLMM, 0x4000 },
    { "clk-ctl",        APQ8064_CLK_CTL, 0x4000 },
    { "mmss-cc",        0x04000000, 0x1000 },
    { "tcsr",           0x1a400000, 0x1000 },
    { "gsbi3",          0x16200000, 0x100 },
    { "gsbi4",          0x16300000, 0x100 },
    { "gsbi5",          0x16400000, 0x100 },
    { "gsbi6",          0x16500000, 0x100 },
    { "gsbi7",          0x16600000, 0x100 },
    { "gsbi9",          0x1a100000, 0x100 },
};

/*
 * Krait implementation-defined system registers that QNX startup accesses
 * while turning on caches and the MMU. They hold cache and power tuning
 * that has no effect under emulation.
 */
static const ARMCPRegInfo krait_cp_reginfo[] = {
    { .name = "KRAIT_P15_7_C15_C0_2", .cp = 15, .opc1 = 7, .crn = 15,
      .crm = 0, .opc2 = 2, .access = PL1_RW, .type = ARM_CP_CONST,
      .resetvalue = 0 },
    { .name = "KRAIT_P15_3_C9_C0_3", .cp = 15, .opc1 = 3, .crn = 9,
      .crm = 0, .opc2 = 3, .access = PL1_RW, .type = ARM_CP_CONST,
      .resetvalue = 0 },
};

/*
 * EBI1 DDR controllers. Boot firmware reads each channel's chip-select
 * configuration to build the RAM map: CSn_CFG (+0x30 + 4n) bit 15 marks
 * the chip select populated, CSn_BASE (+0x20 + 4n) holds the base address
 * bits 31:16 and CSn_SIZE (+0x40 + 4n) bits 15:8 hold the size as the
 * negated top byte, so size = -(field << 24). Both channels report the
 * same base and size, which firmware treats as interleaved RAM.
 */
#define APQ8064_EBI1_CH0        0x00a40000
#define APQ8064_EBI1_CH1        0x00d40000
#define APQ8064_EBI1_CS0_BASE   0x20
#define APQ8064_EBI1_CS0_CFG    0x30
#define APQ8064_EBI1_CS0_SIZE   0x40
#define APQ8064_EBI1_CS_ENABLED BIT(15)

static bool apq8064_init_ebi1(APQ8064State *s, Error **errp)
{
    static const hwaddr channel[] = { APQ8064_EBI1_CH0, APQ8064_EBI1_CH1 };
    uint64_t per_channel = s->ram_size / ARRAY_SIZE(channel);

    if (per_channel < 16 * MiB || per_channel > 4 * GiB ||
        per_channel % (16 * MiB)) {
        error_setg(errp, "ram-size must split into two channels of "
                   "16 MiB to 4 GiB in 16 MiB steps");
        return false;
    }
    for (int i = 0; i < ARRAY_SIZE(channel); i++) {
        MemoryRegion *mr = g_new(MemoryRegion, 1);
        uint8_t *regs;

        memory_region_init_ram(mr, OBJECT(s), i ? "ebi1-ch1" : "ebi1-ch0",
                               0x1000, &error_fatal);
        memory_region_add_subregion(get_system_memory(), channel[i], mr);
        regs = memory_region_get_ram_ptr(mr);
        stl_le_p(regs + APQ8064_EBI1_CS0_BASE, APQ8064_DDR_BASE >> 16);
        stl_le_p(regs + APQ8064_EBI1_CS0_CFG, APQ8064_EBI1_CS_ENABLED);
        stl_le_p(regs + APQ8064_EBI1_CS0_SIZE,
                 ((-(per_channel >> 24)) & 0xff) << 8);
    }
    return true;
}

static void apq8064_init(Object *obj)
{
    APQ8064State *s = APQ8064(obj);

    for (int i = 0; i < APQ8064_NUM_CPUS; i++) {
        object_initialize_child(obj, "cpu[*]", &s->cpus[i],
                                ARM_CPU_TYPE_NAME("cortex-a15"));
    }
    object_initialize_child(obj, "gic", &s->gic, TYPE_ARM_GIC);
    object_initialize_child(obj, "timer", &s->timer, TYPE_MSM_KPSS_TIMER);
    for (int i = 0; i < APQ8064_NUM_GSBI_UARTS; i++) {
        object_initialize_child(obj, "uart[*]", &s->uart[i],
                                TYPE_MSM_UART_DM);
    }
    object_initialize_child(obj, "scm", &s->scm, TYPE_QCOM_SCM);
    for (int i = 0; i < APQ8064_NUM_CPUS; i++) {
        object_initialize_child(obj, "acc[*]", &s->acc[i], TYPE_MSM_KPSS_ACC);
    }
    object_initialize_child(obj, "sdc1", &s->sdc1, TYPE_QCOM_SDCC);
    object_initialize_child(obj, "sdc1-bam", &s->sdc1_bam, TYPE_QCOM_BAM);
    object_initialize_child(obj, "sdc2", &s->sdc2, TYPE_QCOM_SDCC);
    object_initialize_child(obj, "sdc2-bam", &s->sdc2_bam, TYPE_QCOM_BAM);
    object_initialize_child(obj, "sdc3", &s->sdc3, TYPE_QCOM_SDCC);
    object_initialize_child(obj, "sdc3-bam", &s->sdc3_bam, TYPE_QCOM_BAM);
    object_initialize_child(obj, "sdc4", &s->sdc4, TYPE_QCOM_SDCC);
    object_initialize_child(obj, "sdc4-bam", &s->sdc4_bam, TYPE_QCOM_BAM);
}


static void apq8064_apcs_ipc_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size)
{
    APQ8064State *s = opaque;
    uint8_t *ctrl = s->rpm_ram + APQ8064_RPM_CTRL;

    trace_apq8064_rpm_doorbell(value, ldl_le_p(ctrl + 4 * APQ8064_RPM_REQ_CTX));
    if (!(value & APQ8064_APCS_IPC_RPM)) {
        return;
    }
    /*
     * Accept every request: move context and selectors from the request
     * to the ack, which also frees the request slot.
     */
    for (int i = 0; i < APQ8064_RPM_SEL_WORDS; i++) {
        stl_le_p(ctrl + 4 * (APQ8064_RPM_ACK_SEL + i),
                 ldl_le_p(ctrl + 4 * (APQ8064_RPM_REQ_SEL + i)));
        stl_le_p(ctrl + 4 * (APQ8064_RPM_REQ_SEL + i), 0);
    }
    stl_le_p(ctrl + 4 * APQ8064_RPM_ACK_CTX,
             ldl_le_p(ctrl + 4 * APQ8064_RPM_REQ_CTX));
    stl_le_p(ctrl + 4 * APQ8064_RPM_REQ_CTX, 0);
    /*
     * The guest configures the ack interrupt edge-triggered, so each
     * request needs its own edge, even one rung right after the last ack.
     */
    qemu_irq_pulse(s->rpm_ack_irq);
}

static uint64_t apq8064_apcs_ipc_read(void *opaque, hwaddr addr,
                                      unsigned size)
{
    return 0;
}

static const MemoryRegionOps apq8064_apcs_ipc_ops = {
    .read = apq8064_apcs_ipc_read,
    .write = apq8064_apcs_ipc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};



/* An SDCC with its DML and its BAM, mapped and wired to the GIC. */
static bool apq8064_realize_sdcc(QcomSdccState *sdcc, QcomBamState *bam,
                                 hwaddr base, hwaddr bam_base, int irq,
                                 int bam_irq, DeviceState *gic, Error **errp)
{
    qdev_prop_set_uint32(DEVICE(bam), "num-pipes", APQ8064_SDC1_BAM_PIPES);
    object_property_set_link(OBJECT(bam), "memory",
                             OBJECT(get_system_memory()), &error_abort);
    if (!sysbus_realize(SYS_BUS_DEVICE(bam), errp)) {
        return false;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(bam), 0, bam_base);
    sysbus_connect_irq(SYS_BUS_DEVICE(bam), 0, qdev_get_gpio_in(gic, bam_irq));
    object_property_set_link(OBJECT(sdcc), "bam", OBJECT(bam), &error_abort);
    if (!sysbus_realize(SYS_BUS_DEVICE(sdcc), errp)) {
        return false;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(sdcc), 0, base);
    sysbus_connect_irq(SYS_BUS_DEVICE(sdcc), 0, qdev_get_gpio_in(gic, irq));
    return true;
}

static void apq8064_realize(DeviceState *dev, Error **errp)
{
    APQ8064State *s = APQ8064(dev);
    DeviceState *gic = DEVICE(&s->gic);
    int ppibase = APQ8064_NUM_SPI;

    /* Krait is an ARMv7-A core in the Cortex-A15 class. */
    for (int i = 0; i < APQ8064_NUM_CPUS; i++) {
        DeviceState *cpu = DEVICE(&s->cpus[i]);

        qdev_prop_set_uint64(cpu, "midr", APQ8064_KRAIT_MIDR);
        /* Krait: no Virtualization Extensions; startup relies on this. */
        qdev_prop_set_bit(cpu, "x-mmu-off-normal", true);
        /* EL3 for the qcom-scm monitor that stands in for TrustZone. */
        qdev_prop_set_bit(cpu, "has_el3", true);
        qdev_prop_set_bit(cpu, "has_el2", false);
        qdev_prop_set_uint64(cpu, "reset-cbar", APQ8064_QGIC_DIST);
        /* The boot CPU releases the others through the KPSS ACC/SAW. */
        qdev_prop_set_bit(cpu, "start-powered-off", i > 0);
        if (!qdev_realize(cpu, NULL, errp)) {
            return;
        }
        define_arm_cp_regs(&s->cpus[i], krait_cp_reginfo);
    }

    /* QGIC2: a GICv2 distributor and CPU interface. */
    qdev_prop_set_uint32(gic, "num-irq", APQ8064_NUM_SPI + GIC_INTERNAL);
    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", APQ8064_NUM_CPUS);
    qdev_prop_set_bit(gic, "has-security-extensions", false);
    if (!sysbus_realize(SYS_BUS_DEVICE(gic), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(gic), 0, APQ8064_QGIC_DIST);
    sysbus_mmio_map(SYS_BUS_DEVICE(gic), 1, APQ8064_QGIC_CPU);
    for (int i = 0; i < APQ8064_NUM_CPUS; i++) {
        DeviceState *cpu = DEVICE(&s->cpus[i]);

        sysbus_connect_irq(SYS_BUS_DEVICE(gic), i,
                           qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(gic), i + APQ8064_NUM_CPUS,
                           qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
    }

    /* KPSS timer: a banked window plus one window per CPU. */
    qdev_prop_set_uint32(DEVICE(&s->timer), "num-cpu", APQ8064_NUM_CPUS);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->timer), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->timer), 0, APQ8064_KPSS_TIMER);
    for (int i = 0; i < APQ8064_NUM_CPUS; i++) {
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->timer), 1 + i,
                        APQ8064_KPSS_TIMER_CPU0 + i * APQ8064_KPSS_CPU_STRIDE);
        for (int j = 0; j < MSM_KPSS_NUM_COUNTERS; j++) {
            int ppi = ppibase + i * GIC_INTERNAL + apq8064_kpss_ppi[j];

            sysbus_connect_irq(SYS_BUS_DEVICE(&s->timer),
                               i * MSM_KPSS_NUM_COUNTERS + j,
                               qdev_get_gpio_in(gic, ppi));
        }
    }

    /*
     * GSBI UART_DM ports. serial_hd(0) is GSBI4 (the QNX console, ser1)
     * and serial_hd(1) is GSBI3 (ser2, the IOC link).
     */
    static const int uart_serial_index[APQ8064_NUM_GSBI_UARTS] = {
        [APQ8064_GSBI3_UART] = 1, [APQ8064_GSBI4_UART] = 0,
        [APQ8064_GSBI5_UART] = 2, [APQ8064_GSBI6_UART] = 3,
        [APQ8064_GSBI7_UART] = 4, [APQ8064_GSBI9_UART] = 5,
    };
    for (int i = 0; i < APQ8064_NUM_GSBI_UARTS; i++) {
        qdev_prop_set_chr(DEVICE(&s->uart[i]), "chardev",
                          serial_hd(uart_serial_index[i]));
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->uart[i]), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->uart[i]), 0,
                        apq8064_gsbi_uart[i].gsbi + APQ8064_GSBI_UART_OFFSET);
        if (apq8064_gsbi_uart[i].spi >= 0) {
            sysbus_connect_irq(SYS_BUS_DEVICE(&s->uart[i]), 0,
                               qdev_get_gpio_in(gic,
                                                apq8064_gsbi_uart[i].spi));
        }
    }

    for (int i = 0; i < ARRAY_SIZE(apq8064_regfiles); i++) {
        MemoryRegion *mr = g_new(MemoryRegion, 1);

        memory_region_init_ram(mr, OBJECT(dev), apq8064_regfiles[i].name,
                               apq8064_regfiles[i].size, &error_fatal);
        memory_region_add_subregion(get_system_memory(),
                                    apq8064_regfiles[i].base, mr);
        if (apq8064_regfiles[i].base == APQ8064_TLMM) {
            /*
             * QNX startup reads the GPIO named in the board's CDT block
             * (77 on MMX2) and boots the reduced ULP configuration, with
             * no SD/MMC host in hwinfo, when it is low. Running units
             * hold it high.
             */
            stl_le_p((uint8_t *)memory_region_get_ram_ptr(mr) +
                     APQ8064_TLMM_GPIO_IN_OUT(APQ8064_GPIO_ULP_DETECT), 1);
        }
        if (apq8064_regfiles[i].base == APQ8064_CLK_CTL) {
            /*
             * Startup programs the blocks at +0x3200 + 0x40 n and waits
             * for their done bits in +0x3420. Nothing here clocks them,
             * so report them all done. Which block this is UNVERIFIED.
             */
            stl_le_p((uint8_t *)memory_region_get_ram_ptr(mr) +
                     APQ8064_CLK_CTL_STATUS_3420, UINT32_MAX);
            /*
             * qcore sets a PLL's vote bit in PLL_ENA_SC0 (+0x34c0) and
             * spins until the PLL's status reports it active. No PLL runs
             * here, so report them all locked from reset.
             */
            for (int j = 0; j < ARRAY_SIZE(apq8064_gcc_pll_status); j++) {
                stl_le_p((uint8_t *)memory_region_get_ram_ptr(mr) +
                         apq8064_gcc_pll_status[j], APQ8064_PLL_STATUS_ACTIVE);
            }
            /*
             * io_service's thermal manager waits for TSENS readings before
             * it reads the per-sensor codes (+0x3628..); report them ready.
             * The codes read as 0, which is UNVERIFIED as a sane reading.
             */
            stl_le_p((uint8_t *)memory_region_get_ram_ptr(mr) +
                     APQ8064_TSENS_INT_STATUS, APQ8064_TSENS_TRDY);
        }
        if (apq8064_regfiles[i].base == APQ8064_RPM_MSG_RAM) {
            /*
             * The RPM publishes its messaging protocol version (major,
             * minor, build) in the first words of its status page; qcore
             * refuses to run unless the major is 3. Build is UNVERIFIED.
             */
            uint8_t *ram = memory_region_get_ram_ptr(mr);

            s->rpm_ram = ram;
            stl_le_p(ram + 0, 3);
            stl_le_p(ram + 4, 0);
            stl_le_p(ram + 8, 0);
            /*
             * Next comes the supported-resource bitmap qcore checks before
             * it creates an RPM-backed NPA resource (bus clocks, ICB
             * fabrics, PMIC rails). Without it none of them come up and
             * MMPM never serves /dev/mmpm. Only the responder answers the
             * requests those resources send, so advertise them with it.
             */
            for (int r = 0; s->rpm && r < APQ8064_RPM_RESOURCES; r += 32) {
                int n = MIN(32, APQ8064_RPM_RESOURCES - r);

                stl_le_p(ram + 4 * (APQ8064_RPM_SUPPORTED + r / 32),
                         MAKE_64BIT_MASK(0, n));
            }
        }
    }

    if (!apq8064_init_ebi1(s, errp)) {
        return;
    }

    /*
     * TrustZone stand-in (the MVBAR target) and the per-CPU ACCs whose
     * power-up sequence releases a secondary CPU to its cold-boot address.
     */
    qdev_prop_set_uint32(DEVICE(&s->scm), "num-cpu", APQ8064_NUM_CPUS);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->scm), errp)) {
        return;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->scm), 0, APQ8064_SCM);
    for (int i = 0; i < APQ8064_NUM_CPUS; i++) {
        SysBusDevice *acc = SYS_BUS_DEVICE(&s->acc[i]);

        if (!sysbus_realize(acc, errp)) {
            return;
        }
        sysbus_mmio_map(acc, 0, APQ8064_KPSS_ACC + i * APQ8064_KPSS_STRIDE);
        qdev_connect_gpio_out_named(DEVICE(acc), "release", 0,
                                    qdev_get_gpio_in_named(DEVICE(&s->scm),
                                                           "cpu-release", i));
    }

    /*
     * Free-running timetick the RPM starts; startup and QNX drivers read
     * it for delays, and it backs ClockCycles(). The rate is the one the
     * QNX startup publishes in the syspage (qtime cycles_per_sec, 27 MHz
     * / 4); a slower counter makes libc's nanospin calibration round to
     * zero and nanospin() divide by it.
     */
    {
        DeviceState *tt = qdev_new(TYPE_MSM_TIMETICK);

        qdev_prop_set_uint32(tt, "freq-hz", APQ8064_TIMETICK_HZ);
        if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(tt), errp)) {
            return;
        }
        sysbus_mmio_map(SYS_BUS_DEVICE(tt), 0, APQ8064_TIMETICK);
    }

    /* SSBI PMIC arbiters: PM8921 and PM8821. */
    sysbus_create_simple(TYPE_MSM_SSBI_PMIC, APQ8064_SSBI_PM8921, NULL);
    sysbus_create_simple(TYPE_MSM_SSBI_PMIC, APQ8064_SSBI_PM8821, NULL);

    /*
     * SDCC1 (eMMC) with its DML and BAM. Firmware reads bulk data through
     * BAM pipe descriptors. Interrupts are SPI 104 (SDCC) and SPI 98 (BAM)
     * as in the upstream Linux qcom-apq8064.dtsi. The BAM's pipe count is
     * UNVERIFIED; startup uses pipes 0 and 1.
     */
    if (!apq8064_realize_sdcc(&s->sdc1, &s->sdc1_bam, APQ8064_SDC1,
                              APQ8064_SDC1_BAM, APQ8064_SDC1_IRQ,
                              APQ8064_SDC1_BAM_IRQ, gic, errp)) {
        return;
    }
    /*
     * SDCC2 and SDCC3: the two SD card slots. Without a card on their bus
     * every command times out, as an empty slot does. The BAM pipe count
     * is UNVERIFIED, as for SDCC1.
     */
    if (!apq8064_realize_sdcc(&s->sdc2, &s->sdc2_bam, APQ8064_SDC2,
                              APQ8064_SDC2_BAM, APQ8064_SDC2_IRQ,
                              APQ8064_SDC2_BAM_IRQ, gic, errp) ||
        !apq8064_realize_sdcc(&s->sdc3, &s->sdc3_bam, APQ8064_SDC3,
                              APQ8064_SDC3_BAM, APQ8064_SDC3_IRQ,
                              APQ8064_SDC3_BAM_IRQ, gic, errp)) {
        return;
    }
    /*
     * SDCC4, the WLAN/BT SDIO slot, with an empty bus: commands time out
     * as on a unit without the chip. Unmodeled, its registers read 0 and
     * io-sdiorm-mib2-qc dumped core each time reset_bt.sh restarted it.
     * SPI 101 matches the driver's irq=0x85; the BAM's SPI 95 and pipe
     * count are UNVERIFIED (Linux apq8064 numbering).
     */
    if (!apq8064_realize_sdcc(&s->sdc4, &s->sdc4_bam, APQ8064_SDC4,
                              APQ8064_SDC4_BAM, APQ8064_SDC4_IRQ,
                              APQ8064_SDC4_BAM_IRQ, gic, errp)) {
        return;
    }

    /*
     * Opt-in RPM stand-in. Off by default: with qcore running, the eMMC
     * driver takes a PMIC GPIO path through it that still hangs.
     */
    if (s->rpm) {
        s->rpm_ack_irq = qdev_get_gpio_in(gic, APQ8064_RPM_ACK_SPI);
        memory_region_init_io(&s->apcs_ipc, OBJECT(dev),
                              &apq8064_apcs_ipc_ops, s, "apcs-ipc", 4);
        memory_region_add_subregion(get_system_memory(), APQ8064_APCS_IPC,
                                    &s->apcs_ipc);
    }

    /*
     * Opt-in PCIe root complex. Its link carries the RCC companion (TI
     * 104c:b800); the DWC MSI controller interrupts on SPI 238.
     */
    if (s->pcie) {
        DeviceState *pcie = qdev_new(TYPE_APQ8064_PCIE);
        SysBusDevice *sbd = SYS_BUS_DEVICE(pcie);

        object_property_add_child(OBJECT(dev), "pcie-rc", OBJECT(pcie));
        qemu_configure_nic_device(pcie, false, NULL);
        if (!sysbus_realize_and_unref(sbd, errp)) {
            return;
        }
        sysbus_mmio_map(sbd, 0, APQ8064_PCIE_DBI);
        sysbus_mmio_map(sbd, 1, APQ8064_PCIE_ELBI);
        sysbus_mmio_map(sbd, 2, APQ8064_PCIE_PARF);
        sysbus_mmio_map(sbd, 3, APQ8064_PCIE_AXI);
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, APQ8064_PCIE_MSI_SPI));
    }

    /* Everything below DDR that has no model yet: log accesses. */
    create_unimplemented_device("apq8064-unimplemented", 0,
                                APQ8064_DDR_BASE);
}

static const Property apq8064_properties[] = {
    /* DDR behind EBI1, reported to firmware by the controller registers. */
    DEFINE_PROP_UINT64("ram-size", APQ8064State, ram_size, 0),
    /* Acknowledge RPM requests rung on the APCS IPC doorbell. */
    DEFINE_PROP_BOOL("rpm", APQ8064State, rpm, false),
    /* PCIe root complex and the RCC endpoint behind it. */
    DEFINE_PROP_BOOL("pcie", APQ8064State, pcie, false),
};

static void apq8064_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_props(dc, apq8064_properties);
    dc->realize = apq8064_realize;
    /* Uses serial_hd() and global memory: one instance per machine. */
    dc->user_creatable = false;
}

static const TypeInfo apq8064_type_info = {
    .name = TYPE_APQ8064,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(APQ8064State),
    .instance_init = apq8064_init,
    .class_init = apq8064_class_init,
};

static void apq8064_register_types(void)
{
    type_register_static(&apq8064_type_info);
}

type_init(apq8064_register_types)
