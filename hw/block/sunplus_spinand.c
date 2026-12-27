/*
 * Sunplus SPI-NAND controller and BCH engine
 *
 * The controller runs single SPI-NAND commands ("user commands") and
 * DMA page transfers between the flash and memory.  The attached flash
 * is a fixed 256 MiB part (2 KiB pages, 128-byte spare area, 64 pages
 * per block) whose ID the guest driver recognizes.
 *
 * Controller registers (offsets from the base):
 *   0x00 CTRL       bit31 busy, bits 15:8 user command opcode,
 *                   bit2 write direction
 *   0x04 TIMING     stored
 *   0x08 PAGE_ADDR  row (page index) or feature address
 *   0x0c DATA       user command data (ID bytes, feature value)
 *   0x10 STATUS     device status byte after program/erase (0 = ok)
 *   0x14 AUTO_CFG   bit21 run user command, bit20 page read,
 *                   bit17 start DMA (reads back 0 when done),
 *                   bit0 page program
 *   0x18 CFG0       bits 15:0 DMA length
 *   0x1c-0x20       CFG1, CFG2 (stored)
 *   0x34 MEM_ADDR   DMA memory address
 *   0x3c COL_ADDR   byte offset inside the page (spare follows data)
 *   0x44 INT_MASK   set bits mask interrupts
 *   0x48 INT_STS    bit2 user command done, bit1 DMA done; write 1 clears
 *
 * Every operation completes at once.  The flash contents come from a
 * raw image of the data area; the spare area starts as all 0xff.
 * Writes change only the in-memory copy, never the image file.
 *
 * BCH engine: decode and encode report success with no bit errors, so
 * page data passes through unchanged.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "system/block-backend.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"

#define TYPE_SUNPLUS_SPINAND "sunplus-spinand"
OBJECT_DECLARE_SIMPLE_TYPE(SunplusSpinandState, SUNPLUS_SPINAND)

#define TYPE_SUNPLUS_BCH "sunplus-bch"
OBJECT_DECLARE_SIMPLE_TYPE(SunplusBchState, SUNPLUS_BCH)

#define NAND_ID0        0x98    /* manufacturer */
#define NAND_ID1        0xeb    /* device: 256 MiB, 2 KiB pages */
#define NAND_PAGE       2048
#define NAND_OOB        128
#define NAND_PAGES      (256 * MiB / NAND_PAGE)
#define NAND_BLOCK_PAGES 64
#define NAND_DATA_SIZE  ((uint64_t)NAND_PAGES * NAND_PAGE)
#define NAND_OOB_SIZE   ((uint64_t)NAND_PAGES * NAND_OOB)

#define R_CTRL          (0x00 / 4)
#define R_PAGE_ADDR     (0x08 / 4)
#define R_DATA          (0x0c / 4)
#define R_STATUS        (0x10 / 4)
#define R_AUTO_CFG      (0x14 / 4)
#define R_CFG0          (0x18 / 4)
#define R_MEM_ADDR      (0x34 / 4)
#define R_COL_ADDR      (0x3c / 4)
#define R_INT_MASK      (0x44 / 4)
#define R_INT_STS       (0x48 / 4)
#define NAND_NREGS      (0x54 / 4)  /* resource size in the board file */

#define CTRL_BUSY       (1u << 31)
#define CTRL_WRITE      (1u << 2)
#define AUTO_USR_CMD    (1u << 21)
#define AUTO_READCACHE  (1u << 20)
#define AUTO_DMA        (1u << 17)
#define AUTO_PRGMLOAD   (1u << 0)
#define INT_PIO_DONE    (1u << 2)
#define INT_DMA_DONE    (1u << 1)

struct SunplusSpinandState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    BlockBackend *blk;
    uint32_t regs[NAND_NREGS];
    uint8_t features[256];
    /* Flash contents, not mapped for the guest: all pages, then all spares */
    MemoryRegion flash;
};

static void spinand_update_irq(SunplusSpinandState *s)
{
    qemu_set_irq(s->irq, !!(s->regs[R_INT_STS] & ~s->regs[R_INT_MASK] &
                            (INT_PIO_DONE | INT_DMA_DONE)));
}

/*
 * Offset in the flash contents of byte @col of page @row, where the spare
 * area follows the data. @col is below NAND_PAGE + NAND_OOB.
 */
static uint64_t spinand_offset(uint32_t row, uint32_t col)
{
    row %= NAND_PAGES;
    if (col < NAND_PAGE) {
        return (uint64_t)row * NAND_PAGE + col;
    }
    return NAND_DATA_SIZE + (uint64_t)row * NAND_OOB + (col - NAND_PAGE);
}

static void spinand_erase(SunplusSpinandState *s, uint64_t offset,
                          uint64_t len)
{
    memset((uint8_t *)memory_region_get_ram_ptr(&s->flash) + offset, 0xff,
           len);
    memory_region_set_dirty(&s->flash, offset, len);
}

