/*
 * Harman MHI2Q head unit (APQ8064, MMX2 board)
 *
 * Boots the QNX image filesystem that the unit's secondary boot loader
 * would load from eMMC: -bios takes the image without its MBN header and
 * signature, and the boot CPU starts at the image's pre-boot stub at
 * 0x80200000 in SVC mode with the MMU off.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "qapi/qapi-type-infos-common.h"
#include "qapi/visitor.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/qtest.h"
#include "hw/arm/apq8064.h"
#include "hw/misc/glbridge.h"
#include "hw/sd/sd.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "system/tcg.h"
#include "exec/icount.h"
#include "hw/core/qdev-properties-system.h"

/* Where the boot loader places the QNX image (MBN destination address). */
#define MHI2Q_IFS_LOAD_ADDR     0x80200000

typedef struct MHI2QMachineState {
    MachineState parent_obj;
    APQ8064State *soc;
    char *bct;
    uint32_t hw_platform;
    uint32_t platform_version;
    bool rpm;
    bool rcc;
} MHI2QMachineState;

/*
 * Shared memory (SMEM) that the boot loaders leave at the start of DDR, in
 * the layout QNX startup and the libsmem in qcsku read: fixed items (proc
 * comm, version words, heap info, heap table of contents and four small
 * items) followed by heap items that the table of contents points at. Each
 * table entry is { allocated, offset, size, reserved }.
 */
#define SMEM_SIZE               0x200000
#define SMEM_VERSION            0x40
#define SMEM_HEAP_INFO          0xc0
#define SMEM_HEAP_TOC           0xd0
#define SMEM_HEAP_TOC_ENTRIES   512
#define SMEM_HEAP_START         0x21c8

/* Version word of the modem boot loader; libsmem accepts 0x000bxxxx. */
#define SMEM_VERSION_SBL        7
#define SMEM_VERSION_VALUE      0x000b0000

#define SMEM_ID_BCT             12
#define SMEM_ID_SOCINFO         137

/*
 * socinfo, format 7. QNX startup builds its board ID from hw_platform and
 * platform_version and picks the CDT block that matches: platform 5,
 * version 1.0 select the MMX2 block, which puts the console on GSBI4 as the
 * boot scripts expect. The hw-platform and platform-version machine
 * options override them to try another block. The SoC id and version are
 * UNVERIFIED.
 */
#define SOCINFO_FORMAT          7
#define SOCINFO_ID_APQ8064      109
#define SOCINFO_VERSION         0x00020000
#define SOCINFO_HW_PLATFORM_MMX2 5
#define SOCINFO_PLATFORM_VER_MMX2 0x00010000
#define SOCINFO_SIZE            0x50

static void mhi2q_smem_add(uint8_t *smem, uint32_t *free_offset, unsigned id,
                           const void *data, size_t size)
{
    uint8_t *toc = smem + SMEM_HEAP_TOC + 16 * id;
    uint32_t aligned = ROUND_UP(size, 8);

    if (aligned > SMEM_SIZE - *free_offset) {
        error_report("SMEM item %u (%zu bytes) does not fit", id, size);
        exit(1);
    }
    memcpy(smem + *free_offset, data, size);
    stl_le_p(toc, 1);
    stl_le_p(toc + 4, *free_offset);
    stl_le_p(toc + 8, aligned);
    *free_offset += aligned;
}

/*
 * Build the SMEM the secondary boot loader would publish: socinfo, and
 * the board configuration table (BCT, a CDT holding SKU, project and serial
 * number) that it reads from the eMMC BCT partition, given here as a file.
 */
static void mhi2q_load_smem(MHI2QMachineState *ms)
{
    g_autofree uint8_t *smem = g_malloc0(SMEM_SIZE);
    uint8_t socinfo[SOCINFO_SIZE] = { 0 };
    uint32_t free_offset = SMEM_HEAP_START;

    stl_le_p(smem + SMEM_VERSION + 4 * SMEM_VERSION_SBL, SMEM_VERSION_VALUE);

    stl_le_p(socinfo + 0, SOCINFO_FORMAT);
    stl_le_p(socinfo + 4, SOCINFO_ID_APQ8064);
    stl_le_p(socinfo + 8, SOCINFO_VERSION);
    stl_le_p(socinfo + 52, ms->hw_platform);
    stl_le_p(socinfo + 56, ms->platform_version);
    mhi2q_smem_add(smem, &free_offset, SMEM_ID_SOCINFO, socinfo,
                   sizeof(socinfo));

    if (ms->bct) {
        g_autofree gchar *bct = NULL;
        gsize size;

        if (!g_file_get_contents(ms->bct, &bct, &size, NULL)) {
            error_report("cannot read BCT %s", ms->bct);
            exit(1);
        }
        mhi2q_smem_add(smem, &free_offset, SMEM_ID_BCT, bct, size);
    }

    stl_le_p(smem + SMEM_HEAP_INFO, 1);
    stl_le_p(smem + SMEM_HEAP_INFO + 4, free_offset);
    stl_le_p(smem + SMEM_HEAP_INFO + 8, SMEM_SIZE - free_offset);
    rom_add_blob_fixed("mhi2q-smem", smem, free_offset, APQ8064_DDR_BASE);
}

