/*
 * Pioneer DMH-AP6650BT head unit (Sunplus "GEMINI" SoC)
 *
 * Boots the unit's own Linux 4.9 board-file kernel (machine number 3892,
 * no device tree) with ATAGS. See docs/pioneer-gemini.md for the memory
 * map and for what is modeled, what is a stand-in and what is missing.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/arm/boot.h"
#include "hw/core/boards.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/cpu/a15mpcore.h"
#include "hw/misc/unimp.h"
#include "hw/misc/gemini_rtos_ipc.h"
#include "hw/misc/gemini_sysregs.h"
#include "hw/display/gemini_fb.h"
#include "hw/usb/hcd-ehci.h"
#include "system/system.h"
#include "system/blockdev.h"
#include "system/address-spaces.h"
#include "cpu.h"

#define GEMINI_MACH_NR          3892
#define GEMINI_TIMER_HZ         27000000

#define GEMINI_PERIPH_BASE      0x9f100000  /* GIC dist +0x1000, cpu +0x2000 */
#define GEMINI_GIC_SPIS         224
#define GEMINI_GIC_INTERNAL     32

/* Catch-all windows for registers without a model */
#define GEMINI_REGS_BASE        0x9c000000
#define GEMINI_REGS_SIZE        0x20000
#define GEMINI_REGS2_BASE       0x9c10a000
#define GEMINI_REGS2_SIZE       0x1000
#define GEMINI_IO_BASE          0x80000000
#define GEMINI_IO_SIZE          0x20000000

/* Interrupt numbers below are GIC IDs, the same as the kernel's numbers. */
#define GEMINI_GPIO_IN_BASE     0x9c000360
#define GEMINI_HWSEM_BASE       0x9c000580
#define GEMINI_SPINAND_BASE     0x9c002b80
#define GEMINI_SPINAND_IRQ      55
#define GEMINI_I2CM_BASE        0x9c004600
#define GEMINI_I2CM_IRQ         40
#define GEMINI_MBOX_BASE        0x9c008100
#define GEMINI_IPC_IRQ          84
#define GEMINI_BCH_BASE         0x9c101000
#define GEMINI_BCH_IRQ          56
#define GEMINI_EHCI0_BASE       0x9c102100
#define GEMINI_EHCI0_IRQ        215
#define GEMINI_GPU_BASE         0x9c110000
#define GEMINI_SRAM_BASE        0x9e800000  /* SPI-NAND DMA bounce buffer */
#define GEMINI_SRAM_SIZE        0xa000

static const struct {
    hwaddr base;
    int irq;
} gemini_uarts[] = {
    { 0x9c000900, 97 },
    { 0x9c000980, 98 },
    { 0x9c000800, 99 },
    { 0x9c000880, 100 },
};

typedef struct {
    MachineState parent_obj;

    struct arm_boot_info bootinfo;
    MemoryRegion sram;
    bool rtos_handshake;
} PioneerGeminiMachineState;

static bool gemini_get_rtos_handshake(Object *obj, Error **errp)
{
    return ((PioneerGeminiMachineState *)obj)->rtos_handshake;
}

static void gemini_set_rtos_handshake(Object *obj, bool value, Error **errp)
{
    ((PioneerGeminiMachineState *)obj)->rtos_handshake = value;
}

static void gemini_unimp(const char *name, hwaddr base, uint64_t size,
                         int prio)
{
    DeviceState *dev = qdev_new(TYPE_UNIMPLEMENTED_DEVICE);

    qdev_prop_set_string(dev, "name", name);
    qdev_prop_set_uint64(dev, "size", size);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, base, prio);
}

/* Realize @dev, map its first region and wire its first interrupt. */
static void gemini_add(DeviceState *dev, DeviceState *gic, hwaddr base,
                       int irq)
{
    SysBusDevice *busdev = SYS_BUS_DEVICE(dev);

    sysbus_realize_and_unref(busdev, &error_fatal);
    sysbus_mmio_map(busdev, 0, base);
    sysbus_connect_irq(busdev, 0,
                       qdev_get_gpio_in(gic, irq - GEMINI_GIC_INTERNAL));
}

