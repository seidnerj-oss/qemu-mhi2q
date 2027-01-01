/*
 * Audi virtual cockpit AU491 (NVIDIA Tegra 3, P1852 "mmx2" QNX BSP).
 *
 * Reuses the Tegra 3 SoC model that mhi2-harman boots.  There is no
 * QuickBoot stage here: -bios is the decoded stage1 QNX boot image
 * (startup + procnto + imagefs), placed where its startup header says
 * and entered on CPU0 the way the loader leaves it (SVC, MMU and caches
 * off, the AVP and the other A9 cores halted).
 *
 * Storage: the 64 MiB NOR at 0x48000000 comes from -drive if=pflash
 * (sifsloader reads the stage2 CIFS container from it), the eMMC on
 * SDMMC4 from -drive if=sd,index=0.
 *
 * Property guest-files names a host directory with the libraries that stand
 * in for hardware this machine lacks: the GPU (GLES bridge) and the
 * cluster's microcontroller.  They are added to the boot file system in RAM;
 * neither the stage1 file nor the NOR image is changed.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/bswap.h"
#include "system/address-spaces.h"
#include "qapi/error.h"
#include "qapi/qapi-type-infos-common.h"
#include "qapi/visitor.h"
#include "qemu/error-report.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/qnx_ifs.h"
#include "hw/arm/tegra30.h"
#include "hw/core/loader.h"
#include "system/reset.h"
#include "system/qtest.h"
#include "hw/misc/glbridge.h"
#include "hw/i2c/i2c.h"
#include "hw/sd/sd.h"
#include "hw/block/flash.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "target/arm/cpu.h"
#include "target/arm/internals.h"

#define AU491_DRAM_BASE     0x80000000
#define AU491_NOR_BASE      0x48000000
#define AU491_NOR_SIZE      (64 * MiB)
#define AU491_IRAM_BASE     0x40000000
#define AU491_IRAM_SIZE     0x40000
#define AU491_CAR_BASE      0x60006000

/*
 * QuickBoot hands startup a Linux-style ATAG list at DRAM + 0x100.
 * startup-nvidia-tegra3-mmx2 reads ATAG_CMDLINE from it: "mem=<size>@<base>"
 * gives the RAM bank (without it startup adds no RAM and builds its page
 * tables at address 0).  "nvsku=" is split on "-": field 1 is the board ID
 * (61852 = P1852; with it startup installs the 8250 debug console the
 * kernel's kprintf needs), field 2 picks the debug UART (5 = UARTA at
 * 0x70006000, the one devc-ser8250 drives) and field 3 above 700 means a
 * 1 GiB board.  Field 0 is not read.
 */
#define AU491_ATAG_BASE     (AU491_DRAM_BASE + 0x100)
#define ATAG_CORE           0x54410001
#define ATAG_CMDLINE        0x54410009
#define AU491_NVSKU         "nvsku=0-61852-5-1000"

/* QNX startup_header: signature, then image_paddr at +0x14. */
#define QNX_STARTUP_SIGNATURE   0x00ff7eebu
#define QNX_STARTUP_IMAGE_PADDR 0x14
#define QNX_STARTUP_SCAN        0x100

/*
 * MOST INIC control lines: interrupt on Y5 (input, active low), reset on Z1
 * (output, active low).
 */
#define AU491_GPIO_MOST_INT           TEGRA30_GPIO_NR(24, 5)
#define AU491_GPIO_MOST_RST           TEGRA30_GPIO_NR(25, 1)

typedef struct AU491MachineState {
    MachineState parent_obj;
    Tegra30State *soc;
    hwaddr entry;
    bool no_wifi;
    char *guest_files;
    uint32_t sdmmc_irq_delay_ns;
    uint32_t snor_irq_delay_ns;
} AU491MachineState;

/*
 * CAR (clock and reset) state QuickBoot leaves behind: PLLs locked and the
 * G-cluster on PLLX.  The A9 global timer runs at CCLK/2, so with the CAR at
 * its reset values (CPU on the 13 MHz oscillator) guest time runs ~100x slow
 * and the boot script's timeouts expire in the middle of real work.  Values
 * read back from the A3 head unit's QuickBoot (same NVIDIA BSP family) after
 * it jumped to the kernel; UNVERIFIED for the cockpit's own QuickBoot.
 */
