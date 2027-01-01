/*
 * Qualcomm QPIC NAND flash controller, with one flash chip behind it.
 *
 * Guests program the controller through its BAM: command descriptors write
 * the registers and read the results, and two more pipes carry the data.  A
 * page is transferred in codewords, one for each write to EXEC_CMD.  Commands
 * wait until the data of the codeword before them has been moved.  See the
 * "qcom,nandc" driver of Linux for the registers.
 *
 * The image holds the chip as it is: each page with its spare bytes, and in it
 * the codewords with their bad block bytes and parity.  The number of blocks
 * follows from its size.  Without an image there is no chip.
 *
 * Not modeled: the error correction.  Parity bytes are written as zero and
 * never checked.  Reads only tell an erased codeword from a written one.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/block/qcom_qpic_nand.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "trace.h"

#define R_FLASH_CMD             0x000
#define R_ADDR0                 0x004
#define R_ADDR1                 0x008
#define R_CHIP_SELECT           0x00c
#define R_EXEC_CMD              0x010
#define R_FLASH_STATUS          0x014
#define R_BUFFER_STATUS         0x018
#define R_DEV0_CFG0             0x020
#define R_DEV0_CFG1             0x024
#define R_DEV0_ECC_CFG          0x028
#define R_DEV1_CFG0             0x030
#define R_DEV1_CFG1             0x034
#define R_READ_ID               0x040
#define R_READ_STATUS           0x044
#define R_READ_ID2              0x048
#define R_DEV_CMD0              0x0a0
#define R_DEV_CMD1              0x0a4
#define R_DEV_CMD2              0x0a8
#define R_DEV_CMD_VLD           0x0ac
#define R_ERASED_DETECT_CFG     0x0e8
#define R_ERASED_DETECT_STATUS  0x0ec
#define R_ECC_BUF_CFG           0x0f0
#define R_CTRL                  0xf00
#define R_VERSION               0xf08
#define R_READ_LOCATION_0       0xf20
#define R_READ_LOCATION_3       0xf2c

#define FLASH_CMD_OP_MASK       0xf
#define OP_PAGE_READ            0x2
#define OP_PAGE_READ_ECC        0x3
#define OP_PAGE_READ_ALL        0x4 /* with the spare bytes */
#define OP_ONFI_READ            0x5
#define OP_PROGRAM              0x6
#define OP_PROGRAM_ECC          0x7
#define OP_BLOCK_ERASE          0xa
#define OP_FETCH_ID             0xb
#define OP_RESET_DEVICE         0xd

#define EXEC_START              BIT(0)

#define FLASH_STATUS_OP_ERR     BIT(4)
#define FLASH_STATUS_READY      BIT(5)
#define FLASH_STATUS_LEFT_SHIFT 12 /* codewords of the page still to come */
#define FLASH_STATUS_DEV_SHIFT  16
/* Status byte of the chip: ready, and not write protected */
#define CHIP_STATUS             0xe0
#define CHIP_STATUS_FAIL        BIT(0)

#define BUFFER_STATUS_UNCORRECTABLE BIT(8)

#define CFG0_LAST_CODEWORD(v)   extract32(v, 6, 3)
#define CFG0_DATA_SIZE(v)       extract32(v, 9, 10)
#define CFG0_SPARE_SIZE(v)      extract32(v, 23, 4)
#define CFG1_ECC_DISABLE        BIT(0)
#define CFG1_WIDE               BIT(1)
#define CFG1_BAD_BLOCK_BYTE(v)  extract32(v, 6, 10)
#define CFG1_BAD_BLOCK_IN_SPARE BIT(16)
#define ECC_CFG_DISABLE         BIT(0)
#define ECC_CFG_PARITY_SIZE(v)  extract32(v, 8, 5)

#define ERASED_DETECT_RESET     BIT(0)
#define ERASED_CODEWORD         (BIT(4) | BIT(6))
#define ERASED_PAGE             (BIT(5) | BIT(7))

