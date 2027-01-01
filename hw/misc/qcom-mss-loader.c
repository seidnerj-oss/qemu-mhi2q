/*
 * What starts the modem DSP of a Qualcomm chip: its boot ROM and the small
 * program (MBA) that checks the modem's image.
 *
 * The "qcom_q6v5_mss" driver of Linux describes the registers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "elf.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/qcom-mss-loader.h"
#include "hw/misc/qcom-proc-link.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "trace.h"

enum {
    REG_MBA_IMAGE,              /* address of the MBA */
    REG_PBL_STATUS,             /* of the boot ROM */
    REG_MBA_COMMAND,
    REG_MBA_STATUS,
    REG_METADATA,               /* address of the headers of the image */
    REG_CODE_START,
    REG_CODE_LENGTH,            /* loaded so far */
};

#define PBL_SUCCESS             1

#define COMMAND_METADATA_READY  1
#define COMMAND_LOAD_READY      2

#define MBA_READY               1
#define MBA_METADATA_OK         3
#define MBA_IMAGE_OK            4
#define MBA_ERROR               UINT32_MAX

/* This type of segment holds the hashes of the others and is not loaded. */
#define SEGMENT_TYPE(flags)     extract32(flags, 24, 3)
#define SEGMENT_TYPE_HASH       2
#define MAX_SEGMENTS            64

/* Find the entry point and the size of the image. */
static bool read_metadata(QcomMssLoaderState *s)
{
    AddressSpace *as = &address_space_memory;
    hwaddr addr = s->regs[REG_METADATA];
    Elf32_Ehdr eh;
    Elf32_Phdr ph[MAX_SEGMENTS];
    int count;

    if (address_space_read(as, addr, MEMTXATTRS_UNSPECIFIED, &eh,
                           sizeof(eh)) != MEMTX_OK ||
        memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
        eh.e_ident[EI_CLASS] != ELFCLASS32) {
        return false;
    }
    count = le16_to_cpu(eh.e_phnum);
    if (count > MAX_SEGMENTS ||
        address_space_read(as, addr + le32_to_cpu(eh.e_phoff),
                           MEMTXATTRS_UNSPECIFIED, ph,
                           count * sizeof(ph[0])) != MEMTX_OK) {
        return false;
    }
    s->entry = le32_to_cpu(eh.e_entry);
    s->image_size = 0;
    for (int i = 0; i < count; i++) {
        if (le32_to_cpu(ph[i].p_type) == PT_LOAD &&
            SEGMENT_TYPE(le32_to_cpu(ph[i].p_flags)) != SEGMENT_TYPE_HASH) {
            s->image_size += le32_to_cpu(ph[i].p_memsz);
        }
    }
    return s->image_size != 0;
}

static void check_image(QcomMssLoaderState *s)
{
    if (s->regs[REG_MBA_STATUS] == MBA_METADATA_OK &&
        s->regs[REG_MBA_COMMAND] == COMMAND_LOAD_READY &&
        s->regs[REG_CODE_LENGTH] >= s->image_size) {
        s->regs[REG_MBA_STATUS] = MBA_IMAGE_OK;
        trace_qcom_mss_loader_start(s->entry, s->image_size);
        if (s->link) {
            qcom_proc_link_boot(s->link, s->entry);
        }
    }
}

static uint64_t loader_read(void *opaque, hwaddr addr, unsigned size)
{
    QcomMssLoaderState *s = opaque;

    return s->regs[addr / 4];
}

static void loader_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    QcomMssLoaderState *s = opaque;

    trace_qcom_mss_loader_write(addr, val);
    switch (addr / 4) {
    case REG_MBA_IMAGE:
        /* The DSP starts again with this program. */
        memset(s->regs, 0, sizeof(s->regs));
        s->regs[REG_MBA_IMAGE] = val;
        s->regs[REG_PBL_STATUS] = PBL_SUCCESS;
        s->regs[REG_MBA_STATUS] = MBA_READY;
        break;
    case REG_MBA_COMMAND:
        s->regs[REG_MBA_COMMAND] = val;
        if (val == COMMAND_METADATA_READY) {
            s->regs[REG_MBA_STATUS] = read_metadata(s) ? MBA_METADATA_OK :
                                                         MBA_ERROR;
        }
        check_image(s);
        break;
    case REG_CODE_LENGTH:
        s->regs[REG_CODE_LENGTH] = val;
        check_image(s);
        break;
    case REG_PBL_STATUS:
    case REG_MBA_STATUS:
    case REG_METADATA:
    case REG_CODE_START:
        s->regs[addr / 4] = val;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-mss-loader: write 0x%02" HWADDR_PRIx
                      " value 0x%08" PRIx64 "\n", addr, val);
        s->regs[addr / 4] = val;
        break;
    }
}

static const MemoryRegionOps loader_ops = {
    .read = loader_read,
    .write = loader_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void qcom_mss_loader_reset_hold(Object *obj, ResetType type)
{
    QcomMssLoaderState *s = QCOM_MSS_LOADER(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->entry = 0;
    s->image_size = 0;
}

static void qcom_mss_loader_init(Object *obj)
{
    QcomMssLoaderState *s = QCOM_MSS_LOADER(obj);

    memory_region_init_io(&s->mmio, obj, &loader_ops, s, TYPE_QCOM_MSS_LOADER,
                          QCOM_MSS_LOADER_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static const Property qcom_mss_loader_properties[] = {
    DEFINE_PROP_LINK("link", QcomMssLoaderState, link, TYPE_QCOM_PROC_LINK,
                     DeviceState *),
};

static const VMStateDescription vmstate_qcom_mss_loader = {
    .name = TYPE_QCOM_MSS_LOADER,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomMssLoaderState,
                             QCOM_MSS_LOADER_SIZE / 4),
        VMSTATE_UINT32(entry, QcomMssLoaderState),
        VMSTATE_UINT32(image_size, QcomMssLoaderState),
        VMSTATE_END_OF_LIST()
    },
};

static void qcom_mss_loader_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->vmsd = &vmstate_qcom_mss_loader;
    rc->phases.hold = qcom_mss_loader_reset_hold;
    device_class_set_props(dc, qcom_mss_loader_properties);
}

static const TypeInfo qcom_mss_loader_types[] = {
    {
        .name = TYPE_QCOM_MSS_LOADER,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomMssLoaderState),
        .instance_init = qcom_mss_loader_init,
        .class_init = qcom_mss_loader_class_init,
    },
};

DEFINE_TYPES(qcom_mss_loader_types)