static char *mhi2q_get_bct(Object *obj, Error **errp)
{
    return g_strdup(((MHI2QMachineState *)obj)->bct);
}

static void mhi2q_set_bct(Object *obj, const char *value, Error **errp)
{
    MHI2QMachineState *ms = (MHI2QMachineState *)obj;

    g_free(ms->bct);
    ms->bct = g_strdup(value);
}

static void mhi2q_get_u32(Object *obj, Visitor *v, const char *name,
                          void *opaque, Error **errp)
{
    visit_type_uint32(v, name, (uint32_t *)((char *)obj + (uintptr_t)opaque),
                      errp);
}

static void mhi2q_set_u32(Object *obj, Visitor *v, const char *name,
                          void *opaque, Error **errp)
{
    visit_type_uint32(v, name, (uint32_t *)((char *)obj + (uintptr_t)opaque),
                      errp);
}

static void mhi2q_instance_init(Object *obj)
{
    MHI2QMachineState *ms = (MHI2QMachineState *)obj;

    ms->hw_platform = SOCINFO_HW_PLATFORM_MMX2;
    ms->platform_version = SOCINFO_PLATFORM_VER_MMX2;
}

static void mhi2q_reset(void *opaque)
{
    MHI2QMachineState *ms = opaque;

    /*
     * The secure boot chain leaves the CPUs in non-secure SVC with the
     * TrustZone monitor installed; qcom-scm plays that monitor.
     */
    for (int i = 0; i < APQ8064_NUM_CPUS; i++) {
        ARMCPU *cpu = &ms->soc->cpus[i];

        cpu_reset(CPU(cpu));
        arm_emulate_firmware_reset(CPU(cpu), 1);
        /* Let the non-secure kernel mask FIQs and aborts itself. */
        cpu->env.cp15.scr_el3 |= SCR_FW | SCR_AW;
        cpu->env.cp15.mvbar = APQ8064_SCM;
    }
    cpu_set_pc(CPU(&ms->soc->cpus[0]), MHI2Q_IFS_LOAD_ADDR);
}

static void mhi2q_init(MachineState *machine)
{
    MHI2QMachineState *ms = (MHI2QMachineState *)machine;
    uint8_t *image;
    gsize size;

    /* qtest runs no guest code, so it may start the board without firmware. */
    if (!machine->firmware && !qtest_enabled()) {
        error_report("mhi2q requires -bios <QNX image without MBN header>");
        exit(1);
    }

    /*
     * TEMPORARY: single-threaded (round-robin) TCG livelocks QNX before
     * the secondary CPUs check in. Every qemu_cpu_kick() exits the running
     * vCPU (rr_kick_vcpu_thread()), and QNX answers each CPU0 tick with an
     * IPI to the other CPUs, so CPU0 never gets past its tick handler.
     * -icount ties the tick to executed instructions and avoids it.
     * Remove once round-robin TCG no longer preempts the running vCPU on
     * every kick (accel/tcg/tcg-accel-ops-rr.c).
     */
    if (tcg_enabled() && !qemu_tcg_mttcg_enabled() && !icount_enabled()) {
        warn_report("mhi2q: -accel tcg,thread=single without -icount hangs "
                    "QNX at SMP start-up; add -icount shift=auto");
    }

    ms->soc = APQ8064(object_new(TYPE_APQ8064));
    object_property_add_child(OBJECT(machine), "soc", OBJECT(ms->soc));
    qdev_prop_set_uint64(DEVICE(ms->soc), "ram-size", machine->ram_size);
    qdev_prop_set_bit(DEVICE(ms->soc), "rpm", ms->rpm);
    qdev_prop_set_bit(DEVICE(ms->soc), "pcie", ms->rcc);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ms->soc), &error_fatal);

    memory_region_add_subregion(get_system_memory(), APQ8064_DDR_BASE,
                                machine->ram);

    if (machine->firmware) {
        if (!g_file_get_contents(machine->firmware, (gchar **)&image, &size,
                                 NULL) ||
            size > machine->ram_size -
                   (MHI2Q_IFS_LOAD_ADDR - APQ8064_DDR_BASE)) {
            error_report("cannot load QNX image %s", machine->firmware);
            exit(1);
        }
        rom_add_blob_fixed("mhi2q-ifs", image, size, MHI2Q_IFS_LOAD_ADDR);
        g_free(image);
    }
    mhi2q_load_smem(ms);

    /* eMMC on SDC1, from -drive if=sd,index=0 (GPT image). */
    {
        DriveInfo *di = drive_get(IF_SD, 0, 0);
        DeviceState *emmc = qdev_new(TYPE_EMMC);

        if (di) {
            qdev_prop_set_drive(emmc, "drive", blk_by_legacy_dinfo(di));
        }
        qdev_realize_and_unref(emmc, qdev_get_child_bus(DEVICE(&ms->soc->sdc1),
                                                        "sd-bus"),
                               &error_fatal);
    }

    /*
     * SD card slots: -drive if=sd,index=1 is a card in the slot on SDC2
     * (devb-sdmmc "sdio idx=1"), index=2 one on SDC3 (idx=2). A slot with
     * no drive stays empty.
     */
    {
        QcomSdccState *slots[] = { &ms->soc->sdc2, &ms->soc->sdc3 };

        for (int i = 0; i < ARRAY_SIZE(slots); i++) {
            DriveInfo *di = drive_get_by_index(IF_SD, i + 1);
            DeviceState *card;

            if (!di) {
                continue;
            }
            card = qdev_new(TYPE_SD_CARD);
            qdev_prop_set_drive(card, "drive", blk_by_legacy_dinfo(di));
            qdev_realize_and_unref(card,
                                   qdev_get_child_bus(DEVICE(slots[i]),
                                                      "sd-bus"),
                                   &error_fatal);
        }
    }

    /* Optional host GLES bridge, enabled by -chardev ...,id=glbridge. */
    glbridge_create_if_requested();

    qemu_register_reset(mhi2q_reset, ms);
}