static void spinand_dma(SunplusSpinandState *s, bool to_flash)
{
    uint32_t row = s->regs[R_PAGE_ADDR];
    uint32_t col = s->regs[R_COL_ADDR] & 0xffff;
    uint32_t len = s->regs[R_CFG0] & 0xffff;
    hwaddr addr = s->regs[R_MEM_ADDR];
    uint8_t *flash = memory_region_get_ram_ptr(&s->flash);
    uint8_t buf[NAND_PAGE + NAND_OOB];
    MemTxResult res;
    uint32_t i;

    if (col + len > sizeof(buf)) {
        qemu_log_mask(LOG_GUEST_ERROR, "sunplus-spinand: DMA col %u len %u "
                      "past the page\n", col, len);
        len = col < sizeof(buf) ? sizeof(buf) - col : 0;
    }
    if (to_flash) {
        res = address_space_read(&address_space_memory, addr,
                                 MEMTXATTRS_UNSPECIFIED, buf, len);
        for (i = 0; res == MEMTX_OK && i < len; i++) {
            uint64_t offset = spinand_offset(row, col + i);

            flash[offset] &= buf[i];
            memory_region_set_dirty(&s->flash, offset, 1);
        }
    } else {
        for (i = 0; i < len; i++) {
            buf[i] = flash[spinand_offset(row, col + i)];
        }
        res = address_space_write(&address_space_memory, addr,
                                  MEMTXATTRS_UNSPECIFIED, buf, len);
    }
    if (res != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "sunplus-spinand: DMA to or from "
                      "0x%" HWADDR_PRIx " failed\n", addr);
    }
    s->regs[R_STATUS] = 0;
    s->regs[R_INT_STS] |= INT_DMA_DONE;
}

static void spinand_user_cmd(SunplusSpinandState *s)
{
    uint32_t ctrl = s->regs[R_CTRL];
    uint8_t op = (ctrl >> 8) & 0xff;
    uint32_t addr = s->regs[R_PAGE_ADDR];

    switch (op) {
    case 0xff:          /* reset */
    case 0x06:          /* write enable */
    case 0x04:          /* write disable */
        break;
    case 0x9f:          /* read ID */
        s->regs[R_DATA] = NAND_ID0 | (NAND_ID1 << 8);
        break;
    case 0x0f:          /* get feature */
        s->regs[R_DATA] = s->features[addr & 0xff];
        break;
    case 0x1f:          /* set feature */
        if ((addr & 0xff) != 0xc0) {
            s->features[addr & 0xff] = s->regs[R_DATA];
        }
        break;
    case 0xd8: {        /* block erase */
        uint32_t first = (addr % NAND_PAGES) & ~(NAND_BLOCK_PAGES - 1);

        spinand_erase(s, spinand_offset(first, 0),
                      NAND_BLOCK_PAGES * NAND_PAGE);
        spinand_erase(s, spinand_offset(first, NAND_PAGE),
                      NAND_BLOCK_PAGES * NAND_OOB);
        break;
    }
    default:
        qemu_log_mask(LOG_UNIMP, "sunplus-spinand: command 0x%02x (%s)\n",
                      op, ctrl & CTRL_WRITE ? "write" : "read");
        break;
    }
    s->regs[R_STATUS] = 0;
    s->regs[R_INT_STS] |= INT_PIO_DONE;
}

static uint64_t spinand_read(void *opaque, hwaddr offset, unsigned size)
{
    SunplusSpinandState *s = opaque;
    uint32_t idx = offset / 4;

    if (idx >= NAND_NREGS) {
        return 0;
    }
    if (idx == R_CTRL) {
        return s->regs[R_CTRL] & ~CTRL_BUSY;
    }
    return s->regs[idx];
}

static void spinand_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    SunplusSpinandState *s = opaque;
    uint32_t idx = offset / 4;

    if (idx >= NAND_NREGS) {
        return;
    }
    switch (idx) {
    case R_INT_STS:
        s->regs[R_INT_STS] &= ~value;
        break;
    case R_AUTO_CFG:
        s->regs[R_AUTO_CFG] = value & ~(AUTO_USR_CMD | AUTO_DMA);
        if (value & AUTO_USR_CMD) {
            spinand_user_cmd(s);
        }
        if (value & AUTO_DMA) {
            if (value & AUTO_PRGMLOAD) {
                spinand_dma(s, true);
            } else if (value & AUTO_READCACHE) {
                spinand_dma(s, false);
            } else {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "sunplus-spinand: DMA without a direction\n");
            }
        }
        break;
    default:
        s->regs[idx] = value;
        break;
    }
    spinand_update_irq(s);
}