static const struct {
    hwaddr offset;
    uint32_t value;
} au491_car_handoff[] = {
    { 0x080, 0x4801e40c }, { 0x084, 0x00000300 }, { 0x08c, 0x00040800 }, /* PLLC */
    { 0x0a0, 0x5813300d }, { 0x0a4, 0x0f075307 }, { 0x0a8, 0x08070603 },
    { 0x0ac, 0x00040800 },                                                /* PLLP */
    { 0x0c0, 0x4803c00d }, { 0x0cc, 0x00400c10 },                         /* PLLU */
    { 0x0d0, 0x4830ec06 }, { 0x0dc, 0x40400400 },                         /* PLLD */
    { 0x0e0, 0x48025806 }, { 0x0e4, 0x20140800 },                         /* PLLX */
    { 0x36c, 0x80000000 }, /* CCLKG super divider */
    { 0x368, 0x20008888 }, /* CCLKG burst policy: RUN on PLLX */
};

/*
 * Runs after every device has reset: the CAR's own reset would otherwise
 * overwrite the clock handoff, and the CPUs' reset their entry state.
 */
static void au491_reset(MachineState *machine, ResetType type)
{
    AU491MachineState *s = (AU491MachineState *)machine;
    CPUState *boot = CPU(&s->soc->cpus[0]);
    CPUState *avp = CPU(&s->soc->avp);

    qemu_devices_reset(type);

    for (int i = 0; i < ARRAY_SIZE(au491_car_handoff); i++) {
        address_space_stl_le(&address_space_memory,
                             AU491_CAR_BASE + au491_car_handoff[i].offset,
                             au491_car_handoff[i].value,
                             MEMTXATTRS_UNSPECIFIED, NULL);
    }

    /* QuickBoot has already run: the AVP is parked, CPU0 enters startup. */
    avp->halted = 1;
    arm_set_cpu_power_state(&s->soc->avp, PSCI_OFF);
    boot->halted = 0;
    arm_set_cpu_power_state(&s->soc->cpus[0], PSCI_ON);
    /* Linux boot convention, as QuickBoot leaves it: r2 = ATAG list. */
    s->soc->cpus[0].env.regs[0] = 0;
    s->soc->cpus[0].env.regs[2] = AU491_ATAG_BASE;
    cpu_set_pc(boot, s->entry);
}

static void au491_load_atags(MachineState *machine)
{
    /*
     * startup copies a value only up to the next space and ignores a key
     * whose value is not followed by one, so the line ends in a space.
     */
    g_autofree char *cmdline = g_strdup_printf(
        "mem=%" PRIu64 "M@0x%x " AU491_NVSKU " %s%s", machine->ram_size / MiB,
        AU491_DRAM_BASE, machine->kernel_cmdline,
        *machine->kernel_cmdline ? " " : "");
    size_t words = (strlen(cmdline) + 4) / 4;
    g_autofree uint32_t *atags = g_new0(uint32_t, 2 + 2 + words + 2);
    uint32_t *p = atags;

    *p++ = cpu_to_le32(2);
    *p++ = cpu_to_le32(ATAG_CORE);
    *p++ = cpu_to_le32(2 + words);
    *p++ = cpu_to_le32(ATAG_CMDLINE);
    memcpy(p, cmdline, strlen(cmdline));
    p += words;
    p += 2;  /* ATAG_NONE: size 0, tag 0 */
    rom_add_blob_fixed("au491-atags", atags, (p - atags) * 4,
                       AU491_ATAG_BASE);
}

/*
 * The image begins with a two-instruction trampoline to startup_vaddr,
 * followed by the startup header; image_paddr in the header is the
 * physical address of the header itself.
 */
static hwaddr au491_load_stage1(MachineState *machine)
{
    AU491MachineState *ms = (AU491MachineState *)machine;
    uint8_t *image;
    gsize size;
    hwaddr load;

    if (!g_file_get_contents(machine->firmware, (gchar **)&image, &size,
                             NULL)) {
        error_report("cannot read stage1 image %s", machine->firmware);
        exit(1);
    }
    for (gsize off = 0; off + QNX_STARTUP_IMAGE_PADDR + 4 <= size &&
                        off < QNX_STARTUP_SCAN; off += 4) {
        if (ldl_le_p(image + off) != QNX_STARTUP_SIGNATURE) {
            continue;
        }
        if (ms->guest_files) {
            uint8_t *stock = image;

            image = qnx_ifs_add_files(stock, &size, off, ms->guest_files,
                                      &error_fatal);
            g_free(stock);
        }
        load = (uint32_t)ldl_le_p(image + off + QNX_STARTUP_IMAGE_PADDR) - off;
        if (load < AU491_DRAM_BASE ||
            load + size > AU491_DRAM_BASE + machine->ram_size) {
            error_report("stage1 image at 0x%" HWADDR_PRIx
                         " does not fit in RAM", load);
            exit(1);
        }
        rom_add_blob_fixed("au491-stage1", image, size, load);
        g_free(image);
        return load;
    }
    error_report("%s has no QNX startup header (decode stage1 first)",
                 machine->firmware);
    exit(1);
}