#define READ_LOCATION_OFFSET(v) extract32(v, 0, 16)
#define READ_LOCATION_SIZE(v)   extract32(v, 16, 15)
#define READ_LOCATION_LAST      BIT(31)

/* Commands of the chip */
#define CHIP_READ_ID            0x90
#define CHIP_ONFI_ID_ADDR       0x20
#define CHIP_ONFI_ID            0x49464e4f /* "ONFI" */

/* Pipes, counted from the first one in use */
#define PIPE_WRITE_DATA         0
#define PIPE_READ_DATA          1
#define PIPE_COMMANDS           2

#define ONFI_PAGE_SIZE          256

static bool nand_addr_is_valid(QcomQpicNandState *s, uint64_t page,
                               uint32_t column, uint32_t len)
{
    return page < (uint64_t)s->blocks * s->pages_per_block &&
           column + len <= s->page_size + s->spare_size;
}

static uint64_t nand_image_offset(QcomQpicNandState *s, uint64_t page,
                                  uint32_t column)
{
    return page * (s->page_size + s->spare_size) + column;
}

#define LOADER_DATA_SIZE        516
#define LOADER_CODEWORD_SIZE    532

bool qcom_qpic_nand_read_page(QcomQpicNandState *s, uint32_t page, void *buf,
                              uint32_t len)
{
    /* The chip's own bad block byte is the first one after the page. */
    uint32_t mark = s->page_size % LOADER_CODEWORD_SIZE;

    if (mark > LOADER_DATA_SIZE) {
        return false;
    }
    for (uint32_t done = 0, column = 0; done < len;
         column += LOADER_CODEWORD_SIZE) {
        uint8_t raw[LOADER_DATA_SIZE + 1];
        uint32_t n = MIN(len - done, LOADER_DATA_SIZE);

        if (!s->blk || !nand_addr_is_valid(s, page, column, sizeof(raw)) ||
            blk_pread(s->blk, nand_image_offset(s, page, column), sizeof(raw),
                      raw, 0) < 0) {
            return false;
        }
        memmove(raw + mark, raw + mark + 1, LOADER_DATA_SIZE - mark);
        memcpy(buf + done, raw, n);
        done += n;
    }
    return true;
}

/*
 * The flash partitions.  The boot loader keeps them in a block of the flash
 * whose first page names it, with the newest one having the highest age, and
 * copies the table on the second page to shared memory.  See the "qcomsmem"
 * partition parser of Linux for the table.
 */
#define PARTITION_BLOCKS        64  /* to search */
#define PARTITION_BLOCK_MAGIC1  0xfe569fac
#define PARTITION_BLOCK_MAGIC2  0xcd7f127a
#define PARTITION_TABLE_MAGIC1  0x55ee73aa
#define PARTITION_TABLE_MAGIC2  0xe35ebddb

typedef struct QEMU_PACKED PartitionTable {
    uint32_t magic1;
    uint32_t magic2;
    uint32_t version;
    uint32_t count;             /* in the block's first page: the age */
    struct QEMU_PACKED {
        char name[16];
        uint32_t offset;        /* in blocks, like the length */
        uint32_t length;
        uint8_t attributes[4];
    } entry[48];
} PartitionTable;

bool qcom_qpic_nand_find_partitions(QcomQpicNandState *s, void *buf)
{
    PartitionTable t;
    uint32_t age = 0;
    bool found = false;

    QEMU_BUILD_BUG_ON(sizeof(t) != QCOM_QPIC_NAND_PARTITIONS_SIZE);

    for (uint32_t i = 0; i < PARTITION_BLOCKS; i++) {
        uint32_t page = i * s->pages_per_block, this_age;

        if (!qcom_qpic_nand_read_page(s, page, &t, sizeof(t)) ||
            le32_to_cpu(t.magic1) != PARTITION_BLOCK_MAGIC1 ||
            le32_to_cpu(t.magic2) != PARTITION_BLOCK_MAGIC2) {
            continue;
        }
        this_age = le32_to_cpu(t.count);
        if ((found && this_age <= age) ||
            !qcom_qpic_nand_read_page(s, page + 1, &t, sizeof(t)) ||
            le32_to_cpu(t.magic1) != PARTITION_TABLE_MAGIC1 ||
            le32_to_cpu(t.magic2) != PARTITION_TABLE_MAGIC2) {
            continue;
        }
        memcpy(buf, &t, sizeof(t));
        age = this_age;
        found = true;
    }
    return found;
}

