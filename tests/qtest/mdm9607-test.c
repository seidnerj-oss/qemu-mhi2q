/*
 * QTest for the devices and memory of the mdm9607-modem machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bswap.h"
#include "qemu/processor.h"
#include "qemu/timer.h"
#include <sys/mman.h>
#include "elf.h"
#include "libqtest-single.h"

#define TCM_BASE        0x04400000
#define TCM_SIZE        0x00080000
#define DDR_BASE        0x80000000
#define PRNG_DATA_OUT   0x00022000
#define PRNG_STATUS     0x00022004
#define CHIP_VERSION    0x0194d000
#define UNMODELED       0x01900000
#define PLL_MODE        0x04080200
#define OLD_PLL_MODE    0x04181020
#define BUS_CLOCK_CFG   0x0418110c
#define SWITCH          0x0418009c
#define CLK_BRANCH_FIRST 0x0418107c
#define CLK_BRANCH_LAST 0x04181088
#define GDSC_REG        0x042f801c
#define GNSS_CLOCK      0x042f8000
#define COPROC_POWER    0x040800f0
#define COPROC_STATUS   0x040800f4
#define RADIO_FLAGS     0x0430ffc0
#define RADIO_REQUEST   0x0430ffc4
#define RADIO_ACK       0x0430ffc8
#define RADIO_SIGNAL    0x0431fc08
#define SAW2_ID         0x04130004
#define SAW2_SEQ        0x04130400
#define SMEM_BASE       0x87d00000
#define SMEM_SIZE       0x00100000
#define SMEM_INFO_REG   0x0193d000

static void check_ram(uint64_t addr)
{
    writel(addr, 0x12345678);
    g_assert_cmphex(readl(addr), ==, 0x12345678);
    g_assert_cmphex(readb(addr), ==, 0x78);
}

static void test_memory(void)
{
    check_ram(TCM_BASE);
    check_ram(TCM_BASE + TCM_SIZE - 4);
    check_ram(DDR_BASE);
}

static void test_prng(void)
{
    uint32_t first = readl(PRNG_DATA_OUT);
    bool changed = false;

    g_assert_cmphex(readl(PRNG_STATUS) & 1, ==, 1);
    for (int i = 0; i < 8; i++) {
        changed |= readl(PRNG_DATA_OUT) != first;
    }
    g_assert_true(changed);
}

static void test_unmodeled(void)
{
    g_assert_cmphex(readl(UNMODELED), ==, 0);
    writel(UNMODELED, 0xa5a5a5a5);
    g_assert_cmphex(readl(UNMODELED), ==, 0xa5a5a5a5);
    g_assert_cmphex(readl(UNMODELED + 4), ==, 0);
    g_assert_cmphex(readl(CHIP_VERSION), ==, 0x20090000);
}

/* Accesses of every size share one 32-bit register. */
static void test_unmodeled_narrow(void)
{
    const uint32_t reg = UNMODELED + 0x10;

    writel(reg, 0x44332211);
    for (int i = 0; i < 4; i++) {
        g_assert_cmphex(readb(reg + i), ==, 0x11 * (i + 1));
        g_assert_cmphex(readb(CHIP_VERSION + i), ==,
                        (0x20090000 >> (i * 8)) & 0xff);
    }
    g_assert_cmphex(readw(reg), ==, 0x2211);
    g_assert_cmphex(readw(reg + 2), ==, 0x4433);

    writeb(reg + 1, 0xaa);
    g_assert_cmphex(readl(reg), ==, 0x4433aa11);
    writew(reg + 2, 0xbbcc);
    g_assert_cmphex(readl(reg), ==, 0xbbccaa11);
}

/* A PLL takes an update at once, and locks out of bypass and reset. */
static void test_pll(void)
{
    /* It is already on when the guest starts. */
    g_assert_cmphex(readl(PLL_MODE), ==, 1u << 31 | 7);
    writel(PLL_MODE, 1 << 22 | 7);
    g_assert_cmphex(readl(PLL_MODE), ==, 1u << 31 | 7);

    writel(PLL_MODE, 1 << 22);
    g_assert_cmphex(readl(PLL_MODE), ==, 0);
    writel(PLL_MODE, 1 << 1);
    g_assert_cmphex(readl(PLL_MODE), ==, 1 << 1);
    writel(PLL_MODE, 1 << 22 | 3 << 1);
    g_assert_cmphex(readl(PLL_MODE), ==, 1u << 31 | 3 << 1);
    writel(PLL_MODE, 1u << 31 | 7);
    g_assert_cmphex(readl(PLL_MODE), ==, 1u << 31 | 7);
    writel(PLL_MODE, 1u << 31);
    g_assert_cmphex(readl(PLL_MODE), ==, 0);

    /* An older PLL, off at the start, has a status register. */
    g_assert_cmphex(readl(OLD_PLL_MODE + 0x1c), ==, 0);
    writel(OLD_PLL_MODE, 1 << 1);
    g_assert_cmphex(readl(OLD_PLL_MODE + 0x1c), ==, 0);
    writel(OLD_PLL_MODE, 3 << 1);
    g_assert_cmphex(readl(OLD_PLL_MODE), ==, 3 << 1);
    g_assert_cmphex(readl(OLD_PLL_MODE + 0x1c), ==, 1 << 16);
    writel(OLD_PLL_MODE, 0);
    g_assert_cmphex(readl(OLD_PLL_MODE + 0x1c), ==, 0);
}

/* Clock generators take a new configuration at once. */
static void test_rcg(void)
{
    static const uint32_t cmd[] = {
        0x0180100c, 0x0180200c, 0x04080028, 0x04181214,
    };

    /* Guests look at how the boot stage has set the modem's bus clock. */
    g_assert_cmphex(readl(BUS_CLOCK_CFG), ==, 1);

    for (int i = 0; i < ARRAY_SIZE(cmd); i++) {
        writel(cmd[i] + 4, 0x101);
        writel(cmd[i], 3);
        g_assert_cmphex(readl(cmd[i]), ==, 2);
        g_assert_cmphex(readl(cmd[i] + 4), ==, 0x101);
    }
}

/* A modem block reports that it is on. */
static void test_switch(void)
{
    g_assert_cmphex(readl(SWITCH), ==, 0);
    writel(SWITCH, 1);
    g_assert_cmphex(readl(SWITCH), ==, 0x10001);
    writel(SWITCH, 0);
    g_assert_cmphex(readl(SWITCH), ==, 0);
}

/* Guests wait until a clock that they turned off reports that it is off. */
static void test_clk_branch(void)
{
    for (uint32_t reg = CLK_BRANCH_FIRST; reg <= CLK_BRANCH_LAST; reg += 4) {
        g_assert_cmphex(readl(reg), ==, 0x80000000);
        writel(reg, 1);
        g_assert_cmphex(readl(reg), ==, 1);
        writel(reg, 0);
        g_assert_cmphex(readl(reg), ==, 0x80000000);
    }
}

/* Guests wait until the switch reports its new state. */
static void test_power_switch(void)
{
    g_assert_cmphex(readl(GDSC_REG), ==, 1);
    writel(GDSC_REG, 0x003330e4);
    g_assert_cmphex(readl(GDSC_REG), ==, 0xa03330e4);
    writel(GDSC_REG, readl(GDSC_REG) | 1);
    g_assert_cmphex(readl(GDSC_REG), ==, 0x003330e5);
}

/* Guests wait until the clock has stopped or runs again. */
static void test_gnss_clock(void)
{
    g_assert_cmphex(readl(GNSS_CLOCK), ==, 0x02000000);
    writel(GNSS_CLOCK, 0x4ffd);
    g_assert_cmphex(readl(GNSS_CLOCK), ==, 0x4ffd);
    writel(GNSS_CLOCK, 0x4ff5);
    g_assert_cmphex(readl(GNSS_CLOCK), ==, 0x02004ff5);
}

