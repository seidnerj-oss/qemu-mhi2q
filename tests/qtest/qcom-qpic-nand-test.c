/*
 * QTest for the Qualcomm QPIC NAND controller and the BAM that drives it, on
 * the mdm9607-modem machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "libqtest-single.h"

#define BAM             0x07984000
#define BAM_REVISION    (BAM + 0x1000)
#define BAM_NUM_PIPES   (BAM + 0x1008)
#define BAM_SRCS        (BAM + 0x4000)      /* execution environment 1 */
#define BAM_SRCS_MSK    (BAM + 0x4004)
#define BAM_PIPE(n)     (BAM + 0x13000 + (n) * 0x1000)
#define P_CTRL          0x000
#define P_RST           0x004
#define P_IRQ_STTS      0x010
#define P_IRQ_CLR       0x014
#define P_IRQ_EN        0x018
#define P_SW_OFSTS      0x800
#define P_EVNT_REG      0x818
#define P_DESC_FIFO     0x81c
#define P_FIFO_SIZES    0x820
#define P_PRCSD_DESC    1

#define L2VIC_PENDING2  0x04110508
#define BAM_LINE        (1u << (77 - 64))

#define PIPE_WRITE      3
#define PIPE_READ       4
#define PIPE_COMMAND    5
#define FLAG_COMMAND    (1 << 11)
#define FLAG_INT        (1 << 15)

#define UNMODELED       0x01900000
#define NAND            0x079b0000
#define FLASH_CMD       0x000
#define ADDR0           0x004
#define ADDR1           0x008
#define EXEC_CMD        0x010
#define FLASH_STATUS    0x014
#define BUFFER_STATUS   0x018
#define CFG0            0x020
#define CFG1            0x024
#define ECC_CFG         0x028
#define READ_ID         0x040
#define ERASED_CFG      0x0e8
#define ERASED_STATUS   0x0ec
#define READ_LOCATION_0 0xf20
#define READ_LOCATION_1 0xf24
#define LAST_LOCATION   (1u << 31)

#define OP_READ         0x32
#define OP_READ_ECC     0x33
#define OP_READ_ALL     0x34
#define OP_READ_ONFI    0x35
#define OP_PROGRAM      0x36
#define OP_ERASE        0x3a
#define OP_FETCH_ID     0x0b

#define PAGE            (4096 + 256)
#define PAGES_PER_BLOCK 64
#define BLOCK           (PAGE * PAGES_PER_BLOCK)
#define BLOCKS          12
#define CODEWORDS       8
#define DATA            516
#define CODEWORD        532
#define MARK            (4096 - 7 * CODEWORD)

/* Guest memory */
#define RING(pipe)      (0x80000000 + (pipe) * 0x1000)
#define RING_SIZE       0x80
#define COMMANDS        0x80010000
#define RESULTS         0x80020000
#define BUFFER          0x80030000

static char *image;
static unsigned commands;

static uint8_t data_byte(unsigned i)
{
    return i * 7 + i / 256;
}

#define DESC_EOT        BIT(14)     /* end of transfer */

static void queue(unsigned pipe, uint32_t addr, uint16_t size, uint16_t flags)
{
    uint32_t pos = readl(BAM_PIPE(pipe) + P_EVNT_REG);

    writel(RING(pipe) + pos, addr);
    writel(RING(pipe) + pos + 4, size | (uint32_t)flags << 16);
    writel(BAM_PIPE(pipe) + P_EVNT_REG, (pos + 8) % RING_SIZE);
}

static bool idle(unsigned pipe)
{
    return readl(BAM_PIPE(pipe) + P_SW_OFSTS) ==
           readl(BAM_PIPE(pipe) + P_EVNT_REG);
}

/* Add one command element; queue_commands() sends them in one descriptor. */
static void add(uint32_t op, uint32_t reg, uint32_t data)
{
    uint32_t e = COMMANDS + commands++ * 16;

    writel(e, op << 24 | ((NAND + reg) & 0xffffff));
    writel(e + 4, data);
    writel(e + 8, 0xffffffff);
    writel(e + 12, 0);
}

static void set(uint32_t reg, uint32_t value)
{
    add(0, reg, value);
}

static void get(uint32_t reg, unsigned result)
{
    writel(RESULTS + result * 4, 0xdeadbeef);
    add(1, reg, RESULTS + result * 4);
}