static uint64_t nand_page(QcomQpicNandState *s)
{
    return extract32(s->regs[R_ADDR0 / 4], 16, 16) |
           (uint64_t)extract32(s->regs[R_ADDR1 / 4], 0, 8) << 16;
}

static uint16_t onfi_crc(const uint8_t *p, size_t len)
{
    uint16_t crc = 0x4f4e;

    for (size_t i = 0; i < len; i++) {
        crc ^= p[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            crc = crc & 0x8000 ? (crc << 1) ^ 0x8005 : crc << 1;
        }
    }
    return crc;
}

static uint32_t nand_chip_id(QcomQpicNandState *s, uint8_t addr)
{
    return addr == CHIP_ONFI_ID_ADDR ? CHIP_ONFI_ID : s->chip_id;
}

/* The parameter page, as the ONFI specification defines it */
static void onfi_fill_page(QcomQpicNandState *s, uint8_t *p)
{
    memset(p, 0, ONFI_PAGE_SIZE);
    memcpy(p, "ONFI", 4);
    stw_le_p(p + 4, BIT(1));            /* revision 1.0 */
    strpadcpy((char *)p + 32, 12, "QEMU", ' ');
    strpadcpy((char *)p + 44, 20, "NAND", ' ');
    p[64] = s->chip_id & 0xff;
    stl_le_p(p + 80, s->page_size);
    stw_le_p(p + 84, s->spare_size);
    stl_le_p(p + 86, s->page_size / 4);
    stw_le_p(p + 90, s->spare_size / 4);
    stl_le_p(p + 92, s->pages_per_block);
    stl_le_p(p + 96, s->blocks);
    p[100] = 1;                         /* logical units */
    p[101] = 0x23;                      /* address cycles: 3 row, 2 column */
    p[102] = 1;                         /* bits per cell */
    p[107] = 1;                         /* valid blocks at the start */
    p[110] = 4;                         /* programs per page */
    p[112] = 8;                         /* bits of correction needed */
    stw_le_p(p + 129, BIT(0));          /* timing mode 0 */
    stw_le_p(p + 254, onfi_crc(p, 254));
}

static void nand_set_status(QcomQpicNandState *s, bool ok)
{
    uint32_t chip = CHIP_STATUS | (ok ? 0 : CHIP_STATUS_FAIL);

    s->regs[R_FLASH_STATUS / 4] = FLASH_STATUS_READY |
                                  chip << FLASH_STATUS_DEV_SHIFT |
                                  (ok ? 0 : FLASH_STATUS_OP_ERR);
    s->regs[R_READ_STATUS / 4] = chip;
    s->regs[R_BUFFER_STATUS / 4] = 0;
}

static bool nand_ecc_is_on(QcomQpicNandState *s)
{
    return !(s->regs[R_DEV0_ECC_CFG / 4] & ECC_CFG_DISABLE) &&
           !(s->regs[R_DEV0_CFG1 / 4] & CFG1_ECC_DISABLE);
}

/* Reads name it in the operation, and programming follows the setup. */
static bool nand_uses_ecc(QcomQpicNandState *s, uint32_t op)
{
    if (!nand_ecc_is_on(s)) {
        return false;
    }
    return op == OP_PAGE_READ_ECC || op == OP_PROGRAM || op == OP_PROGRAM_ECC;
}