/* The status of the DSP's coprocessor follows its power bit. */
static void test_coprocessor_power(void)
{
    g_assert_cmphex(readl(COPROC_STATUS), ==, 0);
    writel(COPROC_POWER, 0x003c00ff);
    g_assert_cmphex(readl(COPROC_STATUS), ==, 0);
    writel(COPROC_POWER, 0x011c00ff);
    g_assert_cmphex(readl(COPROC_POWER), ==, 0x011c00ff);
    g_assert_cmphex(readl(COPROC_STATUS), ==, 1);
    writel(COPROC_POWER, 0x001c00ff);
    g_assert_cmphex(readl(COPROC_STATUS), ==, 0);
}

/* Guests check that their sequence fits before they write it. */
static void test_power_sequencer(void)
{
    uint32_t last = (readl(SAW2_ID) >> 24) - 1;

    g_assert_cmpuint(last, ==, 31);
    writel(SAW2_SEQ + 4 * last, 0x12345678);
    g_assert_cmphex(readl(SAW2_SEQ + 4 * last), ==, 0x12345678);
}

/* This core has no vector registers to print. */
static void test_info_registers(void)
{
    g_autofree char *out = qtest_hmp(global_qtest, "info registers -a");

    g_assert_nonnull(strstr(out, "General Purpose Registers"));
    g_assert_null(strstr(out, "Vector Registers"));
}

static const uint32_t nop[] = { 0x7f00c000 };

/* Write an ELF image with this code at the start of memory. */
static char *create_kernel(const uint32_t *code, size_t words)
{
    struct {
        Elf32_Ehdr eh;
        Elf32_Phdr ph;
        uint32_t code[128];
    } elf = {
        .eh = {
            .e_ident = { ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3,
                         ELFCLASS32, ELFDATA2LSB, EV_CURRENT },
            .e_type = cpu_to_le16(ET_EXEC),
            .e_machine = cpu_to_le16(EM_HEXAGON),
            .e_version = cpu_to_le32(EV_CURRENT),
            .e_entry = cpu_to_le32(DDR_BASE),
            .e_phoff = cpu_to_le32(sizeof(Elf32_Ehdr)),
            .e_ehsize = cpu_to_le16(sizeof(Elf32_Ehdr)),
            .e_phentsize = cpu_to_le16(sizeof(Elf32_Phdr)),
            .e_phnum = cpu_to_le16(1),
        },
        .ph = {
            .p_type = cpu_to_le32(PT_LOAD),
            .p_offset = cpu_to_le32(sizeof(Elf32_Ehdr) + sizeof(Elf32_Phdr)),
            .p_vaddr = cpu_to_le32(DDR_BASE),
            .p_paddr = cpu_to_le32(DDR_BASE),
            .p_filesz = cpu_to_le32(sizeof(elf.code)),
            .p_memsz = cpu_to_le32(sizeof(elf.code)),
            .p_flags = cpu_to_le32(PF_R | PF_X),
        },
    };
    GError *err = NULL;
    char *path;
    int fd;

    g_assert_cmpuint(words, <=, ARRAY_SIZE(elf.code));
    for (size_t i = 0; i < words; i++) {
        elf.code[i] = cpu_to_le32(code[i]);
    }
    fd = g_file_open_tmp("mdm9607-XXXXXX.elf", &path, &err);
    g_assert_no_error(err);
    g_assert_cmpint(write(fd, &elf, sizeof(elf)), ==, sizeof(elf));
    close(fd);
    return path;
}

/* A guest in user mode goes on after a write to a coprocessor's register. */
static void test_coprocessor_write(void)
{
    static const uint32_t code[] = {
        0x00004400, 0x7800c002,     /* r2 = ##0x10000 */
        0x6702c006,                 /* ssr = r2 */
        0x57c0c002,                 /* isync */
        0x01235159, 0x7800c701,     /* r1 = ##0x12345678 */
        0x6261c000,                 /* the coprocessor's register = r1 */
        0x08804040, 0x7800c000,     /* r0 = ##0x88001000 */
        0xa180c100,                 /* memw(r0) = r1 */
        0x5800c000,                 /* jump to itself */
    };
    g_autofree char *kernel = create_kernel(code, ARRAY_SIZE(code));
    g_autofree char *args = g_strdup_printf("-machine mdm9607-modem "
                                            "-accel tcg -kernel %s", kernel);
    QTestState *qts = qtest_init(args);
    uint32_t val = 0;

    unlink(kernel);
    for (int i = 0; i < 1000 && val != 0x12345678; i++) {
        g_usleep(10 * 1000);
        val = qtest_readl(qts, 0x88001000);
    }
    g_assert_cmphex(val, ==, 0x12345678);
    qtest_quit(qts);
}

/* With a kernel, shared memory looks like the boot loader has run. */
static void test_shared_memory(void)
{
    g_autofree char *kernel = create_kernel(nop, ARRAY_SIZE(nop));
    g_autofree char *args = g_strdup_printf("-machine mdm9607-modem "
                                            "-kernel %s", kernel);
    QTestState *qts = qtest_init(args);
    uint32_t info, heap = SMEM_BASE + 0xc0, toc = SMEM_BASE + 0xd0;
    uint32_t end = 0;

    unlink(kernel);
    g_assert_cmphex(qtest_readl(qts, DDR_BASE), ==, 0x7f00c000);

    info = qtest_readl(qts, SMEM_INFO_REG);
    g_assert_cmphex(qtest_readl(qts, info), ==, 0x49494953);
    g_assert_cmphex(qtest_readl(qts, info + 4), ==, SMEM_SIZE);
    g_assert_cmphex(qtest_readl(qts, info + 8), ==, SMEM_BASE);

    /* The fixed items exist, and the heap is free after the last item. */
    for (int i = 0; i < 512; i++) {
        uint32_t allocated = qtest_readl(qts, toc + i * 16);

        if (i < 9) {
            g_assert_cmpuint(allocated, ==, 1);
        }
        if (allocated) {
            end = MAX(end, qtest_readl(qts, toc + i * 16 + 4) +
                           qtest_readl(qts, toc + i * 16 + 8));
        }
    }
    g_assert_cmpuint(qtest_readl(qts, heap), ==, 1);
    g_assert_cmphex(qtest_readl(qts, heap + 4), ==, end);
    g_assert_cmphex(SMEM_BASE + end + qtest_readl(qts, heap + 8), ==,
                    info & ~0xfff);

    /* Version 11 of the memory map, written by the boot loader */
    g_assert_cmphex(qtest_readl(qts, SMEM_BASE + 0x40 + 7 * 4) >> 16, ==, 11);
    qtest_quit(qts);
}

/* Return the address of an item in shared memory after checking its size. */
static uint32_t smem_item(QTestState *qts, int item, uint32_t size)
{
    uint32_t entry = SMEM_BASE + 0xd0 + item * 16;

    g_assert_cmpuint(qtest_readl(qts, entry), ==, 1);
    g_assert_cmphex(qtest_readl(qts, entry + 8), ==, size);
    return SMEM_BASE + qtest_readl(qts, entry + 4);
}