static uint32_t result(unsigned n)
{
    return readl(RESULTS + n * 4);
}

static void queue_commands(void)
{
    queue(PIPE_COMMAND, COMMANDS, commands * 16, FLAG_COMMAND | FLAG_INT);
    commands = 0;
}

static void setup(void)
{
    for (unsigned n = PIPE_WRITE; n <= PIPE_COMMAND; n++) {
        writel(BAM_PIPE(n) + P_RST, 1);
        writel(BAM_PIPE(n) + P_RST, 0);
        writel(BAM_PIPE(n) + P_DESC_FIFO, RING(n));
        writel(BAM_PIPE(n) + P_FIFO_SIZES, RING_SIZE);
        writel(BAM_PIPE(n) + P_CTRL, n == PIPE_READ ? 0x2a : 0x22);
    }
    commands = 0;
}

/* Codewords with 516 bytes of data, and a page of eight of them */
static void set_ecc(bool on)
{
    set(CFG0, 7 << 6 | (on ? DATA : CODEWORD) << 9 | (on ? 2 : 0) << 23 |
              5 << 27);
    set(CFG1, (on ? MARK + 1 : 17) << 6 | !on << 16);
    set(ECC_CFG, on ? 13 << 8 : 1);
}

static void set_page(unsigned page)
{
    set(ADDR0, page << 16);
    set(ADDR1, 0);
}

/* Read a page, and leave three status words for each codeword in RESULTS. */
static void read_page(unsigned page, bool ecc)
{
    unsigned size = ecc ? DATA : CODEWORD;

    qtest_memset(global_qtest, BUFFER, 0x5a, CODEWORDS * size);
    set_ecc(ecc);
    set(ERASED_CFG, 3);
    set(ERASED_CFG, 2);
    set_page(page);
    set(READ_LOCATION_0, LAST_LOCATION | size << 16);
    set(FLASH_CMD, ecc ? OP_READ_ECC : OP_READ);
    for (unsigned i = 0; i < CODEWORDS; i++) {
        set(EXEC_CMD, 1);
        get(FLASH_STATUS, i * 3);
        get(BUFFER_STATUS, i * 3 + 1);
        get(ERASED_STATUS, i * 3 + 2);
    }
    for (unsigned i = 0; i < CODEWORDS; i++) {
        queue(PIPE_READ, BUFFER + i * size, size, 0);
    }
    queue_commands();
    g_assert_true(idle(PIPE_COMMAND));
    g_assert_true(idle(PIPE_READ));
}

static void program_page(unsigned page, bool ecc)
{
    unsigned size = ecc ? DATA : CODEWORD;

    set_ecc(ecc);
    set_page(page);
    set(FLASH_CMD, OP_PROGRAM);
    for (unsigned i = 0; i < CODEWORDS; i++) {
        set(EXEC_CMD, 1);
        get(FLASH_STATUS, i);
    }
    queue(PIPE_WRITE, BUFFER, CODEWORDS * size, 0);
    queue_commands();
    g_assert_true(idle(PIPE_COMMAND));
    g_assert_true(idle(PIPE_WRITE));
    for (unsigned i = 0; i < CODEWORDS; i++) {
        g_assert_cmphex(result(i) & 0xffff, ==, (7 - i) << 12 | 0x20);
    }
}

static void erase_block(unsigned page)
{
    set(ADDR0, page);
    set(ADDR1, 0);
    set(FLASH_CMD, OP_ERASE);
    set(EXEC_CMD, 1);
    get(FLASH_STATUS, 0);
    queue_commands();
    g_assert_cmphex(result(0), ==, 0x00e00020);
}

static void check_erased(unsigned page)
{
    read_page(page, true);
    for (unsigned i = 0; i < CODEWORDS; i++) {
        g_assert_cmphex(result(i * 3), ==, 0x00e00030 | (7 - i) << 12);
        g_assert_cmphex(result(i * 3 + 1), ==, 0x100);
        g_assert_cmphex(result(i * 3 + 2), ==, 0xf0);
    }
    for (unsigned i = 0; i < CODEWORDS * DATA; i += 4) {
        g_assert_cmphex(readl(BUFFER + i), ==, 0xffffffff);
    }
}