/* User data, parity and spare bytes, with the bad block byte in one of them */
static uint32_t nand_codeword_size(QcomQpicNandState *s)
{
    uint32_t cfg0 = s->regs[R_DEV0_CFG0 / 4];

    return CFG0_DATA_SIZE(cfg0) + CFG0_SPARE_SIZE(cfg0) +
           ECC_CFG_PARITY_SIZE(s->regs[R_DEV0_ECC_CFG / 4]) +
           !(s->regs[R_DEV0_CFG1 / 4] & CFG1_BAD_BLOCK_IN_SPARE);
}

/* The largest values of the fields that add up to a codeword */
QEMU_BUILD_BUG_ON(QCOM_QPIC_NAND_BUFFER_SIZE < 0x3ff + 0xf + 0x1f + 1);

/* The bytes of a codeword that the guest sends or gets */
static uint32_t nand_transfer_size(QcomQpicNandState *s, uint32_t op)
{
    return nand_uses_ecc(s, op) ? CFG0_DATA_SIZE(s->regs[R_DEV0_CFG0 / 4]) :
                               nand_codeword_size(s);
}

static uint32_t nand_column(QcomQpicNandState *s)
{
    return extract32(s->regs[R_ADDR0 / 4], 0, 16) +
           s->codeword * nand_codeword_size(s);
}

/* The bytes of user data before the bad block byte */
static uint32_t nand_data_before_mark(QcomQpicNandState *s)
{
    uint32_t n = CFG1_BAD_BLOCK_BYTE(s->regs[R_DEV0_CFG1 / 4]);

    return MIN(n ? n - 1 : 0, CFG0_DATA_SIZE(s->regs[R_DEV0_CFG0 / 4]));
}

static bool nand_is_erased(const uint8_t *p, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) {
        if (p[i] != 0xff) {
            return false;
        }
    }
    return true;
}

static void nand_next_codeword(QcomQpicNandState *s)
{
    uint32_t last = CFG0_LAST_CODEWORD(s->regs[R_DEV0_CFG0 / 4]);

    if (s->codeword >= last) {
        s->codeword = 0;
    } else {
        s->regs[R_FLASH_STATUS / 4] |= (last - s->codeword) <<
                                       FLASH_STATUS_LEFT_SHIFT;
        s->codeword++;
    }
}

/* Queue the parts of @data that the READ_LOCATION registers select. */
static void nand_send(QcomQpicNandState *s, const uint8_t *data, uint32_t len)
{
    s->programming = false;
    s->buffer_len = 0;
    s->buffer_pos = 0;
    for (int reg = R_READ_LOCATION_0; reg <= R_READ_LOCATION_3; reg += 4) {
        uint32_t loc = s->regs[reg / 4];
        uint32_t offset = READ_LOCATION_OFFSET(loc);
        uint32_t size = READ_LOCATION_SIZE(loc);

        if (offset + size > len || s->buffer_len + size > sizeof(s->buffer)) {
            qemu_log_mask(LOG_GUEST_ERROR, "qcom-qpic-nand: read location 0x%08"
                          PRIx32 " outside of %" PRIu32 " bytes\n", loc, len);
            break;
        }
        memcpy(s->buffer + s->buffer_len, data + offset, size);
        s->buffer_len += size;
        if (loc & READ_LOCATION_LAST) {
            break;
        }
    }
}