/* The channel to the power management processor waits for the guest. */
static void test_rpm_channel(void)
{
    g_autofree char *kernel = create_kernel(nop, ARRAY_SIZE(nop));
    g_autofree char *args = g_strdup_printf("-machine mdm9607-modem "
                                            "-kernel %s", kernel);
    /* state, DSR, CTS, CD, RI, head, tail, state changed, block, tail, head */
    static const uint32_t rpm_half[11] = { 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0 };
    QTestState *qts = qtest_init(args);
    uint32_t table, info, fifo;
    char name[20];

    unlink(kernel);
    table = smem_item(qts, 13, 64 * 32);
    /*
     * Entry 0 stays free for the data channel, which always has number 0.  The
     * modem has the next one, and the application processor the one after it.
     */
    for (int i = 1; i <= 2; i++) {
        uint32_t entry = table + i * 32;

        qtest_memread(qts, entry, name, sizeof(name));
        g_assert_cmpstr(name, ==, "rpm_requests");
        g_assert_cmpuint(qtest_readl(qts, entry + 20), ==, i);
        g_assert_cmphex(qtest_readl(qts, entry + 24), ==,
                        (i == 1 ? 16 : 15) | 1 << 9);
        g_assert_cmpuint(qtest_readl(qts, entry + 28), ==, 1);
    }
    for (int i = 0; i < 64 * 32; i += 4) {
        if (i / 32 != 1 && i / 32 != 2) {
            g_assert_cmphex(qtest_readl(qts, table + i), ==, 0);
        }
    }

    /* The guest's half comes first and is closed. */
    info = smem_item(qts, 15, 2 * sizeof(rpm_half));
    for (int i = 0; i < ARRAY_SIZE(rpm_half); i++) {
        g_assert_cmpuint(qtest_readl(qts, info + i * 4), ==, 0);
        g_assert_cmpuint(qtest_readl(qts, info + sizeof(rpm_half) + i * 4),
                         ==, rpm_half[i]);
    }

    fifo = smem_item(qts, 339, 2 * 1024);
    for (int i = 0; i < 2 * 1024; i += 4) {
        g_assert_cmphex(qtest_readl(qts, fifo + i), ==, 0);
    }

    /* A reset closes the channel again. */
    qtest_writel(qts, info, 2);
    qtest_writel(qts, info + sizeof(rpm_half), 2);
    qtest_system_reset(qts);
    g_assert_cmpuint(qtest_readl(qts, info), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, info + sizeof(rpm_half)), ==, 1);
    qtest_quit(qts);
}

#define NAND_PAGE       (4096 + 256)
#define NAND_BLOCK      (64 * NAND_PAGE)

/* Write a block that holds a partition table of this age with one partition. */
static void write_partition_block(uint8_t *image, unsigned block, uint32_t age)
{
    uint8_t *p = image + block * NAND_BLOCK;
    const uint32_t head[] = { 0xfe569fac, 0xcd7f127a, 4, age };
    const uint32_t table[] = { 0x55ee73aa, 0xe35ebddb, 4, 1 };

    for (int i = 0; i < 4; i++) {
        stl_le_p(p + i * 4, head[i]);
        stl_le_p(p + NAND_PAGE + i * 4, table[i]);
    }
    p += NAND_PAGE;
    memcpy(p + 16, "0:TEST", 7);
    stl_le_p(p + 32, block);
    /*
     * The bytes on both sides of the bad block byte, and the first one of the
     * next codeword.
     */
    p[371] = 0x71;
    p[372] = 0xff;
    p[373] = 0x72;
    p[532] = 0x73;
}

/* The boot loader copies the newest partition table from the flash. */
static void test_partitions(void)
{
    const uint32_t size = 16 + 48 * 28;
    g_autofree char *kernel = create_kernel(nop, ARRAY_SIZE(nop));
    g_autofree uint8_t *flash = g_malloc(4 * NAND_BLOCK);
    g_autofree char *path = NULL;
    g_autofree char *args = NULL;
    QTestState *qts;
    uint32_t item;
    int fd;

    memset(flash, 0xff, 4 * NAND_BLOCK);
    write_partition_block(flash, 1, 6);
    write_partition_block(flash, 2, 7);
    write_partition_block(flash, 3, 5);
    fd = g_file_open_tmp("mdm9607-XXXXXX.bin", &path, NULL);
    g_assert_cmpint(write(fd, flash, 4 * NAND_BLOCK), ==, 4 * NAND_BLOCK);
    close(fd);

    args = g_strdup_printf("-machine mdm9607-modem -kernel %s "
                           "-drive if=mtd,format=raw,file=%s", kernel, path);
    qts = qtest_init(args);
    unlink(kernel);
    unlink(path);
    item = smem_item(qts, 9, size);
    g_assert_cmphex(qtest_readl(qts, item), ==, 0x55ee73aa);
    g_assert_cmpuint(qtest_readl(qts, item + 32), ==, 2);
    g_assert_cmphex(qtest_readb(qts, item + 371), ==, 0x71);
    g_assert_cmphex(qtest_readb(qts, item + 372), ==, 0x72);
    g_assert_cmphex(qtest_readb(qts, item + 516), ==, 0x73);
    /* The heap goes on after it. */
    g_assert_cmphex(SMEM_BASE + qtest_readl(qts, SMEM_BASE + 0xc4), ==,
                    item + size);
    qtest_quit(qts);

    /* Without a flash there is no table. */
    g_assert_cmpuint(readl(SMEM_BASE + 0xd0 + 9 * 16), ==, 0);
}

/* One half of the channel, from the start of the item */
enum { SMD_STATE = 0, SMD_HEAD_MOVED = 20, SMD_TAIL_MOVED = 24,
       SMD_STATE_CHANGED = 28, SMD_TAIL = 36, SMD_HEAD = 40 };

#define SMD_FIFO_SIZE   1024
#define IPC_REG         0x04105000
#define L2VIC_TYPE1     0x04110284
#define L2VIC_PENDING1  0x04110504
#define RPM_REQ         0x00716572 /* "req" */
#define RPM_SMPA        0x61706d73 /* "smpa" */
#define RPM_BLAT        0x74616c62 /* "blat" */
#define RPM_MSG_ID      0x2367736d /* "msg#" */

typedef struct RpmChannel {
    QTestState *qts;
    uint32_t modem, rpm;            /* the halves */
    uint32_t tx, rx;                /* the FIFOs, as the guest sees them */
} RpmChannel;

static uint32_t fifo_word(RpmChannel *c, uint32_t fifo, uint32_t pos)
{
    return qtest_readl(c->qts, fifo + pos % SMD_FIFO_SIZE);
}

/* Put a request with one setting of 4 bytes in the FIFO. */
static void rpm_queue(RpmChannel *c, uint32_t service, uint32_t set,
                      uint32_t type, uint32_t msg_id)
{
    const uint32_t words[] = {
        40, 0, 0, 0, 0, service, 32, msg_id, set, type, 3, 12,
        0x6e657773, 4, 1,
    };
    uint32_t head = qtest_readl(c->qts, c->modem + SMD_HEAD);

    for (int i = 0; i < ARRAY_SIZE(words); i++) {
        qtest_writel(c->qts, c->tx + (head + i * 4) % SMD_FIFO_SIZE, words[i]);
    }
    qtest_writel(c->qts, c->modem + SMD_HEAD,
                 (head + sizeof(words)) % SMD_FIFO_SIZE);
    qtest_writel(c->qts, c->modem + SMD_HEAD_MOVED, 1);
}

/* Ring the doorbell; returns whether the RPM raised its interrupt. */
static bool rpm_ring(RpmChannel *c)
{
    qtest_writel(c->qts, L2VIC_PENDING1, 0);
    g_assert_cmphex(qtest_readl(c->qts, L2VIC_PENDING1) & 1, ==, 0);
    qtest_writel(c->qts, IPC_REG, 1);
    return qtest_readl(c->qts, L2VIC_PENDING1) & 1;
}

/* Check and take one reply. */
static void rpm_check_reply(RpmChannel *c, uint32_t msg_id)
{
    const uint32_t want[] = { 20, 0, 0, 0, 0, RPM_REQ, 12, RPM_MSG_ID, 4,
                              msg_id };
    uint32_t tail = qtest_readl(c->qts, c->rpm + SMD_TAIL);

    for (int i = 0; i < ARRAY_SIZE(want); i++) {
        g_assert_cmphex(fifo_word(c, c->rx, tail + i * 4), ==, want[i]);
    }
    qtest_writel(c->qts, c->rpm + SMD_TAIL,
                 (tail + sizeof(want)) % SMD_FIFO_SIZE);
}