static void au491_init(MachineState *machine)
{
    AU491MachineState *ms = (AU491MachineState *)machine;
    Tegra30State *soc;

    /* qtest runs no guest code, so it may start the board without firmware. */
    if (!machine->firmware && !qtest_enabled()) {
        error_report("mhi2-au491 requires -bios <decoded stage1 QNX image>");
        exit(1);
    }

    soc = TEGRA30(object_new(TYPE_TEGRA30));
    ms->soc = soc;
    object_property_add_child(OBJECT(machine), "soc", OBJECT(soc));

    /* procnto's reboot callout writes PMC_CNTRL.MAIN_RST. */
    qdev_prop_set_bit(DEVICE(&soc->pmc), "main-reset", true);
    qdev_prop_set_bit(DEVICE(soc), "wifi", !ms->no_wifi);
    /*
     * devb-mmcsd faults the kernel after a few thousand eMMC transfers
     * under -icount when SDHCI raises completion inside the MMIO write that
     * starts the transfer; give the IRQ 10 us of virtual latency instead.
     */
    qdev_prop_set_uint32(DEVICE(soc), "sdmmc-irq-delay-ns",
                         ms->sdmmc_irq_delay_ns);
    /* sifsloader's NOR DMA thread races a same-write completion the same way. */
    qdev_prop_set_uint32(DEVICE(soc), "snor-irq-delay-ns",
                         ms->snor_irq_delay_ns);
    memory_region_add_subregion(get_system_memory(), AU491_DRAM_BASE,
                                machine->ram);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(soc), &error_fatal);
    /* Optional host GLES bridge, enabled by -chardev ...,id=glbridge. */
    glbridge_create_if_requested();

    /* PMIC / board-ID register file on the DVC bus, as on mhi2-harman. */
    I2CSlave *pmic = i2c_slave_new("tegra30-i2c-dbg", 0x2d);
    qdev_prop_set_uint8(DEVICE(pmic), "fill", 0x20);
    i2c_slave_realize_and_unref(pmic, soc->i2c[4].bus, &error_fatal);

    /*
     * TI TLV320DAC3100 audio DAC on I2C1 (/dev/i2c0), 7-bit address 0x18.
     * audio_player soft-resets and programs it at start-up, then fails
     * init unless the active-low overtemperature flag reads normal.
     * Without a slave every transfer NACKs and audio_player requests a
     * reboot on each boot.
     */
    I2CSlave *dac = i2c_slave_new("tlv320dac3100", 0x18);
    i2c_slave_realize_and_unref(dac, soc->i2c[0].bus, &error_fatal);

    /*
     * Microchip OS81118 MOST INIC on the same bus, 7-bit address 0x20.
     * mostcoreapp exchanges port messages with it and waits for its
     * active-low INT before reading; without it MOST init loops forever.
     */
    I2CSlave *inic = i2c_slave_new("os81118-inic", 0x20);
    i2c_slave_realize_and_unref(inic, soc->i2c[0].bus, &error_fatal);
    qdev_connect_gpio_out_named(DEVICE(inic), "int", 0,
            qdev_get_gpio_in(DEVICE(&soc->gpio), AU491_GPIO_MOST_INT));
    qdev_connect_gpio_out(DEVICE(&soc->gpio), AU491_GPIO_MOST_RST,
            qdev_get_gpio_in_named(DEVICE(inic), "reset", 0));

    /* eMMC on SDMMC4, -drive if=sd,index=0. */
    DriveInfo *di = drive_get(IF_SD, 0, 0);
    DeviceState *emmc = qdev_new(TYPE_EMMC);
    qdev_prop_set_uint32(emmc, "ocr-power-delay-ns", 100000000);
    if (di) {
        qdev_prop_set_drive(emmc, "drive", blk_by_legacy_dinfo(di));
    }
    qdev_realize_and_unref(emmc, qdev_get_child_bus(soc->sdmmc[3], "sd-bus"),
                           &error_fatal);

    /* 64 MiB x16 Spansion-style CFI NOR, -drive if=pflash (optional). */
    DriveInfo *nor_di = drive_get(IF_PFLASH, 0, 0);
    DeviceState *flash = qdev_new(TYPE_PFLASH_CFI02);
    if (nor_di) {
        BlockBackend *nor_blk = blk_by_legacy_dinfo(nor_di);

        if (blk_getlength(nor_blk) != AU491_NOR_SIZE) {
            error_report("mhi2-au491 NOR image must be exactly 64 MiB");
            exit(1);
        }
        qdev_prop_set_drive(flash, "drive", nor_blk);
    }
    qdev_prop_set_uint32(flash, "num-blocks", AU491_NOR_SIZE / 0x20000);
    qdev_prop_set_uint32(flash, "sector-length", 0x20000);
    qdev_prop_set_uint8(flash, "width", 2);
    qdev_prop_set_uint16(flash, "unlock-addr0", 0x555);
    qdev_prop_set_uint16(flash, "unlock-addr1", 0x2aa);
    qdev_prop_set_uint16(flash, "id0", 0x0001);
    qdev_prop_set_string(flash, "name", "au491-nor");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(flash), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(flash), 0, AU491_NOR_BASE);

    /* IRAM; nothing seeds it, the boot ROM's BIT is not needed here. */
    memory_region_init_ram(&soc->iram, OBJECT(soc), "iram", AU491_IRAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(get_system_memory(), AU491_IRAM_BASE,
                                &soc->iram);

    if (machine->firmware) {
        ms->entry = au491_load_stage1(machine);
    }
    au491_load_atags(machine);
}