static const MemoryRegionOps spinand_ops = {
    .read = spinand_read,
    .write = spinand_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void spinand_reset(DeviceState *dev)
{
    SunplusSpinandState *s = SUNPLUS_SPINAND(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[R_INT_MASK] = 0xff;
    memset(s->features, 0, sizeof(s->features));
    spinand_update_irq(s);
}

static void spinand_realize(DeviceState *dev, Error **errp)
{
    SunplusSpinandState *s = SUNPLUS_SPINAND(dev);

    if (!memory_region_init_ram(&s->flash, OBJECT(dev), "sunplus-spinand.flash",
                                NAND_DATA_SIZE + NAND_OOB_SIZE, errp)) {
        return;
    }
    spinand_erase(s, 0, NAND_DATA_SIZE + NAND_OOB_SIZE);
    if (s->blk) {
        int64_t len = blk_getlength(s->blk);

        if (len < 0 || len > NAND_DATA_SIZE) {
            error_setg(errp, "sunplus-spinand: image must be at most "
                       "%" PRIu64 " bytes", NAND_DATA_SIZE);
            return;
        }
        if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ, BLK_PERM_ALL,
                         errp) < 0) {
            return;
        }
        if (blk_pread(s->blk, 0, len, memory_region_get_ram_ptr(&s->flash),
                      0) < 0) {
            error_setg(errp, "sunplus-spinand: cannot read the image");
            return;
        }
    }
}

static const VMStateDescription vmstate_spinand = {
    .name = TYPE_SUNPLUS_SPINAND,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, SunplusSpinandState, NAND_NREGS),
        VMSTATE_UINT8_ARRAY(features, SunplusSpinandState, 256),
        VMSTATE_END_OF_LIST()
    }
};

static const Property spinand_props[] = {
    DEFINE_PROP_DRIVE("drive", SunplusSpinandState, blk),
};

static void spinand_init(Object *obj)
{
    SunplusSpinandState *s = SUNPLUS_SPINAND(obj);

    memory_region_init_io(&s->iomem, obj, &spinand_ops, s,
                          TYPE_SUNPLUS_SPINAND, NAND_NREGS * 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void spinand_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = spinand_realize;
    device_class_set_legacy_reset(dc, spinand_reset);
    dc->vmsd = &vmstate_spinand;
    device_class_set_props(dc, spinand_props);
}

/* BCH engine */

#define B_CR0           (0x00 / 4)
#define B_ISR           (0x0c / 4)
#define B_SRR           (0x10 / 4)
#define B_IER           (0x14 / 4)
#define B_SR            (0x18 / 4)
#define BCH_NREGS       (0x34 / 4)

#define CR0_START       (1u << 0)
#define ISR_BCH         (1u << 0)
#define IER_DONE        (1u << 0)
#define SR_DONE         (1u << 0)

struct SunplusBchState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint32_t regs[BCH_NREGS];
};

static void bch_update_irq(SunplusBchState *s)
{
    qemu_set_irq(s->irq, (s->regs[B_ISR] & ISR_BCH) &&
                         !(s->regs[B_IER] & IER_DONE));
}

static uint64_t bch_read(void *opaque, hwaddr offset, unsigned size)
{
    SunplusBchState *s = opaque;

    return offset / 4 < BCH_NREGS ? s->regs[offset / 4] : 0;
}

static void bch_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    SunplusBchState *s = opaque;
    uint32_t idx = offset / 4;

    switch (idx) {
    case B_SRR:
        break;                  /* reset finishes at once, reads 0 */
    case B_ISR:
    case B_SR:
        s->regs[idx] &= ~value;
        break;
    case B_CR0:
        s->regs[B_CR0] = value & ~CR0_START;
        if (value & CR0_START) {
            s->regs[B_SR] = SR_DONE;    /* no bit errors, nothing failed */
            s->regs[B_ISR] |= ISR_BCH;
        }
        break;
    default:
        if (idx < BCH_NREGS) {
            s->regs[idx] = value;
        }
        break;
    }
    bch_update_irq(s);
}

static const MemoryRegionOps bch_ops = {
    .read = bch_read,
    .write = bch_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bch_reset(DeviceState *dev)
{
    SunplusBchState *s = SUNPLUS_BCH(dev);

    memset(s->regs, 0, sizeof(s->regs));
    bch_update_irq(s);
}

static const VMStateDescription vmstate_bch = {
    .name = TYPE_SUNPLUS_BCH,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, SunplusBchState, BCH_NREGS),
        VMSTATE_END_OF_LIST()
    }
};

static void bch_init(Object *obj)
{
    SunplusBchState *s = SUNPLUS_BCH(obj);

    memory_region_init_io(&s->iomem, obj, &bch_ops, s, TYPE_SUNPLUS_BCH,
                          0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void bch_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, bch_reset);
    dc->vmsd = &vmstate_bch;
}

static const TypeInfo sunplus_nand_types[] = {
    {
        .name = TYPE_SUNPLUS_SPINAND,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SunplusSpinandState),
        .instance_init = spinand_init,
        .class_init = spinand_class_init,
    }, {
        .name = TYPE_SUNPLUS_BCH,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SunplusBchState),
        .instance_init = bch_init,
        .class_init = bch_class_init,
    },
};

DEFINE_TYPES(sunplus_nand_types)