static void rpm_check_empty(RpmChannel *c)
{
    g_assert_cmphex(qtest_readl(c->qts, c->rpm + SMD_HEAD), ==,
                    qtest_readl(c->qts, c->rpm + SMD_TAIL));
    g_assert_cmphex(qtest_readl(c->qts, c->modem + SMD_HEAD), ==,
                    qtest_readl(c->qts, c->modem + SMD_TAIL));
}

/* The power management processor acknowledges requests. */
static void test_rpm_requests(void)
{
    g_autofree char *kernel = create_kernel(nop, ARRAY_SIZE(nop));
    g_autofree char *args = g_strdup_printf("-machine mdm9607-modem "
                                            "-kernel %s", kernel);
    QTestState *qts = qtest_init(args);
    RpmChannel c = { .qts = qts };
    uint32_t head, tail;

    unlink(kernel);
    c.modem = smem_item(qts, 15, 88);
    c.rpm = c.modem + 44;
    c.tx = smem_item(qts, 339, 2 * SMD_FIFO_SIZE);
    c.rx = c.tx + SMD_FIFO_SIZE;
    qtest_writel(qts, L2VIC_TYPE1, 1);

    /* Nothing happens before the guest has opened its half. */
    rpm_queue(&c, RPM_REQ, 0, RPM_SMPA, 1);
    g_assert_false(rpm_ring(&c));
    g_assert_cmpuint(qtest_readl(qts, c.rpm + SMD_STATE), ==, 1);
    g_assert_cmpuint(qtest_readl(qts, c.rpm + SMD_HEAD), ==, 0);

    qtest_writel(qts, c.rpm + SMD_STATE_CHANGED, 0);
    qtest_writel(qts, c.modem + SMD_STATE, 2);
    qtest_writel(qts, c.modem + SMD_STATE_CHANGED, 1);
    g_assert_true(rpm_ring(&c));
    g_assert_cmpuint(qtest_readl(qts, c.rpm + SMD_STATE), ==, 2);
    g_assert_cmpuint(qtest_readl(qts, c.rpm + SMD_STATE_CHANGED), ==, 1);
    g_assert_cmpuint(qtest_readl(qts, c.modem + SMD_STATE_CHANGED), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, c.modem + SMD_HEAD_MOVED), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, c.rpm + SMD_HEAD_MOVED), ==, 1);
    g_assert_cmpuint(qtest_readl(qts, c.rpm + SMD_TAIL_MOVED), ==, 1);
    rpm_check_reply(&c, 1);
    rpm_check_empty(&c);
    g_assert_false(rpm_ring(&c));

    /* Several at once, often enough for both FIFOs to wrap around */
    for (int i = 0; i < 20; i++) {
        for (int j = 0; j < 3; j++) {
            rpm_queue(&c, RPM_REQ, j & 1, RPM_SMPA, 0x12340000 + i * 3 + j);
        }
        g_assert_true(rpm_ring(&c));
        for (int j = 0; j < 3; j++) {
            rpm_check_reply(&c, 0x12340000 + i * 3 + j);
        }
        rpm_check_empty(&c);
    }

    /* Requests of an unknown kind are taken but get no answer. */
    rpm_queue(&c, 0x00646172, 0, RPM_SMPA, 100);
    rpm_queue(&c, RPM_REQ, 2, RPM_SMPA, 101);
    rpm_queue(&c, RPM_REQ, 0, 0x21212121, 102);
    rpm_queue(&c, RPM_REQ, 0, RPM_BLAT, 103);
    g_assert_true(rpm_ring(&c));
    rpm_check_reply(&c, 103);
    rpm_check_empty(&c);

    /* An incomplete request waits for the rest. */
    tail = qtest_readl(qts, c.modem + SMD_HEAD);
    rpm_queue(&c, RPM_REQ, 0, RPM_SMPA, 104);
    head = qtest_readl(qts, c.modem + SMD_HEAD);
    qtest_writel(qts, c.modem + SMD_HEAD, (tail + 24) % SMD_FIFO_SIZE);
    g_assert_false(rpm_ring(&c));
    g_assert_cmphex(qtest_readl(qts, c.modem + SMD_TAIL), ==, tail);
    qtest_writel(qts, c.modem + SMD_HEAD, head);
    g_assert_true(rpm_ring(&c));
    rpm_check_reply(&c, 104);

    /* So does a request while there is no room for the reply. */
    for (int i = 0; i < 26; i++) {
        rpm_queue(&c, RPM_REQ, 0, RPM_SMPA, 200 + i);
        g_assert_cmpint(rpm_ring(&c), ==, i < 25);
    }
    for (int i = 0; i < 25; i++) {
        rpm_check_reply(&c, 200 + i);
    }
    g_assert_true(rpm_ring(&c));
    rpm_check_reply(&c, 225);
    rpm_check_empty(&c);
    qtest_quit(qts);
}

/* Offsets in one half of a channel with byte-sized flags */
enum { PEER_STATE = 0, PEER_DSR = 4, PEER_CTS = 5, PEER_CD = 6,
       PEER_HEAD_MOVED = 8, PEER_TAIL_MOVED = 9, PEER_STATE_CHANGED = 10,
       PEER_TAIL = 12, PEER_HEAD = 16, PEER_HALF = 20 };

#define PEER_CID        5
#define PEER_FIFO_SIZE  64
#define PEER_INFO       (SMEM_BASE + 0x80000)
#define PEER_GUEST      (PEER_INFO + PEER_HALF)
#define PEER_TX         (PEER_INFO + 0x100)     /* to the guest */
#define PEER_RX         (PEER_TX + PEER_FIFO_SIZE)
#define PEER_DOORBELL   0x10
#define PEER_LINE       (1 << 4)                /* line 36 */

static void peer_add_item(QTestState *qts, int item, uint32_t addr,
                          uint32_t size)
{
    uint32_t entry = SMEM_BASE + 0xd0 + item * 16;

    qtest_writel(qts, entry + 4, addr - SMEM_BASE);
    qtest_writel(qts, entry + 8, size);
    qtest_writel(qts, entry, 1);
}

/* Create a channel as the guest does, with its half about to open. */
static void peer_add_channel(QTestState *qts, const char *name, uint32_t flags)
{
    uint32_t entry = smem_item(qts, 13, 64 * 32) + PEER_CID * 32;

    qtest_memset(qts, PEER_INFO, 0, 0x100 + 2 * PEER_FIFO_SIZE);
    peer_add_item(qts, 14 + PEER_CID, PEER_INFO, 2 * PEER_HALF);
    peer_add_item(qts, 338 + PEER_CID, PEER_TX, 2 * PEER_FIFO_SIZE);
    qtest_memwrite(qts, entry, name, strlen(name) + 1);
    qtest_writel(qts, entry + 20, PEER_CID);
    qtest_writel(qts, entry + 24, flags);
    qtest_writel(qts, entry + 28, 1);
    qtest_writel(qts, PEER_GUEST + PEER_STATE, 1);
    qtest_writeb(qts, PEER_GUEST + PEER_STATE_CHANGED, 1);
}

/* Returns whether the line was raised since the last call. */
static bool peer_line(QTestState *qts)
{
    bool raised = qtest_readl(qts, L2VIC_PENDING1) & PEER_LINE;

    qtest_writel(qts, L2VIC_PENDING1, 0);
    return raised;
}

static bool peer_ring(QTestState *qts)
{
    peer_line(qts);
    qtest_writel(qts, IPC_REG, PEER_DOORBELL);
    return peer_line(qts);
}