static void fill_buffer(void)
{
    uint8_t data[CODEWORDS * DATA];

    for (unsigned i = 0; i < sizeof(data); i++) {
        data[i] = data_byte(i);
    }
    memwrite(BUFFER, data, sizeof(data));
}

static void test_bam(void)
{
    /* Another processor has turned it on; command descriptors exist. */
    g_assert_cmphex(readl(BAM), ==, 2);
    g_assert_cmphex(readl(BAM_REVISION) & (1 << 23), !=, 0);
    g_assert_cmpuint(readl(BAM_NUM_PIPES), >, PIPE_COMMAND);

    setup();
    g_assert_cmphex(readl(BAM_PIPE(PIPE_READ) + P_DESC_FIFO), ==,
                    RING(PIPE_READ));
    g_assert_cmphex(readl(BAM_PIPE(PIPE_WRITE) + P_DESC_FIFO), ==,
                    RING(PIPE_WRITE));
}

/* The descriptor at the end of a transfer interrupts the modem. */
static void test_interrupt(void)
{
    uint32_t pipe = BAM_PIPE(PIPE_COMMAND);

    setup();
    writel(pipe + P_IRQ_EN, P_PRCSD_DESC);
    writel(BAM_SRCS_MSK, 0);
    get(READ_ID, 0);
    queue_commands();
    g_assert_cmphex(readl(pipe + P_IRQ_STTS) & P_PRCSD_DESC, ==, 1);
    g_assert_cmphex(readl(BAM_SRCS), ==, 0);
    g_assert_cmphex(readl(L2VIC_PENDING2) & BAM_LINE, ==, 0);

    writel(BAM_SRCS_MSK, 1 << PIPE_COMMAND);
    g_assert_cmphex(readl(BAM_SRCS), ==, 1 << PIPE_COMMAND);
    g_assert_cmphex(readl(L2VIC_PENDING2) & BAM_LINE, ==, BAM_LINE);
    writel(pipe + P_IRQ_CLR, P_PRCSD_DESC);
    g_assert_cmphex(readl(BAM_SRCS), ==, 0);
}

/* A command can change some bits of a register only. */
static void test_command_mask(void)
{
    setup();
    set(CFG0, 0x12345678);
    set(CFG0, 0xffffffff);
    writel(COMMANDS + 16 + 8, 0x0000ff00);
    get(CFG0, 0);
    get(CFG0, 1);
    writel(COMMANDS + 3 * 16 + 8, 0x0000ffff);
    queue_commands();
    g_assert_cmphex(result(0), ==, 0x1234ff78);
    g_assert_cmphex(result(1), ==, 0xff78);
}

static uint32_t fetch_id(unsigned addr)
{
    set(ADDR0, addr);
    set(FLASH_CMD, OP_FETCH_ID);
    set(EXEC_CMD, 1);
    get(READ_ID, 0);
    queue_commands();
    return result(0);
}

static uint16_t onfi_crc(const uint8_t *p, size_t len)
{
    uint32_t crc = 0x4f4e;

    for (size_t i = 0; i < len * 8; i++) {
        bool bit = p[i / 8] >> (7 - i % 8) & 1;
        bool top = crc >> 15 & 1;

        crc = (crc << 1 & 0xffff) ^ (bit != top ? 0x8005 : 0);
    }
    return crc;
}

/* The chip identifies itself, and describes its geometry. */
static void test_identity(void)
{
    uint8_t p[4 * 528];

    setup();
    g_assert_cmphex(fetch_id(0), ==, 0x2690ac2c);
    g_assert_cmphex(fetch_id(0x20), ==, 0x49464e4f);

    set(CFG0, 3 << 6 | 512 << 9 | 9 << 23 | 1 << 27);
    set(CFG1, 17 << 6 | 1 << 16);
    set(ECC_CFG, 7 << 8 | 1);
    set_page(0);
    set(READ_LOCATION_0, LAST_LOCATION | 528 << 16);
    set(FLASH_CMD, OP_READ_ONFI);
    for (unsigned i = 0; i < 4; i++) {
        set(EXEC_CMD, 1);
    }
    queue(PIPE_READ, BUFFER, sizeof(p), 0);
    queue_commands();
    memread(BUFFER, p, sizeof(p));
    for (unsigned i = 0; i < 8; i++) {
        g_assert_cmpmem(p + i * 256, 256, p, 256);
    }
    g_assert_cmpmem(p, 4, "ONFI", 4);
    g_assert_cmpuint(ldl_le_p(p + 80), ==, 4096);
    g_assert_cmpuint(lduw_le_p(p + 84), ==, 256);
    g_assert_cmpuint(ldl_le_p(p + 92), ==, PAGES_PER_BLOCK);
    g_assert_cmpuint(ldl_le_p(p + 96), ==, BLOCKS);
    g_assert_cmpuint(p[100], ==, 1);
    g_assert_cmphex(lduw_le_p(p + 254), ==, onfi_crc(p, 254));
}