static void pioneer_gemini_init(MachineState *machine)
{
    PioneerGeminiMachineState *ms = (PioneerGeminiMachineState *)machine;
    MemoryRegion *sysmem = get_system_memory();
    DriveInfo *nand = drive_get(IF_MTD, 0, 0);
    DeviceState *cpu, *gic, *dev, *display;
    SysBusDevice *busdev;
    Object *cpuobj;
    int i;

    if (machine->ram_size > GEMINI_IO_BASE) {
        error_report("pioneer-gemini: at most 2 GiB of RAM");
        exit(1);
    }

    cpuobj = object_new(machine->cpu_type);
    object_property_set_bool(cpuobj, "has_el3", false, &error_fatal);
    object_property_set_bool(cpuobj, "has_el2", false, &error_fatal);
    object_property_set_int(cpuobj, "cntfrq", GEMINI_TIMER_HZ, &error_fatal);
    object_property_set_int(cpuobj, "reset-cbar", GEMINI_PERIPH_BASE,
                            &error_fatal);
    qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);
    object_unref(cpuobj);
    cpu = DEVICE(cpuobj);

    memory_region_add_subregion(sysmem, 0, machine->ram);

    /* GIC and generic timer interrupts */
    gic = qdev_new(TYPE_A15MPCORE_PRIV);
    qdev_prop_set_uint32(gic, "num-cpu", 1);
    qdev_prop_set_uint32(gic, "num-irq", GEMINI_GIC_SPIS + GEMINI_GIC_INTERNAL);
    busdev = SYS_BUS_DEVICE(gic);
    sysbus_realize_and_unref(busdev, &error_fatal);
    sysbus_mmio_map(busdev, 0, GEMINI_PERIPH_BASE);
    sysbus_connect_irq(busdev, 0, qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
    sysbus_connect_irq(busdev, 1, qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
    sysbus_connect_irq(busdev, 2, qdev_get_gpio_in(cpu, ARM_CPU_VIRQ));
    sysbus_connect_irq(busdev, 3, qdev_get_gpio_in(cpu, ARM_CPU_VFIQ));

    for (i = 0; i < ARRAY_SIZE(gemini_uarts); i++) {
        dev = qdev_new("sunplus-uart");
        qdev_prop_set_chr(dev, "chardev", serial_hd(i));
        gemini_add(dev, gic, gemini_uarts[i].base, gemini_uarts[i].irq);
    }

    /*
     * The SoC's second (RTOS) core is absent. gemini-rtos-ipc answers the
     * kernel's IPC mailbox in its place, and gemini-fb shows the framebuffer
     * the kernel hands to it.
     */
    display = qdev_new(TYPE_GEMINI_FB);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(display), &error_fatal);
    dev = qdev_new(TYPE_GEMINI_RTOS_IPC);
    qdev_prop_set_bit(dev, "ready", ms->rtos_handshake);
    object_property_set_link(OBJECT(dev), "display", OBJECT(display),
                             &error_fatal);
    gemini_add(dev, gic, GEMINI_MBOX_BASE, GEMINI_IPC_IRQ);

    /* USB host port 0. The second port is not modeled. */
    gemini_add(qdev_new(TYPE_PLATFORM_EHCI), gic, GEMINI_EHCI0_BASE,
               GEMINI_EHCI0_IRQ);

    dev = qdev_new(TYPE_GEMINI_SYSREGS);
    busdev = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(busdev, &error_fatal);
    sysbus_mmio_map(busdev, GEMINI_SYSREGS_HWSEM, GEMINI_HWSEM_BASE);
    sysbus_mmio_map(busdev, GEMINI_SYSREGS_GPIO_IN, GEMINI_GPIO_IN_BASE);
    sysbus_mmio_map(busdev, GEMINI_SYSREGS_I2CM, GEMINI_I2CM_BASE);
    sysbus_mmio_map(busdev, GEMINI_SYSREGS_GPU, GEMINI_GPU_BASE);
    sysbus_connect_irq(busdev, 0,
                       qdev_get_gpio_in(gic, GEMINI_I2CM_IRQ -
                                        GEMINI_GIC_INTERNAL));

    /* SPI-NAND (-drive if=mtd), its BCH engine and its SRAM bounce buffer */
    dev = qdev_new("sunplus-spinand");
    if (nand) {
        qdev_prop_set_drive(dev, "drive", blk_by_legacy_dinfo(nand));
    }
    gemini_add(dev, gic, GEMINI_SPINAND_BASE, GEMINI_SPINAND_IRQ);
    gemini_add(qdev_new("sunplus-bch"), gic, GEMINI_BCH_BASE, GEMINI_BCH_IRQ);
    memory_region_init_ram(&ms->sram, NULL, "pioneer-gemini.sram",
                           GEMINI_SRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, GEMINI_SRAM_BASE, &ms->sram);

    /* Everything else: logged by -d unimp, reads 0 */
    gemini_unimp("gemini-regs", GEMINI_REGS_BASE, GEMINI_REGS_SIZE, -1000);
    gemini_unimp("gemini-regs2", GEMINI_REGS2_BASE, GEMINI_REGS2_SIZE, -1000);
    gemini_unimp("gemini-io", GEMINI_IO_BASE, GEMINI_IO_SIZE, -2000);

    ms->bootinfo.ram_size = machine->ram_size;
    ms->bootinfo.loader_start = 0;
    ms->bootinfo.board_id = GEMINI_MACH_NR;
    arm_load_kernel(ARM_CPU(cpu), machine, &ms->bootinfo);
}

static void pioneer_gemini_machine_init(MachineClass *mc)
{
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-a7"),
        NULL
    };

    mc->desc = "Pioneer DMH-AP6650BT head unit (Sunplus GEMINI, Cortex-A7)";
    mc->init = pioneer_gemini_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a7");
    mc->valid_cpu_types = valid_cpu_types;
    /* The unit's RAM size is UNVERIFIED; the RTOS stand-in needs 1 GiB. */
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "pioneer-gemini.ram";
    mc->max_cpus = 1;
    mc->ignore_memory_transaction_failures = true;

    object_class_property_add_bool(OBJECT_CLASS(mc), "rtos-handshake",
                                   gemini_get_rtos_handshake,
                                   gemini_set_rtos_handshake);
    object_class_property_set_description(OBJECT_CLASS(mc), "rtos-handshake",
        "Report the RTOS core as ready, so the kernel uses its IPC (default "
        "off; the kernel then waits 3 s and leaves IPC disabled)");
}

DEFINE_MACHINE_EXTENDED("pioneer-gemini", MACHINE, PioneerGeminiMachineState,
                        pioneer_gemini_machine_init, false, false, NULL)