/* Send text from the guest and check that it arrives. */
static void peer_guest_sends(QTestState *qts, int fd, const char *text)
{
    uint32_t head = qtest_readl(qts, PEER_GUEST + PEER_HEAD);
    size_t len = strlen(text), got = 0;
    char buf[PEER_FIFO_SIZE];

    for (size_t i = 0; i < len; i++) {
        qtest_writeb(qts, PEER_RX + (head + i) % PEER_FIFO_SIZE, text[i]);
    }
    head = (head + len) % PEER_FIFO_SIZE;
    qtest_writel(qts, PEER_GUEST + PEER_HEAD, head);
    qtest_writeb(qts, PEER_GUEST + PEER_HEAD_MOVED, 1);
    qtest_writeb(qts, PEER_INFO + PEER_TAIL_MOVED, 0);
    g_assert_true(peer_ring(qts));
    g_assert_cmpuint(qtest_readl(qts, PEER_GUEST + PEER_TAIL), ==, head);
    g_assert_cmpuint(qtest_readb(qts, PEER_GUEST + PEER_HEAD_MOVED), ==, 0);
    g_assert_cmpuint(qtest_readb(qts, PEER_INFO + PEER_TAIL_MOVED), ==, 1);
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);

        g_assert_cmpint(n, >, 0);
        got += n;
    }
    g_assert_cmpmem(buf, got, text, len);
}

/* Wait until the guest has this many bytes to read. */
static void peer_wait_used(QTestState *qts, uint32_t used)
{
    uint32_t head, tail = qtest_readl(qts, PEER_INFO + PEER_TAIL);

    head = (tail + used) % PEER_FIFO_SIZE;
    for (int i = 0; i < 1000; i++) {
        if (qtest_readl(qts, PEER_INFO + PEER_HEAD) == head) {
            break;
        }
        g_usleep(1000);
    }
    g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_HEAD), ==, head);
    g_assert_cmpuint(qtest_readb(qts, PEER_INFO + PEER_HEAD_MOVED), ==, 1);
}

static void peer_guest_reads(QTestState *qts, const char *want, size_t len)
{
    uint32_t tail = qtest_readl(qts, PEER_INFO + PEER_TAIL);

    for (size_t i = 0; i < len; i++) {
        g_assert_cmphex(qtest_readb(qts, PEER_TX + (tail + i) % PEER_FIFO_SIZE),
                        ==, want[i]);
    }
    qtest_writeb(qts, PEER_INFO + PEER_HEAD_MOVED, 0);
    qtest_writel(qts, PEER_INFO + PEER_TAIL, (tail + len) % PEER_FIFO_SIZE);
    qtest_writeb(qts, PEER_GUEST + PEER_TAIL_MOVED, 1);
}

static QTestState *peer_init(int *fd)
{
    g_autofree char *kernel = create_kernel(nop, ARRAY_SIZE(nop));
    g_autofree char *args = g_strdup_printf("-machine mdm9607-modem,"
                                            "smd-channels=TEST:SECOND "
                                            "-serial null -kernel %s",
                                            kernel);
    QTestState *qts = qtest_init_with_serial(args, fd);

    unlink(kernel);
    qtest_writel(qts, L2VIC_TYPE1, PEER_LINE);
    return qts;
}

/* The far end of a channel opens with the guest and passes data on. */
static void test_smd_peer(void)
{
    char text[100];
    QTestState *qts;
    size_t unread;
    bool full;
    int fd;

    qts = peer_init(&fd);
    /* No such channel yet */
    g_assert_false(peer_ring(qts));
    peer_add_channel(qts, "TEST", 1 << 8);
    g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_STATE), ==, 0);

    /* Left over from an earlier use */
    qtest_writel(qts, PEER_INFO + PEER_HEAD, 7);
    qtest_writel(qts, PEER_INFO + PEER_TAIL, 3);
    /* Only its own doorbell counts. */
    qtest_writel(qts, IPC_REG, 0xffffffef);
    g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_STATE), ==, 0);
    g_assert_true(peer_ring(qts));
    g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_STATE), ==, 2);
    g_assert_cmpuint(qtest_readb(qts, PEER_INFO + PEER_DSR), ==, 1);
    g_assert_cmpuint(qtest_readb(qts, PEER_INFO + PEER_CTS), ==, 1);
    g_assert_cmpuint(qtest_readb(qts, PEER_INFO + PEER_CD), ==, 1);
    g_assert_cmpuint(qtest_readb(qts, PEER_INFO + PEER_STATE_CHANGED), ==, 1);
    g_assert_cmpuint(qtest_readb(qts, PEER_GUEST + PEER_STATE_CHANGED), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_HEAD), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_TAIL), ==, 0);

    /* Input waits until the guest has opened its half too. */
    for (int i = 0; i < sizeof(text); i++) {
        text[i] = 'a' + i % 26;
    }
    g_assert_cmpint(write(fd, text, sizeof(text)), ==, sizeof(text));
    g_usleep(50 * 1000);
    g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_HEAD), ==, 0);
    peer_line(qts);
    qtest_writel(qts, PEER_GUEST + PEER_STATE, 2);
    qtest_writel(qts, IPC_REG, PEER_DOORBELL);

    /* One byte of the FIFO stays free; the rest follows when there is room. */
    peer_wait_used(qts, PEER_FIFO_SIZE - 1);
    g_assert_true(peer_line(qts));
    peer_guest_reads(qts, text, 40);
    peer_ring(qts);
    g_assert_cmpuint(qtest_readb(qts, PEER_GUEST + PEER_TAIL_MOVED), ==, 0);
    peer_wait_used(qts, 60);
    peer_guest_reads(qts, text + 40, 60);

    /* Often enough to wrap around */
    for (int i = 0; i < 20; i++) {
        peer_guest_sends(qts, fd, "From the guest\r\n");
    }
    g_assert_false(peer_ring(qts));

    /* What nobody reads stays in the FIFO, and follows later. */
    unread = 0;
    do {
        uint32_t head = qtest_readl(qts, PEER_GUEST + PEER_HEAD);

        qtest_memset(qts, PEER_RX, 'x', PEER_FIFO_SIZE);
        head = (head + 50) % PEER_FIFO_SIZE;
        qtest_writel(qts, PEER_GUEST + PEER_HEAD, head);
        unread += 50;
        peer_ring(qts);
        full = qtest_readl(qts, PEER_GUEST + PEER_TAIL) != head;
    } while (!full && unread < 16 * 1024 * 1024);
    g_assert_true(full);
    while (unread) {
        ssize_t n = read(fd, text, MIN(unread, sizeof(text)));

        g_assert_cmpint(n, >, 0);
        unread -= n;
    }
    g_assert_cmpuint(qtest_readl(qts, PEER_GUEST + PEER_TAIL), ==,
                     qtest_readl(qts, PEER_GUEST + PEER_HEAD));
    peer_ring(qts);

    /* It closes with the guest. */
    qtest_writel(qts, PEER_GUEST + PEER_STATE, 0);
    g_assert_true(peer_ring(qts));
    g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_STATE), ==, 0);
    g_assert_cmpuint(qtest_readb(qts, PEER_INFO + PEER_DSR), ==, 0);
    g_assert_false(peer_ring(qts));
    close(fd);
    qtest_quit(qts);
}

/* The named channels open, whether they carry packets or not, and no others. */
static void test_smd_peer_other(void)
{
    static const struct {
        const char *name;
        uint32_t flags;
    } other[] = {
        { "TEST2", 1 << 8 }, { "TES", 1 << 8 }, { "TEST", 1 << 8 | 16 },
    }, named[] = {
        { "TEST", 1 << 9 }, { "SECOND", 1 << 8 },
    };
    int fd;
    QTestState *qts = peer_init(&fd);

    for (int i = 0; i < ARRAY_SIZE(other); i++) {
        peer_add_channel(qts, other[i].name, other[i].flags);
        g_assert_false(peer_ring(qts));
        g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_STATE), ==, 0);
    }
    for (int i = 0; i < ARRAY_SIZE(named); i++) {
        peer_add_channel(qts, named[i].name, named[i].flags);
        g_assert_true(peer_ring(qts));
        g_assert_cmpuint(qtest_readl(qts, PEER_INFO + PEER_STATE), ==, 2);
    }
    close(fd);
    qtest_quit(qts);
}