static void test_program(void)
{
    unsigned page = 2 * PAGES_PER_BLOCK + 5;
    uint8_t data[CODEWORDS * CODEWORD];

    setup();
    check_erased(page);
    fill_buffer();
    program_page(page, true);

    read_page(page, true);
    memread(BUFFER, data, CODEWORDS * DATA);
    for (unsigned i = 0; i < CODEWORDS * DATA; i++) {
        g_assert_cmphex(data[i], ==, data_byte(i));
    }
    for (unsigned i = 0; i < CODEWORDS; i++) {
        g_assert_cmphex(result(i * 3), ==, 0x00e00020 | (7 - i) << 12);
        g_assert_cmphex(result(i * 3 + 1), ==, 0);
        g_assert_cmphex(result(i * 3 + 2), ==, 0);
    }

    /* On the chip, the bad block byte interrupts the data. */
    read_page(page, false);
    memread(BUFFER, data, sizeof(data));
    for (unsigned i = 0; i < CODEWORDS; i++) {
        uint8_t *cw = data + i * CODEWORD;

        g_assert_cmphex(cw[MARK - 1], ==, data_byte(i * DATA + MARK - 1));
        g_assert_cmphex(cw[MARK], ==, 0xff);
        g_assert_cmphex(cw[MARK + 1], ==, data_byte(i * DATA + MARK));
        g_assert_cmphex(cw[DATA], ==, data_byte(i * DATA + DATA - 1));
        g_assert_cmphex(cw[DATA + 1], ==, 0);
        g_assert_cmphex(cw[CODEWORD - 1], ==, 0xff);
    }
    check_erased(page + 1);
    check_erased(page - 1);
}

/* Programming clears bits, and only erasing the block sets them again. */
static void test_erase(void)
{
    unsigned page = 3 * PAGES_PER_BLOCK;

    setup();
    qtest_memset(global_qtest, BUFFER, 0xf0, CODEWORDS * CODEWORD);
    program_page(page + 2, false);
    program_page(page - 1, false);
    program_page(page + PAGES_PER_BLOCK, false);
    qtest_memset(global_qtest, BUFFER, 0x3c, CODEWORDS * CODEWORD);
    program_page(page + 2, false);
    read_page(page + 2, false);
    g_assert_cmphex(readl(BUFFER), ==, 0x30303030);
    g_assert_cmphex(readl(BUFFER + CODEWORDS * CODEWORD - 4), ==, 0x30303030);

    erase_block(page + 1);
    check_erased(page + 2);
    read_page(page - 1, false);
    g_assert_cmphex(readl(BUFFER), ==, 0xf0f0f0f0);
    read_page(page + PAGES_PER_BLOCK, false);
    g_assert_cmphex(readl(BUFFER), ==, 0xf0f0f0f0);
}

/* A command waits until the data of the one before it has gone. */
static void test_wait_for_data(void)
{
    unsigned page = 5 * PAGES_PER_BLOCK;

    setup();
    fill_buffer();
    set_ecc(true);
    set_page(page);
    set(FLASH_CMD, OP_PROGRAM);
    set(EXEC_CMD, 1);
    queue_commands();
    queue(PIPE_WRITE, BUFFER, DATA - 1, 0);
    g_assert_false(idle(PIPE_COMMAND));
    queue(PIPE_WRITE, BUFFER + DATA - 1, 1, 0);
    g_assert_true(idle(PIPE_COMMAND));

    /* Two parts of a codeword, in this order */
    set_page(page);
    set(READ_LOCATION_0, 4 << 16 | 500);
    set(READ_LOCATION_1, LAST_LOCATION | 8 << 16 | 16);
    set(FLASH_CMD, OP_READ_ECC);
    set(EXEC_CMD, 1);
    get(FLASH_STATUS, 0);
    queue_commands();
    g_assert_cmphex(result(0), ==, 0xdeadbeef);
    queue(PIPE_READ, BUFFER + 0x1000, 8, 0);
    g_assert_cmphex(result(0), ==, 0xdeadbeef);
    queue(PIPE_READ, BUFFER + 0x1008, 4, 0);
    g_assert_cmphex(result(0), ==, 0x00e07020);
    for (unsigned i = 0; i < 12; i++) {
        g_assert_cmphex(readb(BUFFER + 0x1000 + i), ==,
                        data_byte(i < 4 ? 500 + i : 12 + i));
    }
}