static bool mhi2q_get_rpm(Object *obj, Error **errp)
{
    return ((MHI2QMachineState *)obj)->rpm;
}

static void mhi2q_set_rpm(Object *obj, bool value, Error **errp)
{
    ((MHI2QMachineState *)obj)->rpm = value;
}

static bool mhi2q_get_rcc(Object *obj, Error **errp)
{
    return ((MHI2QMachineState *)obj)->rcc;
}

static void mhi2q_set_rcc(Object *obj, bool value, Error **errp)
{
    ((MHI2QMachineState *)obj)->rcc = value;
}

static void mhi2q_machine_init(MachineClass *mc)
{
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-a15"),
        NULL
    };

    object_class_property_add_str(OBJECT_CLASS(mc), "bct",
                                  mhi2q_get_bct, mhi2q_set_bct);
    object_class_property_set_description(OBJECT_CLASS(mc), "bct",
        "Board configuration table (CDT) published in SMEM item 12");
    object_class_property_add(OBJECT_CLASS(mc), "hw-platform", "uint32",
        &uint32_type_info,
        mhi2q_get_u32, mhi2q_set_u32, NULL,
        (void *)offsetof(MHI2QMachineState, hw_platform));
    object_class_property_set_description(OBJECT_CLASS(mc), "hw-platform",
        "socinfo hw_platform (selects the startup CDT block; 5 = MMX2)");
    object_class_property_add(OBJECT_CLASS(mc), "platform-version", "uint32",
        &uint32_type_info,
        mhi2q_get_u32, mhi2q_set_u32, NULL,
        (void *)offsetof(MHI2QMachineState, platform_version));
    object_class_property_set_description(OBJECT_CLASS(mc),
        "platform-version",
        "socinfo platform_version, major << 16 | minor (MMX2: 0x10000)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "rpm",
                                   mhi2q_get_rpm, mhi2q_set_rpm);
    object_class_property_set_description(OBJECT_CLASS(mc), "rpm",
        "Acknowledge RPM requests so qcore serves /dev/npa (default off; "
        "the eMMC driver then hangs on PMIC GPIO)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "rcc",
                                   mhi2q_get_rcc, mhi2q_set_rcc);
    object_class_property_set_description(OBJECT_CLASS(mc), "rcc",
        "PCIe root complex with the RCC companion endpoint (-nic, "
        "-chardev id=rcceth/mostvideo as on mhi2; default off)");
    mc->desc = "Harman MHI2Q head unit (Qualcomm APQ8064)";
    mc->init = mhi2q_init;
    mc->min_cpus = APQ8064_NUM_CPUS;
    mc->max_cpus = APQ8064_NUM_CPUS;
    mc->default_cpus = APQ8064_NUM_CPUS;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    mc->valid_cpu_types = valid_cpu_types;
    /* DDR size of the unit is UNVERIFIED; 2 GiB fills the EBI1 window. */
    mc->default_ram_size = 2 * GiB;
    mc->default_ram_id = "mhi2q.ram";
    mc->block_default_type = IF_SD;
    mc->units_per_default_bus = 1;
    /*
     * No CD-ROM: QEMU would add an empty one at index 2 of the default
     * interface, which is the SD card slot on SDC3.
     */
    mc->no_cdrom = 1;
}

static void mhi2q_class_init(ObjectClass *oc, const void *data)
{
    mhi2q_machine_init(MACHINE_CLASS(oc));
}

static const TypeInfo mhi2q_machine_info = {
    .name = MACHINE_TYPE_NAME("mhi2q"),
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(MHI2QMachineState),
    .instance_init = mhi2q_instance_init,
    .class_init = mhi2q_class_init,
};

static void mhi2q_register_types(void)
{
    type_register_static(&mhi2q_machine_info);
}

type_init(mhi2q_register_types)