/*
 * The guest takes interrupts from the L2VIC on CPU interrupt 31.  It counts
 * them at INT_COUNT and stores the last VID behind that.
 */
/* The registers of interrupt lines 0 to 31 */
#define L2VIC_TYPE0     0x04110280
#define L2VIC_PENDING0  0x04110500
#define RADIO_LINE      (1 << 27)

static void radio_check(QTestState *qts, uint32_t flags, uint32_t ack,
                        bool line)
{
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, RADIO_FLAGS), ==, flags);
    g_assert_cmphex(qtest_readl(qts, RADIO_ACK), ==, ack);
    g_assert_cmphex(qtest_readl(qts, L2VIC_PENDING0) & RADIO_LINE, ==,
                    line ? RADIO_LINE : 0);
}

/* The radio control processor starts and acknowledges what it is asked for. */
static void test_radio_processor(void)
{
    QTestState *qts = qtest_init("-machine mdm9607-modem");

    qtest_writel(qts, L2VIC_TYPE0, 0xffffffff);
    /* No program yet */
    qtest_writel(qts, RADIO_FLAGS, 0);
    qtest_writel(qts, RADIO_REQUEST, 8);
    qtest_writel(qts, RADIO_SIGNAL, 1);
    radio_check(qts, 0, 0, false);
    /* It takes a moment to start, and then sees the request made meanwhile. */
    qtest_writel(qts, RADIO_FLAGS, 1);
    g_assert_cmphex(qtest_readl(qts, RADIO_FLAGS), ==, 1);
    radio_check(qts, 3, 8, true);
    qtest_quit(qts);

    qts = qtest_init("-machine mdm9607-modem");
    qtest_writel(qts, RADIO_FLAGS, 1);
    radio_check(qts, 3, 0, false);
    qtest_writel(qts, L2VIC_TYPE0, 0xffffffff);
    /* Only the signal makes it look at the request, and only its bit 0. */
    qtest_writel(qts, RADIO_REQUEST, 9);
    radio_check(qts, 3, 0, false);
    qtest_writel(qts, RADIO_SIGNAL, 2);
    radio_check(qts, 3, 0, false);
    qtest_writel(qts, RADIO_SIGNAL, 1);
    radio_check(qts, 3, 9, true);
    qtest_quit(qts);
}

#define INT_COUNT       (DDR_BASE + 0x200)
#define INT_VID         (DDR_BASE + 0x204)
#define INT_MASK        (DDR_BASE + 0x208)
#define INT_READY       (DDR_BASE + 0x20c)
#define L2VIC_SOFT_INT1 0x04110484

static const uint32_t int_guest[] = {
    0x08004004, 0x7800c000,     /* r0 = ##0x80000100 */
    0x00414400, 0x7800c001,     /* r1 = ##0x04110000, the L2VIC */
    0x7800c062,                 /* r2 = #3, lines 32 and 33 */
    0x6700c010,                 /* evb = r0 */
    0xa181c2a1,                 /* memw(r1+#0x284) = r2, edge triggered */
    0xa181c281,                 /* memw(r1+#0x204) = r2, enable */
    0x07ff7fff, 0x7800c7e0,     /* r0 = ##0x7fffffff */
    0x6700c00a,                 /* imask = r0 */
    0x6e8ac000,                 /* r0 = imask */
    0x08004008, 0x7800c001,     /* r1 = ##INT_COUNT */
    0xa181c002,                 /* memw(r1+#8) = r0 */
    0x6e92c000,                 /* r0 = syscfg */
    0x8cc0c400,                 /* r0 = setbit(r0,#4), GIE */
    0x6700c012,                 /* syscfg = r0 */
    0x6e86c000,                 /* r0 = ssr */
    0x8cc0d120,                 /* r0 = clrbit(r0,#17), EX */
    0x8cc0d200,                 /* r0 = setbit(r0,#18), IE */
    0x6700c006,                 /* ssr = r0 */
    0x57c0c002,                 /* isync */
    0xa181c203,                 /* memw(r1+#12) = r2 */
    0x5800c000,                 /* jump to itself */
    /* handler, at 0x64 */
    0x6e95c003,                 /* r3 = vid */
    0xa181c301,                 /* memw(r1+#4) = r3 */
    0x08004000, 0x7800c003,     /* r3 = ##0x80000000 */
    0x6403c060,                 /* ciad(r3) */
    0x9181c003,                 /* r3 = memw(r1+#0) */
    0xb003c023,                 /* r3 = add(r3,#1) */
    0xa181c300,                 /* memw(r1+#0) = r3 */
    0x57e0c000,                 /* rte */
    /* the vector of interrupt 31 */
    [0x1bc / 4] = 0x59ffff54,   /* jump handler */
};

static void wait_for(QTestState *qts, uint32_t addr, uint32_t val)
{
    for (int i = 0; i < 1000 && qtest_readl(qts, addr) != val; i++) {
        g_usleep(10 * 1000);
    }
    g_assert_cmphex(qtest_readl(qts, addr), ==, val);
}

static void test_interrupt(void)
{
    g_autofree char *kernel = create_kernel(int_guest, ARRAY_SIZE(int_guest));
    g_autofree char *args = g_strdup_printf("-accel tcg -machine mdm9607-modem "
                                            "-kernel %s", kernel);
    QTestState *qts = qtest_init(args);

    unlink(kernel);
    wait_for(qts, INT_READY, 3);
    g_assert_cmphex(qtest_readl(qts, INT_MASK), ==, 0x7fffffff);
    g_assert_cmphex(qtest_readl(qts, INT_COUNT), ==, 0);

    /* The second one only arrives if the guest could complete the first. */
    for (int i = 0; i < 2; i++) {
        qtest_writel(qts, L2VIC_SOFT_INT1, 1 << i);
        wait_for(qts, INT_COUNT, i + 1);
        g_assert_cmpuint(qtest_readl(qts, INT_VID), ==, 32 + i);
    }
    qtest_quit(qts);
}

/*
 * The machine linked to the application processor, in a second process.  These
 * tests need the binary of the other target in QTEST_QEMU_BINARY_ARM.
 */
#define ARM_BINARY      "QTEST_QEMU_BINARY_ARM"
#define HW_LOCK         0x01908000
#define LINK_RAM_SIZE   0x10000000
#define LINK_CONTROL_SIZE 0x10000
#define LINK_CONTROL_LOCK 2                 /* the first one, in words */
#define LINK_COUNTER    (DDR_BASE + 0x01000000)
#define MODEM_IPC       0x04105000
#define MODEM_IPC_SHIFT 4
#define MODEM_LINES(x)  ((x) << 4)          /* 36 to 38 */
#define ARM_IPC         0x0b011008
#define ARM_IPC_SHIFT   12
#define ARM_GIC_PENDING 0x0b000204          /* interrupts 57 to 59 */
#define ARM_GIC_CLEAR   0x0b000284
#define ARM_GIC_CONFIG  0x0b000c0c
#define ARM_GIC_EDGE    (1u << 19 | 1u << 21 | 1u << 23)
#define ARM_LINES(x)    ((uint32_t)(x) << 25)

typedef struct Linked {
    char *dir;
    QTestState *arm;
    QTestState *modem;
} Linked;