static bool au491_get_wifi(Object *obj, Error **errp)
{
    return !((AU491MachineState *)obj)->no_wifi;
}

static void au491_set_wifi(Object *obj, bool value, Error **errp)
{
    ((AU491MachineState *)obj)->no_wifi = !value;
}

static char *au491_get_guest_files(Object *obj, Error **errp)
{
    return g_strdup(((AU491MachineState *)obj)->guest_files);
}

static void au491_set_guest_files(Object *obj, const char *value, Error **errp)
{
    AU491MachineState *ms = (AU491MachineState *)obj;

    g_free(ms->guest_files);
    ms->guest_files = g_strdup(value);
}

static void au491_get_irq_delay(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    visit_type_uint32(v, name,
                      (uint32_t *)((char *)obj + (uintptr_t)opaque), errp);
}

static void au491_set_irq_delay(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    visit_type_uint32(v, name,
                      (uint32_t *)((char *)obj + (uintptr_t)opaque), errp);
}

static void au491_instance_init(Object *obj)
{
    AU491MachineState *ms = (AU491MachineState *)obj;

    ms->sdmmc_irq_delay_ns = 10000;
    ms->snor_irq_delay_ns = 10000;
}

static void au491_instance_finalize(Object *obj)
{
    g_free(((AU491MachineState *)obj)->guest_files);
}

static void au491_machine_init(MachineClass *mc)
{
    ObjectClass *oc = OBJECT_CLASS(mc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-a9"),
        NULL
    };

    mc->desc = "Audi virtual cockpit AU491 (Tegra 3, P1852 mmx2)";
    mc->init = au491_init;
    mc->reset = au491_reset;
    mc->block_default_type = IF_SD;
    mc->units_per_default_bus = 1;
    mc->min_cpus = TEGRA30_NUM_PROCS;
    mc->max_cpus = TEGRA30_NUM_PROCS;
    mc->default_cpus = TEGRA30_NUM_PROCS;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a9");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "mhi2-au491.ram";

    object_class_property_add_bool(oc, "wifi", au491_get_wifi, au491_set_wifi);
    object_class_property_set_description(oc, "wifi",
        "Model the SDMMC2 Wi-Fi chip (default on); it blocks migration");
    object_class_property_add_str(oc, "guest-files", au491_get_guest_files,
                                  au491_set_guest_files);
    object_class_property_set_description(oc, "guest-files",
        "Host directory with the libraries that stand in for the GPU and the "
        "cluster link, added to the boot file system in RAM");
    object_class_property_add(oc, "sdmmc-irq-delay-ns", "uint32",
                              &uint32_type_info,
                              au491_get_irq_delay, au491_set_irq_delay,
                              NULL, (void *)offsetof(AU491MachineState,
                                                     sdmmc_irq_delay_ns));
    object_class_property_set_description(oc, "sdmmc-irq-delay-ns",
        "Virtual ns between an SDMMC status bit and its interrupt "
        "(default 10000; 0 raises it inside the completing access)");
    object_class_property_add(oc, "snor-irq-delay-ns", "uint32",
                              &uint32_type_info,
                              au491_get_irq_delay, au491_set_irq_delay,
                              NULL, (void *)offsetof(AU491MachineState,
                                                     snor_irq_delay_ns));
    object_class_property_set_description(oc, "snor-irq-delay-ns",
        "Virtual ns between SNOR DMA completion and its interrupt "
        "(default 10000; 0 raises it inside the CONFIG write)");
}

static void au491_class_init(ObjectClass *oc, const void *data)
{
    au491_machine_init(MACHINE_CLASS(oc));
}

static const TypeInfo au491_machine_typeinfo = {
    .name = MACHINE_TYPE_NAME("mhi2-au491"),
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(AU491MachineState),
    .instance_init = au491_instance_init,
    .instance_finalize = au491_instance_finalize,
    .class_init = au491_class_init,
};

static void au491_machine_register_types(void)
{
    type_register_static(&au491_machine_typeinfo);
}

type_init(au491_machine_register_types)