static void nand_read_codeword(QcomQpicNandState *s, uint32_t op)
{
    uint32_t data_size = nand_transfer_size(s, op);
    uint32_t size = nand_codeword_size(s);
    uint32_t column = nand_column(s);
    uint8_t raw[QCOM_QPIC_NAND_BUFFER_SIZE];
    bool ok, erased;

    memset(raw, 0xff, sizeof(raw));
    ok = nand_addr_is_valid(s, nand_page(s), column, size) &&
         blk_pread(s->blk, nand_image_offset(s, nand_page(s), column), size,
                   raw, 0) >= 0;
    nand_set_status(s, ok);

    erased = ok && nand_is_erased(raw, size);
    s->page_erased = erased && (s->page_erased || !s->codeword);
    if (!(s->regs[R_ERASED_DETECT_CFG / 4] & ERASED_DETECT_RESET)) {
        s->regs[R_ERASED_DETECT_STATUS / 4] =
            (erased ? ERASED_CODEWORD : 0) |
            (s->page_erased ? ERASED_PAGE : 0);
    }
    if (nand_uses_ecc(s, op)) {
        uint32_t before = nand_data_before_mark(s);

        if (!(s->regs[R_DEV0_CFG1 / 4] & CFG1_BAD_BLOCK_IN_SPARE)) {
            memmove(raw + before, raw + before + 1, data_size - before);
        }
        if (erased) {
            /* No data has an all-ones parity. */
            s->regs[R_FLASH_STATUS / 4] |= FLASH_STATUS_OP_ERR;
            s->regs[R_BUFFER_STATUS / 4] |= BUFFER_STATUS_UNCORRECTABLE;
        }
    }
    nand_send(s, raw, data_size);
    nand_next_codeword(s);
}

/* All data of a codeword has arrived. */
static void nand_program_codeword(QcomQpicNandState *s)
{
    uint32_t op = s->regs[R_FLASH_CMD / 4] & FLASH_CMD_OP_MASK;
    uint32_t data_size = s->buffer_len;
    uint32_t size = nand_codeword_size(s);
    uint32_t column = nand_column(s);
    uint64_t offset = nand_image_offset(s, nand_page(s), column);
    uint8_t raw[QCOM_QPIC_NAND_BUFFER_SIZE];
    uint8_t old[QCOM_QPIC_NAND_BUFFER_SIZE];
    bool ok;

    memset(raw, 0xff, sizeof(raw));
    if (nand_uses_ecc(s, op)) {
        uint32_t before = nand_data_before_mark(s);
        uint32_t mark = !(s->regs[R_DEV0_CFG1 / 4] & CFG1_BAD_BLOCK_IN_SPARE);

        memcpy(raw, s->buffer, before);
        memcpy(raw + before + mark, s->buffer + before, data_size - before);
        memset(raw + data_size + mark, 0,
               ECC_CFG_PARITY_SIZE(s->regs[R_DEV0_ECC_CFG / 4]));
    } else {
        memcpy(raw, s->buffer, data_size);
    }
    ok = nand_addr_is_valid(s, nand_page(s), column, size) &&
         blk_pread(s->blk, offset, size, old, 0) >= 0;
    if (ok) {
        /* Programming only clears bits. */
        for (uint32_t i = 0; i < size; i++) {
            raw[i] &= old[i];
        }
        ok = blk_pwrite(s->blk, offset, size, raw, 0) >= 0;
    }
    nand_set_status(s, ok);
    nand_next_codeword(s);
}

static void nand_erase(QcomQpicNandState *s)
{
    uint32_t page = s->regs[R_ADDR0 / 4];
    uint32_t size = s->page_size + s->spare_size;
    g_autofree uint8_t *ones = g_malloc(size);
    bool ok = nand_addr_is_valid(s, page, 0, 0);

    memset(ones, 0xff, size);
    page = QEMU_ALIGN_DOWN(page, s->pages_per_block);
    for (uint32_t i = 0; ok && i < s->pages_per_block; i++) {
        ok = blk_pwrite(s->blk, nand_image_offset(s, page + i, 0), size, ones,
                        0) >= 0;
    }
    nand_set_status(s, ok);
}

/*
 * Reads the parameter page, whose copies follow each other, unless the guest
 * has replaced the command by the one for the chip ID.
 */