/* The end of the transfer ends a codeword early; the rest stays erased. */
static void test_short_program(void)
{
    unsigned page = 6 * PAGES_PER_BLOCK;

    setup();
    fill_buffer();
    set_ecc(true);
    set_page(page);
    set(FLASH_CMD, OP_PROGRAM);
    set(EXEC_CMD, 1);
    get(FLASH_STATUS, 0);
    queue_commands();
    queue(PIPE_WRITE, BUFFER, 100, DESC_EOT);
    g_assert_true(idle(PIPE_COMMAND));
    g_assert_cmphex(result(0), ==, 0x00e07020);

    set_page(page);
    set(READ_LOCATION_0, LAST_LOCATION | 8 << 16 | 96);
    set(FLASH_CMD, OP_READ_ECC);
    set(EXEC_CMD, 1);
    queue_commands();
    queue(PIPE_READ, BUFFER + 0x1000, 8, 0);
    for (unsigned i = 0; i < 8; i++) {
        g_assert_cmphex(readb(BUFFER + 0x1000 + i), ==,
                        i < 4 ? data_byte(96 + i) : 0xff);
    }
}

/* Reading the spare bytes too is the same as reading without correction. */
static void test_read_all(void)
{
    unsigned page = 9 * PAGES_PER_BLOCK;

    setup();
    fill_buffer();
    program_page(page, false);
    set_ecc(false);
    set_page(page);
    set(READ_LOCATION_0, LAST_LOCATION | CODEWORD << 16);
    set(FLASH_CMD, OP_READ_ALL);
    set(EXEC_CMD, 1);
    queue_commands();
    queue(PIPE_READ, BUFFER + 0x4000, CODEWORD, 0);
    for (unsigned i = 0; i < CODEWORD; i++) {
        g_assert_cmphex(readb(BUFFER + 0x4000 + i), ==, readb(BUFFER + i));
    }
}

/* The largest codeword that the setup can describe */
static void test_largest_codeword(void)
{
    const unsigned size = 0x3ff + 0xf + 0x1f + 1;
    unsigned page = 7 * PAGES_PER_BLOCK;

    setup();
    qtest_memset(global_qtest, BUFFER, 0x69, size);
    set(CFG0, 0x3ff << 9 | 0xf << 23);
    set(CFG1, 0x3ff << 6);
    set(ECC_CFG, 0x1f << 8 | 1);
    set_page(page);
    set(FLASH_CMD, OP_PROGRAM);
    set(EXEC_CMD, 1);
    queue(PIPE_WRITE, BUFFER, size, 0);
    set(READ_LOCATION_0, LAST_LOCATION | 4 << 16 | (size - 4));
    set(FLASH_CMD, OP_READ);
    set(EXEC_CMD, 1);
    queue(PIPE_READ, BUFFER + 0x1000, 4, 0);
    queue_commands();
    g_assert_true(idle(PIPE_COMMAND));
    g_assert_cmphex(readl(BUFFER + 0x1000), ==, 0x69696969);
}

/* A change of the setup while a transfer waits for data ends it. */
static void test_setup_during_transfer(void)
{
    unsigned page = 8 * PAGES_PER_BLOCK;

    setup();
    fill_buffer();
    set_ecc(true);
    set_page(page);
    set(FLASH_CMD, OP_PROGRAM);
    set(EXEC_CMD, 1);
    queue_commands();
    queue(PIPE_WRITE, BUFFER, 16, 0);
    g_assert_false(idle(PIPE_COMMAND));
    writel(NAND + CFG0, 0xffffffff);
    g_assert_true(idle(PIPE_COMMAND));
    queue(PIPE_WRITE, BUFFER, DATA, 0);
    g_assert_false(idle(PIPE_WRITE));
    check_erased(page);
}