static QTestState *link_start(Linked *l, bool arm, const char *extra)
{
    g_autofree char *args = g_strdup_printf(
        "-machine %s,memory-backend=ram,link-chardev=link,link-control=control "
        "-object memory-backend-file,id=ram,share=on,size=256M,mem-path=%s/ram "
        "-object memory-backend-file,id=control,share=on,size=64K,"
        "mem-path=%s/control "
        "-chardev socket,id=link,path=%s/socket%s %s",
        arm ? "mdm9607-linux" : "mdm9607-modem", l->dir, l->dir, l->dir,
        arm ? ",server=on,wait=off" : ",reconnect-ms=100", extra);

    return qtest_init_ext(arm ? ARM_BINARY : NULL, args, NULL, true);
}

static bool link_init(Linked *l)
{
    GError *err = NULL;

    if (!getenv(ARM_BINARY)) {
        g_test_skip(ARM_BINARY " is not set");
        return false;
    }
    l->dir = g_dir_make_tmp("mdm9607-XXXXXX", &err);
    g_assert_no_error(err);
    return true;
}

static void link_quit(Linked *l)
{
    static const char *const files[] = { "ram", "control", "socket" };

    qtest_quit(l->modem);
    qtest_quit(l->arm);
    for (int i = 0; i < ARRAY_SIZE(files); i++) {
        g_autofree char *path = g_build_filename(l->dir, files[i], NULL);

        unlink(path);
    }
    rmdir(l->dir);
    g_free(l->dir);
}

static void wait_for_bits(QTestState *qts, uint32_t addr, uint32_t mask,
                          uint32_t val)
{
    for (int i = 0; i < 1000 && (qtest_readl(qts, addr) & mask) != val; i++) {
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readl(qts, addr) & mask, ==, val);
}

/* Each line arrives on the other side, alone, and again after that. */
static void test_link_doorbells(void)
{
    Linked l;

    if (!link_init(&l)) {
        return;
    }
    l.arm = link_start(&l, true, "");
    l.modem = link_start(&l, false, "");
    qtest_writel(l.arm, ARM_GIC_CONFIG, ARM_GIC_EDGE);
    qtest_writel(l.modem, L2VIC_TYPE1, MODEM_LINES(7));

    /* The RAM is one, and the application processor has prepared it. */
    g_assert_cmphex(qtest_readl(l.modem, qtest_readl(l.modem, SMEM_INFO_REG)),
                    ==, 0x49494953);
    qtest_writel(l.modem, LINK_COUNTER, 0x12345678);
    g_assert_cmphex(qtest_readl(l.arm, LINK_COUNTER), ==, 0x12345678);

    for (int i = 0; i < 6; i++) {
        int line = i % 3;

        qtest_writel(l.arm, ARM_IPC, 1u << (ARM_IPC_SHIFT + line));
        wait_for_bits(l.modem, L2VIC_PENDING1, MODEM_LINES(7),
                      MODEM_LINES(1 << line));
        qtest_writel(l.modem, L2VIC_PENDING1, 0);
        wait_for_bits(l.modem, L2VIC_PENDING1, MODEM_LINES(7), 0);

        qtest_writel(l.modem, MODEM_IPC, 1u << (MODEM_IPC_SHIFT + line));
        wait_for_bits(l.arm, ARM_GIC_PENDING, ARM_LINES(7),
                      ARM_LINES(1 << line));
        qtest_writel(l.arm, ARM_GIC_CLEAR, ARM_LINES(7));
        wait_for_bits(l.arm, ARM_GIC_PENDING, ARM_LINES(7), 0);
    }
    link_quit(&l);
}

typedef struct LockUser {
    QTestState *qts;
    uint32_t id;
    int rounds;
    uint64_t busy;
} LockUser;

static void *lock_user(void *opaque)
{
    LockUser *u = opaque;

    for (int i = 0; i < u->rounds; i++) {
        for (;;) {
            qtest_writel(u->qts, HW_LOCK, u->id);
            if (qtest_readl(u->qts, HW_LOCK) == u->id) {
                break;
            }
            u->busy++;
        }
        qtest_writel(u->qts, LINK_COUNTER,
                     qtest_readl(u->qts, LINK_COUNTER) + 1);
        qtest_writel(u->qts, HW_LOCK, 0);
    }
    return NULL;
}

/*
 * Accesses through the test protocol are too slow to meet another one in the
 * middle of a change of the lock.  So this user changes the lock and the
 * counter in the files themselves.  It keeps the lock for a while: if both
 * sides believe that they have it, one of them loses the other's changes.
 */
#define FAST_HOLD_NS    10000
#define FAST_FREE_NS    5000

typedef struct FastUser {
    uint32_t *lock;
    uint32_t *counter;
    uint32_t rounds;
    bool stop;
} FastUser;

static void spin(int64_t ns)
{
    int64_t end = get_clock() + ns;

    while (get_clock() < end) {
        cpu_relax();
    }
}

static void *fast_lock_user(void *opaque)
{
    FastUser *u = opaque;

    while (!qatomic_read(&u->stop)) {
        if (!qatomic_cmpxchg(u->lock, 0, 3)) {
            uint32_t count = qatomic_read(u->counter);

            spin(FAST_HOLD_NS);
            qatomic_set(u->counter, count + 1);
            u->rounds++;
            qatomic_store_release(u->lock, 0);
            spin(FAST_FREE_NS);
        }
    }
    return NULL;
}

static void *map_file(const char *dir, const char *name, size_t size)
{
    g_autofree char *path = g_build_filename(dir, name, NULL);
    int fd = open(path, O_RDWR);
    void *p;

    g_assert_cmpint(fd, >=, 0);
    p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    g_assert_true(p != MAP_FAILED);
    close(fd);
    return p;
}

/* A counter in shared RAM stays exact when all sides change it. */
static void test_link_locks(void)
{
    const int rounds = g_test_slow() ? 50000 : 1000;
    Linked l;
    LockUser u[2];
    FastUser fast = {};
    GThread *thread, *fast_thread;
    uint8_t *ram;
    uint32_t *control;

    if (!link_init(&l)) {
        return;
    }
    l.arm = link_start(&l, true, "");
    l.modem = link_start(&l, false, "");

    /* A lock that is held stays with its owner, and the next one is free. */
    qtest_writel(l.arm, HW_LOCK, 1);
    qtest_writel(l.modem, HW_LOCK, 2);
    g_assert_cmpuint(qtest_readl(l.modem, HW_LOCK), ==, 1);
    g_assert_cmpuint(qtest_readl(l.modem, HW_LOCK + 0x1000), ==, 0);
    qtest_writel(l.arm, HW_LOCK, 0);
    g_assert_cmpuint(qtest_readl(l.modem, HW_LOCK), ==, 0);

    qtest_writel(l.arm, LINK_COUNTER, 0);
    u[0] = (LockUser) { .qts = l.arm, .id = 1, .rounds = rounds };
    u[1] = (LockUser) { .qts = l.modem, .id = 2, .rounds = rounds };
    ram = map_file(l.dir, "ram", LINK_RAM_SIZE);
    control = map_file(l.dir, "control", LINK_CONTROL_SIZE);
    fast.lock = &control[LINK_CONTROL_LOCK + 3];
    fast.counter = (uint32_t *)(ram + LINK_COUNTER - DDR_BASE);
    fast_thread = g_thread_new("fast", fast_lock_user, &fast);
    thread = g_thread_new("modem", lock_user, &u[1]);
    lock_user(&u[0]);
    g_thread_join(thread);
    qatomic_set(&fast.stop, true);
    g_thread_join(fast_thread);
    g_test_message("lock was busy %" PRIu64 " and %" PRIu64 " times, "
                   "%u fast rounds", u[0].busy, u[1].busy, fast.rounds);
    g_assert_cmpuint(qtest_readl(l.arm, LINK_COUNTER), ==,
                     2 * rounds + fast.rounds);
    munmap(ram, LINK_RAM_SIZE);
    munmap(control, LINK_CONTROL_SIZE);
    link_quit(&l);
}