static void nand_onfi_read(QcomQpicNandState *s)
{
    uint32_t size = nand_transfer_size(s, OP_ONFI_READ);
    uint32_t addr = extract32(s->regs[R_ADDR0 / 4], 0, 8);
    bool id = extract32(s->regs[R_DEV_CMD1 / 4], 0, 8) == CHIP_READ_ID;
    uint8_t data[QCOM_QPIC_NAND_BUFFER_SIZE] = {};
    uint8_t page[ONFI_PAGE_SIZE];

    if (id) {
        stl_le_p(data, nand_chip_id(s, addr));
    } else {
        onfi_fill_page(s, page);
        for (uint32_t i = 0; i < size; i++) {
            data[i] = page[(s->codeword * size + i) % ONFI_PAGE_SIZE];
        }
    }
    nand_set_status(s, true);
    nand_send(s, data, size);
    nand_next_codeword(s);
}

static void nand_exec(QcomQpicNandState *s)
{
    uint32_t op = s->regs[R_FLASH_CMD / 4] & FLASH_CMD_OP_MASK;

    trace_qcom_qpic_nand_exec(op, nand_page(s),
                              extract32(s->regs[R_ADDR0 / 4], 0, 16),
                              s->codeword);
    s->buffer_len = 0;
    s->buffer_pos = 0;
    if (!s->blk) {
        /* Nothing drives the bus. */
        s->regs[R_READ_ID / 4] = 0;
        nand_set_status(s, false);
        return;
    }
    if (s->regs[R_DEV0_CFG1 / 4] & CFG1_WIDE) {
        qemu_log_mask(LOG_UNIMP, "qcom-qpic-nand: 16-bit chips\n");
    }
    switch (op) {
    case OP_PAGE_READ_ALL:
        if (nand_ecc_is_on(s)) {
            /* The order of the data and the spare bytes is not known. */
            qemu_log_mask(LOG_UNIMP, "qcom-qpic-nand: read of corrected data "
                          "with spare bytes\n");
            nand_set_status(s, false);
            break;
        }
        /* fall through */
    case OP_PAGE_READ:
    case OP_PAGE_READ_ECC:
        nand_read_codeword(s, op);
        break;
    case OP_ONFI_READ:
        nand_onfi_read(s);
        break;
    case OP_PROGRAM:
    case OP_PROGRAM_ECC:
        s->programming = true;
        s->buffer_len = nand_transfer_size(s, op);
        break;
    case OP_BLOCK_ERASE:
        nand_erase(s);
        break;
    case OP_FETCH_ID:
        s->regs[R_READ_ID / 4] =
            nand_chip_id(s, extract32(s->regs[R_ADDR0 / 4], 0, 8));
        nand_set_status(s, true);
        break;
    case OP_RESET_DEVICE:
        nand_set_status(s, true);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-qpic-nand: operation 0x%" PRIx32 "\n",
                      s->regs[R_FLASH_CMD / 4]);
        nand_set_status(s, false);
        break;
    }
}

/* Move data of the codeword.  Returns false if the pipe has to go on first. */
static bool nand_move_data(QcomQpicNandState *s)
{
    uint32_t left = s->buffer_len - s->buffer_pos;
    bool eot;

    if (!left) {
        return true;
    }
    if (!s->programming) {
        s->buffer_pos += qcom_bam_produce(s->bam,
                                          s->first_pipe + PIPE_READ_DATA,
                                          s->buffer + s->buffer_pos, left,
                                          false);
        return s->buffer_pos == s->buffer_len;
    }
    while (left) {
        size_t n = qcom_bam_consume(s->bam, s->first_pipe + PIPE_WRITE_DATA,
                                    s->buffer + s->buffer_pos, left, &eot);

        if (!n) {
            return false;
        }
        s->buffer_pos += n;
        left -= n;
        if (eot && left) {
            /*
             * Linux sends less than the last codeword holds.  That the other
             * bytes stay erased is an assumption.
             */
            memset(s->buffer + s->buffer_pos, 0xff, left);
            s->buffer_pos = s->buffer_len;
            left = 0;
        }
    }
    nand_program_codeword(s);
    return true;
}