/* Data and results go to memory only, not to registers. */
static void test_descriptor_to_registers(void)
{
    setup();
    fill_buffer();
    program_page(9 * PAGES_PER_BLOCK, true);
    set(READ_LOCATION_0, LAST_LOCATION | 4 << 16);
    set_page(9 * PAGES_PER_BLOCK);
    set(FLASH_CMD, OP_READ_ECC);
    set(EXEC_CMD, 1);
    queue(PIPE_READ, NAND + FLASH_STATUS, 4, 0);
    add(1, CFG0, NAND + CFG1);
    add(1, CFG0, UNMODELED);
    get(CFG0, 0);
    get(CFG1, 1);
    get(FLASH_STATUS, 2);
    queue_commands();
    g_assert_cmphex(result(0), !=, result(1));
    g_assert_cmphex(readl(UNMODELED), ==, 0);
    g_assert_cmphex(result(2), ==, 0x00e07020);
}

/* Read the first bytes of a codeword at this address. */
static uint32_t read_status(unsigned page, unsigned column)
{
    set_ecc(true);
    set(ADDR0, page << 16 | column);
    set(ADDR1, 0);
    set(READ_LOCATION_0, LAST_LOCATION | 4 << 16);
    set(FLASH_CMD, OP_READ_ECC);
    set(EXEC_CMD, 1);
    get(FLASH_STATUS, 0);
    queue(PIPE_READ, BUFFER, 4, 0);
    queue_commands();
    return result(0) & 0x10010;
}

/* Addresses outside of the chip or the page fail. */
static void test_bad_address(void)
{
    setup();
    fill_buffer();
    program_page(1, true);
    g_assert_cmphex(read_status(1, 0), ==, 0);
    g_assert_cmphex(read_status(1, PAGE - CODEWORD), ==, 0);
    g_assert_cmphex(read_status(1, PAGE - CODEWORD + 1), ==, 0x10010);
    g_assert_cmphex(read_status(BLOCKS * PAGES_PER_BLOCK, 0), ==, 0x10010);
}

int main(int argc, char **argv)
{
    g_autofree char *args = NULL;
    g_autofree char *erased = g_malloc(BLOCK);
    GError *err = NULL;
    int ret, fd;

    g_test_init(&argc, &argv, NULL);
    fd = g_file_open_tmp("qpic-nand-XXXXXX.bin", &image, &err);
    g_assert_no_error(err);
    memset(erased, 0xff, BLOCK);
    for (unsigned i = 0; i < BLOCKS; i++) {
        g_assert_cmpint(write(fd, erased, BLOCK), ==, BLOCK);
    }
    close(fd);

    qtest_add_func("/qcom-qpic-nand/bam", test_bam);
    qtest_add_func("/qcom-qpic-nand/interrupt", test_interrupt);
    qtest_add_func("/qcom-qpic-nand/command-mask", test_command_mask);
    qtest_add_func("/qcom-qpic-nand/identity", test_identity);
    qtest_add_func("/qcom-qpic-nand/program", test_program);
    qtest_add_func("/qcom-qpic-nand/erase", test_erase);
    qtest_add_func("/qcom-qpic-nand/wait-for-data", test_wait_for_data);
    qtest_add_func("/qcom-qpic-nand/short-program", test_short_program);
    qtest_add_func("/qcom-qpic-nand/read-all", test_read_all);
    qtest_add_func("/qcom-qpic-nand/largest-codeword", test_largest_codeword);
    qtest_add_func("/qcom-qpic-nand/setup-during-transfer",
                   test_setup_during_transfer);
    qtest_add_func("/qcom-qpic-nand/descriptor-to-registers",
                   test_descriptor_to_registers);
    qtest_add_func("/qcom-qpic-nand/bad-address", test_bad_address);
    args = g_strdup_printf("-machine mdm9607-modem "
                           "-drive if=mtd,format=raw,file=%s", image);
    qtest_start(args);
    ret = g_test_run();
    qtest_end();
    unlink(image);
    g_free(image);
    return ret;
}