/* The modem waits for the application processor, and both reset together. */
static void test_link_reset(void)
{
    g_autofree char *kernel = create_kernel(int_guest, ARRAY_SIZE(int_guest));
    g_autofree char *args = g_strdup_printf("-accel tcg -kernel %s", kernel);
    Linked l;

    if (!link_init(&l)) {
        unlink(kernel);
        return;
    }
    l.modem = link_start(&l, false, args);
    unlink(kernel);
    g_usleep(200 * 1000);
    g_assert_cmphex(qtest_readl(l.modem, INT_READY), ==, 0);
    l.arm = link_start(&l, true, "");
    wait_for(l.modem, INT_READY, 3);

    for (int i = 0; i < 2; i++) {
        qtest_writel(l.arm, HW_LOCK, 1);
        qtest_writel(l.arm, ARM_GIC_CONFIG, ARM_GIC_EDGE);
        qtest_writel(l.arm, INT_READY, 0);
        qtest_qmp_assert_success(i ? l.modem : l.arm,
                                 "{ 'execute': 'system_reset' }");
        wait_for(l.modem, INT_READY, 3);
        wait_for(l.arm, ARM_GIC_CONFIG, 0);
        g_assert_cmpuint(qtest_readl(l.modem, HW_LOCK), ==, 0);
    }
    link_quit(&l);
}

/* What the boot ROM and the checking program of the modem answer */
#define LOADER          0x04020000
#define LOADER_MBA      (LOADER + 0x00)
#define LOADER_PBL_STATUS (LOADER + 0x04)
#define LOADER_COMMAND  (LOADER + 0x08)
#define LOADER_STATUS   (LOADER + 0x0c)
#define LOADER_METADATA (LOADER + 0x10)
#define LOADER_LENGTH   (LOADER + 0x18)
#define METADATA        (DDR_BASE + 0x01100000)

/* The application processor loads the modem, and can do that again. */
static void test_link_boot(void)
{
    const uint32_t size = sizeof(int_guest), half = size / 2;
    struct {
        Elf32_Ehdr eh;
        Elf32_Phdr ph[3];
    } elf = {
        .eh = {
            .e_ident = { ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3,
                         ELFCLASS32, ELFDATA2LSB, EV_CURRENT },
            .e_entry = cpu_to_le32(DDR_BASE),
            .e_phoff = cpu_to_le32(sizeof(Elf32_Ehdr)),
            .e_phnum = cpu_to_le16(3),
        },
        .ph = {
            /* The hashes do not count. */
            { .p_type = cpu_to_le32(PT_LOAD), .p_memsz = cpu_to_le32(0x1000),
              .p_flags = cpu_to_le32(2 << 24) },
            { .p_type = cpu_to_le32(PT_LOAD), .p_memsz = cpu_to_le32(half) },
            { .p_type = cpu_to_le32(PT_LOAD),
              .p_memsz = cpu_to_le32(size - half) },
        },
    };
    Linked l;

    if (!link_init(&l)) {
        return;
    }
    l.arm = link_start(&l, true, "");
    l.modem = link_start(&l, false, "-accel tcg");
    qtest_writel(l.arm, ARM_GIC_CONFIG, ARM_GIC_EDGE);

    /* An image without a header is not accepted. */
    qtest_writel(l.arm, LOADER_MBA, DDR_BASE + 0x01200000);
    g_assert_cmpuint(qtest_readl(l.arm, LOADER_PBL_STATUS), ==, 1);
    qtest_writel(l.arm, LOADER_METADATA, METADATA);
    qtest_writel(l.arm, LOADER_COMMAND, 1);
    g_assert_cmphex(qtest_readl(l.arm, LOADER_STATUS), ==, 0xffffffff);

    qtest_memwrite(l.arm, METADATA, &elf, sizeof(elf));
    for (int i = 0; i < ARRAY_SIZE(int_guest); i++) {
        qtest_writel(l.arm, DDR_BASE + i * 4, int_guest[i]);
    }
    for (int i = 0; i < 2; i++) {
        qtest_writel(l.arm, INT_READY, 0);
        qtest_writel(l.arm, LOADER_MBA, DDR_BASE + 0x01200000);
        g_assert_cmpuint(qtest_readl(l.arm, LOADER_STATUS), ==, 1);
        qtest_writel(l.arm, LOADER_METADATA, METADATA);
        qtest_writel(l.arm, LOADER_COMMAND, 1);
        g_assert_cmpuint(qtest_readl(l.arm, LOADER_STATUS), ==, 3);
        qtest_writel(l.arm, LOADER_LENGTH, 0);
        qtest_writel(l.arm, LOADER_COMMAND, 2);
        qtest_writel(l.arm, LOADER_LENGTH, half);
        g_usleep(50 * 1000);
        g_assert_cmpuint(qtest_readl(l.arm, LOADER_STATUS), ==, 3);
        g_assert_cmpuint(qtest_readl(l.arm, INT_READY), ==, 0);
        qtest_writel(l.arm, LOADER_LENGTH, size);
        g_assert_cmpuint(qtest_readl(l.arm, LOADER_STATUS), ==, 4);
        wait_for(l.arm, INT_READY, 3);
    }
    /* Only the modem was reset. */
    g_assert_cmphex(qtest_readl(l.arm, ARM_GIC_CONFIG), ==, ARM_GIC_EDGE);
    link_quit(&l);
}

/* Without a kernel there was no boot loader. */
static void test_no_shared_memory(void)
{
    g_assert_cmphex(readl(SMEM_INFO_REG), ==, 0);
    g_assert_cmphex(readl(SMEM_BASE + 0xc0), ==, 0);
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/mdm9607/memory", test_memory);
    qtest_add_func("/mdm9607/prng", test_prng);
    qtest_add_func("/mdm9607/unmodeled", test_unmodeled);
    qtest_add_func("/mdm9607/unmodeled-narrow", test_unmodeled_narrow);
    qtest_add_func("/mdm9607/pll", test_pll);
    qtest_add_func("/mdm9607/rcg", test_rcg);
    qtest_add_func("/mdm9607/switch", test_switch);
    qtest_add_func("/mdm9607/clk-branch", test_clk_branch);
    qtest_add_func("/mdm9607/power-switch", test_power_switch);
    qtest_add_func("/mdm9607/gnss-clock", test_gnss_clock);
    qtest_add_func("/mdm9607/coprocessor-power", test_coprocessor_power);
    qtest_add_func("/mdm9607/coprocessor-write", test_coprocessor_write);
    qtest_add_func("/mdm9607/radio-processor", test_radio_processor);
    qtest_add_func("/mdm9607/power-sequencer", test_power_sequencer);
    qtest_add_func("/mdm9607/info-registers", test_info_registers);
    qtest_add_func("/mdm9607/shared-memory", test_shared_memory);
    qtest_add_func("/mdm9607/partitions", test_partitions);
    qtest_add_func("/mdm9607/rpm-channel", test_rpm_channel);
    qtest_add_func("/mdm9607/rpm-requests", test_rpm_requests);
    qtest_add_func("/mdm9607/smd-peer", test_smd_peer);
    qtest_add_func("/mdm9607/smd-peer-other", test_smd_peer_other);
    qtest_add_func("/mdm9607/interrupt", test_interrupt);
    qtest_add_func("/mdm9607/no-shared-memory", test_no_shared_memory);
    qtest_add_func("/mdm9607/link/doorbells", test_link_doorbells);
    qtest_add_func("/mdm9607/link/locks", test_link_locks);
    qtest_add_func("/mdm9607/link/reset", test_link_reset);
    qtest_add_func("/mdm9607/link/boot", test_link_boot);
    qtest_start("-machine mdm9607-modem");
    ret = g_test_run();
    qtest_end();
    return ret;
}