static uint32_t nand_reg_read(QcomQpicNandState *s, hwaddr addr)
{
    uint32_t value = s->regs[addr / 4];

    trace_qcom_qpic_nand_reg_read(addr, value);
    return value;
}

static void nand_reg_write(QcomQpicNandState *s, hwaddr addr, uint32_t value)
{
    trace_qcom_qpic_nand_reg_write(addr, value);
    /*
     * Commands from the BAM wait for the data, but the guest can get here on
     * its own.  The rest of the transfer depends on the setup, so give it up.
     */
    if (s->buffer_pos != s->buffer_len) {
        qemu_log_mask(LOG_GUEST_ERROR, "qcom-qpic-nand: write 0x%03"
                      HWADDR_PRIx " during a transfer\n", addr);
        s->buffer_pos = 0;
        s->buffer_len = 0;
    }
    switch (addr) {
    case R_EXEC_CMD:
        if (value & EXEC_START) {
            nand_exec(s);
        }
        return;
    case R_READ_ID:
    case R_READ_ID2:
    case R_VERSION:
    case R_ERASED_DETECT_STATUS:
        return;
    case R_ADDR0:
        s->codeword = 0;
        break;
    case R_ERASED_DETECT_CFG:
        if (value & ERASED_DETECT_RESET) {
            s->regs[R_ERASED_DETECT_STATUS / 4] = 0;
        }
        break;
    case R_FLASH_CMD:
    case R_ADDR1:
    case R_CHIP_SELECT:
    case R_FLASH_STATUS:
    case R_BUFFER_STATUS:
    case R_DEV0_CFG0:
    case R_DEV0_CFG1:
    case R_DEV0_ECC_CFG:
    case R_DEV1_CFG0:
    case R_DEV1_CFG1:
    case R_READ_STATUS:
    case R_DEV_CMD0:
    case R_DEV_CMD1:
    case R_DEV_CMD2:
    case R_DEV_CMD_VLD:
    case R_ECC_BUF_CFG:
    case R_CTRL:
    case R_READ_LOCATION_0 ... R_READ_LOCATION_3:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "qcom-qpic-nand: write 0x%03" HWADDR_PRIx
                      " value 0x%08" PRIx32 "\n", addr, value);
        break;
    }
    s->regs[addr / 4] = value;
}

/* Go on with the data and the commands until a pipe is empty. */
static void nand_run(QcomQpicNandState *s)
{
    unsigned commands = s->first_pipe + PIPE_COMMANDS;
    QcomBamCommand c;

    if (s->running) {
        return;
    }
    s->running = true;
    while (nand_move_data(s)) {
        hwaddr addr;

        if (s->command_open) {
            s->command_open = false;
            qcom_bam_complete_command(s->bam, commands, 0);
            continue;
        }
        if (!qcom_bam_peek_command(s->bam, commands, &c)) {
            break;
        }
        addr = c.addr & (QCOM_QPIC_NAND_MMIO_SIZE - 4);
        if (c.is_read) {
            qcom_bam_complete_command(s->bam, commands, nand_reg_read(s, addr));
        } else {
            s->command_open = true;
            nand_reg_write(s, addr, (s->regs[addr / 4] & ~c.mask) |
                                    (c.data & c.mask));
        }
    }
    s->running = false;
}

static void nand_bam_notify(void *opaque, unsigned pipe)
{
    nand_run(opaque);
}

static uint64_t nand_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    return nand_reg_read(opaque, addr);
}

static void nand_mmio_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size)
{
    QcomQpicNandState *s = opaque;

    if (!s->running) {
        nand_reg_write(s, addr, value);
        nand_run(s);
    }
}

static const MemoryRegionOps nand_ops = {
    .read = nand_mmio_read,
    .write = nand_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void nand_reset(DeviceState *dev)
{
    QcomQpicNandState *s = QCOM_QPIC_NAND(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->codeword = 0;
    s->page_erased = false;
    s->command_open = false;
    s->buffer_len = 0;
    s->buffer_pos = 0;
    s->programming = false;
}

static void nand_realize(DeviceState *dev, Error **errp)
{
    QcomQpicNandState *s = QCOM_QPIC_NAND(dev);

    if (!s->bam) {
        error_setg(errp, "qcom-qpic-nand: 'bam' link not set");
        return;
    }
    if (s->blk) {
        uint64_t block = (uint64_t)(s->page_size + s->spare_size) *
                         s->pages_per_block;
        int64_t len = blk_getlength(s->blk);
        int ret;

        if (!block || len <= 0 || len % block || len / block > UINT16_MAX) {
            error_setg(errp, "qcom-qpic-nand: the size of the image must be a "
                       "multiple of %" PRIu64 " bytes, one block of %" PRIu32
                       " pages with %" PRIu32 " + %" PRIu32 " bytes", block,
                       s->pages_per_block, s->page_size, s->spare_size);
            return;
        }
        s->blocks = len / block;
        ret = blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                           BLK_PERM_ALL, errp);
        if (ret < 0) {
            return;
        }
    }
    qcom_bam_set_notify(s->bam, nand_bam_notify, s);
    memory_region_init_io(&s->iomem, OBJECT(s), &nand_ops, s,
                          TYPE_QCOM_QPIC_NAND, QCOM_QPIC_NAND_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
}

static int nand_post_load(void *opaque, int version_id)
{
    QcomQpicNandState *s = opaque;

    if (s->buffer_len > sizeof(s->buffer) || s->buffer_pos > s->buffer_len ||
        (s->programming && s->buffer_pos != s->buffer_len &&
         s->buffer_len != nand_transfer_size(s, s->regs[R_FLASH_CMD / 4] &
                                                FLASH_CMD_OP_MASK))) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_nand = {
    .name = TYPE_QCOM_QPIC_NAND,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = nand_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, QcomQpicNandState,
                             QCOM_QPIC_NAND_MMIO_SIZE / 4),
        VMSTATE_UINT32(codeword, QcomQpicNandState),
        VMSTATE_BOOL(page_erased, QcomQpicNandState),
        VMSTATE_BOOL(command_open, QcomQpicNandState),
        VMSTATE_UINT8_ARRAY(buffer, QcomQpicNandState,
                            QCOM_QPIC_NAND_BUFFER_SIZE),
        VMSTATE_UINT32(buffer_len, QcomQpicNandState),
        VMSTATE_UINT32(buffer_pos, QcomQpicNandState),
        VMSTATE_BOOL(programming, QcomQpicNandState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property nand_properties[] = {
    DEFINE_PROP_DRIVE("drive", QcomQpicNandState, blk),
    DEFINE_PROP_LINK("bam", QcomQpicNandState, bam, TYPE_QCOM_BAM,
                     QcomBamState *),
    DEFINE_PROP_UINT8("first-pipe", QcomQpicNandState, first_pipe, 0),
    DEFINE_PROP_UINT32("chip-id", QcomQpicNandState, chip_id, 0),
    DEFINE_PROP_UINT32("page-size", QcomQpicNandState, page_size, 0),
    DEFINE_PROP_UINT32("spare-size", QcomQpicNandState, spare_size, 0),
    DEFINE_PROP_UINT32("pages-per-block", QcomQpicNandState, pages_per_block,
                       0),
};

static void nand_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = nand_realize;
    dc->vmsd = &vmstate_nand;
    device_class_set_legacy_reset(dc, nand_reset);
    device_class_set_props(dc, nand_properties);
}

static const TypeInfo nand_types[] = {
    {
        .name = TYPE_QCOM_QPIC_NAND,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(QcomQpicNandState),
        .class_init = nand_class_init,
    },
};

DEFINE_TYPES(nand_types)
