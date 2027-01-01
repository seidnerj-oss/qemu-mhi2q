/*
 * QTest for the Qualcomm crypto engine and its BAM, on the mdm9607-modem
 * machine.  The vectors come from FIPS 180-4 and NIST SP 800-38A.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest-single.h"

#define CRYPTO          0x041fa000
#define DATA_IN         0x010
#define DATA_OUT        0x020
#define STATUS          0x100
#define SEG_SIZE        0x110
#define GOPROC          0x120
#define ENCR_SEG_CFG    0x200
#define ENCR_SEG_SIZE   0x204
#define CNTR0           0x20c
#define AUTH_SEG_CFG    0x300
#define AUTH_SEG_SIZE   0x304
#define AUTH_IV0        0x310
#define AUTH_BYTECNT0   0x390
#define CONFIG          0x400
#define GOPROC_QC_KEY   0x1000
#define ENCR_KEY0       0x3000

#define SW_ERR          0x01
#define DONE            0x02
#define DIN_RDY         0x04
#define DOUT_RDY        0x08
#define STATE           0x3c00

#define AES             2
#define AES256          (2 << 3)
#define ECB             (0 << 6)
#define CBC             (1 << 6)
#define CTR             (2 << 6)
#define ENCODE          (1 << 10)
#define HW_KEY          (1 << 14)
#define SHA1            1
#define SHA256          (1 | 1 << 9)
#define LAST            (1 << 16)

#define BAM             0x041c4000
#define BAM_SRCS_MSK    (BAM + 0x3004)
#define BAM_PIPE(n)     (BAM + 0x13000 + (n) * 0x1000)
#define P_CTRL          0x000
#define P_IRQ_STTS      0x010
#define P_IRQ_EN        0x018
#define P_SW_OFSTS      0x800
#define P_EVNT_REG      0x818
#define P_DESC_FIFO     0x81c
#define P_FIFO_SIZES    0x820
#define L2VIC_PENDING2  0x04110508
#define BAM_LINE        (1u << (74 - 64))

#define RING(pipe)      (0x80000000 + (pipe) * 0x1000)
#define INPUT           0x80010000
#define OUTPUT          0x80020000

static const uint8_t plain[32] = {
    0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
    0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
    0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c,
    0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51,
};

static uint32_t reg(uint32_t offset)
{
    return readl(CRYPTO + offset);
}

static void set(uint32_t offset, uint32_t value)
{
    writel(CRYPTO + offset, value);
}

/* Byte strings fill registers from the highest byte on. */
static void set_bytes(uint32_t offset, const char *hex)
{
    for (; *hex; hex += 8, offset += 4) {
        uint32_t value;

        g_assert_cmpint(sscanf(hex, "%8" SCNx32, &value), ==, 1);
        set(offset, value);
    }
}

static void check_bytes(const uint8_t *p, const char *hex)
{
    for (; *hex; hex += 2, p++) {
        unsigned value;

        g_assert_cmpint(sscanf(hex, "%2x", &value), ==, 1);
        g_assert_cmphex(*p, ==, value);
    }
}

static void begin(uint32_t encr, uint32_t auth, uint32_t size)
{
    set(CONFIG, 1 << 9);
    set(ENCR_SEG_CFG, encr);
    set(AUTH_SEG_CFG, auth);
    g_assert_cmphex(reg(STATUS) & STATE, ==, 0);
    set(SEG_SIZE, ROUND_UP(size, 16));
    set(ENCR_SEG_SIZE, size);
    set(AUTH_SEG_SIZE, size);
    set(encr & HW_KEY ? GOPROC_QC_KEY : GOPROC, 1);
    g_assert_cmphex(reg(STATUS) & STATE, !=, 0);
}

static void write_block(const uint8_t *p)
{
    for (int i = 0; i < 16; i += 4) {
        g_assert_cmphex(reg(STATUS) & (DIN_RDY | DOUT_RDY), ==, DIN_RDY);
        set(DATA_IN + i, ldl_le_p(p + i));
    }
}

static void read_block(uint8_t *p)
{
    for (int i = 0; i < 16; i += 4) {
        g_assert_cmphex(reg(STATUS) & (DIN_RDY | DOUT_RDY), ==, DOUT_RDY);
        stl_le_p(p + i, reg(DATA_OUT + i));
    }
}

/* Encrypt the plain text to @expected, and then decrypt that. */
static void check_cipher(uint32_t setup, const char *iv, const char *expected)
{
    uint8_t out[32], back[32];

    for (int i = 0; i < 2; i++) {
        set_bytes(CNTR0, iv);
        begin(setup | (i ? 0 : ENCODE), 0, 32);
        for (int j = 0; j < 32; j += 16) {
            g_assert_cmphex(reg(STATUS) & DONE, ==, 0);
            write_block((i ? out : plain) + j);
            read_block((i ? back : out) + j);
        }
        g_assert_cmphex(reg(STATUS) & (DONE | SW_ERR), ==, DONE);
    }
    check_bytes(out, expected);
    g_assert_cmpmem(back, 32, plain, 32);
}

static void test_cipher(void)
{
    const char *iv = "000102030405060708090a0b0c0d0e0f";

    set_bytes(ENCR_KEY0, "2b7e151628aed2a6abf7158809cf4f3c");
    /* Keys cannot be read back. */
    g_assert_cmphex(reg(ENCR_KEY0), ==, 0);
    check_cipher(AES | ECB, iv, "3ad77bb40d7a3660a89ecaf32466ef97"
                                "f5d3d58503b9699de785895a96fdbaaf");
    check_cipher(AES | CBC, iv, "7649abac8119b246cee98e9b12e9197d"
                                "5086cb9b507219ee95db113a917678b2");
    /* The chaining value is ready for the next operation. */
    g_assert_cmphex(reg(CNTR0), ==, 0x5086cb9b);
    check_cipher(AES | CTR, "f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff",
                 "874d6191b620e3261bef6864990db6ce"
                 "9806f66b7970fdff8617187bb9fffdff");
    g_assert_cmphex(reg(CNTR0 + 12), ==, 0xfcfdff01);

    set_bytes(ENCR_KEY0, "603deb1015ca71be2b73aef0857d7781"
                         "1f352c073b6108d72d9810a30914dff4");
    check_cipher(AES | AES256 | ECB, iv, "f3eed1bdb5d2a03c064b5a7e3db181f8"
                                         "591ccb10d410ed26dc5ba74a31362870");
}

/* The chip's own key is zero, whatever is in the key registers. */
static void test_chip_key(void)
{
    const uint8_t zero[16] = {};
    uint8_t out[16];

    set_bytes(ENCR_KEY0, "2b7e151628aed2a6abf7158809cf4f3c");
    begin(AES | ECB | ENCODE | HW_KEY, 0, 16);
    write_block(zero);
    read_block(out);
    check_bytes(out, "66e94bd4ef8a2c3b884cfa59ca342b2e");
}

static void check_hash(const char *expected)
{
    for (int i = 0; expected[i * 8]; i++) {
        uint32_t value;

        g_assert_cmpint(sscanf(expected + i * 8, "%8" SCNx32, &value), ==, 1);
        g_assert_cmphex(reg(AUTH_IV0 + i * 4), ==, value);
    }
}

static void hash(const char *text, unsigned len, uint32_t setup)
{
    begin(0, setup, len);
    for (unsigned i = 0; i < len; i += 16) {
        uint8_t block[16] = {};

        memcpy(block, text + i, MIN(16, len - i));
        write_block(block);
    }
    g_assert_cmphex(reg(STATUS) & (DONE | SW_ERR), ==, DONE);
}

static void test_hash(void)
{
    const char *iv1 = "67452301efcdab8998badcfe10325476c3d2e1f0";
    const char *iv256 = "6a09e667bb67ae853c6ef372a54ff53a"
                        "510e527f9b05688c1f83d9ab5be0cd19";
    const char *text = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    g_autofree char *million = g_malloc(4096);

    set(AUTH_BYTECNT0, 0);
    set_bytes(AUTH_IV0, iv1);
    hash("abc", 3, SHA1 | LAST);
    check_hash("a9993e364706816aba3e25717850c26c9cd0d89d");
    g_assert_cmpuint(reg(AUTH_BYTECNT0), ==, 3);

    set(AUTH_BYTECNT0, 0);
    set_bytes(AUTH_IV0, iv256);
    hash("abc", 3, SHA256 | LAST);
    check_hash("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    set(AUTH_BYTECNT0, 0);
    set_bytes(AUTH_IV0, iv256);
    hash(text, strlen(text), SHA256 | LAST);
    check_hash("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    /* A million times "a", in many operations */
    memset(million, 'a', 4096);
    set(AUTH_BYTECNT0, 0);
    set_bytes(AUTH_IV0, iv256);
    for (unsigned left = 1000000; left; left -= MIN(left, 4096)) {
        hash(million, MIN(left, 4096), SHA256 | (left <= 4096 ? LAST : 0));
    }
    check_hash("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

static void test_unknown(void)
{
    begin(5, 0, 16);
    g_assert_cmphex(reg(STATUS) & (DONE | SW_ERR), ==, DONE | SW_ERR);
    begin(AES | 4 << 6, 2, 16);
    g_assert_cmphex(reg(STATUS) & (DONE | SW_ERR), ==, DONE | SW_ERR);
    /* It takes no data either. */
    write_block(plain);
    g_assert_cmphex(reg(STATUS) & DOUT_RDY, ==, 0);
}

static void queue(unsigned pipe, uint32_t addr, uint16_t size, uint16_t flags)
{
    uint32_t pos = readl(BAM_PIPE(pipe) + P_EVNT_REG);

    writel(RING(pipe) + pos, addr);
    writel(RING(pipe) + pos + 4, size | (uint32_t)flags << 16);
    writel(BAM_PIPE(pipe) + P_EVNT_REG, pos + 8);
}

/* The data that follows the cipher's segment passes through unchanged. */
static void test_bam(void)
{
    uint8_t out[48];

    writel(BAM, 2);
    for (unsigned n = 0; n < 2; n++) {
        writel(BAM_PIPE(n) + P_DESC_FIFO, RING(n));
        writel(BAM_PIPE(n) + P_FIFO_SIZES, 0x100);
        writel(BAM_PIPE(n) + P_CTRL, n ? 0x2a : 0x22);
    }
    writel(BAM_PIPE(1) + P_IRQ_EN, 0x20);
    writel(BAM_SRCS_MSK, 2);
    memwrite(INPUT, plain, 32);
    memwrite(INPUT + 32, plain, 16);

    set_bytes(ENCR_KEY0, "2b7e151628aed2a6abf7158809cf4f3c");
    set(CONFIG, 1 << 9);
    set(ENCR_SEG_CFG, AES | ECB | ENCODE);
    set(AUTH_SEG_CFG, 0);
    set(SEG_SIZE, 48);
    set(ENCR_SEG_SIZE, 32);
    queue(1, OUTPUT, 20, 0);
    queue(0, INPUT, 40, 0);
    g_assert_cmpuint(readl(BAM_PIPE(0) + P_SW_OFSTS), ==, 0);
    set(GOPROC, 1);
    g_assert_cmphex(readl(L2VIC_PENDING2) & BAM_LINE, ==, 0);
    queue(1, OUTPUT + 20, 100, 0);
    queue(0, INPUT + 40, 8, 1 << 14);
    g_assert_cmphex(reg(STATUS) & DONE, ==, DONE);

    /* The end of the output closes a descriptor with room left. */
    g_assert_cmphex(readl(BAM_PIPE(1) + P_IRQ_STTS) & 0x20, ==, 0x20);
    g_assert_cmphex(readl(L2VIC_PENDING2) & BAM_LINE, ==, BAM_LINE);
    g_assert_cmpuint(readl(BAM_PIPE(1) + P_SW_OFSTS), ==, 16);
    g_assert_cmpuint(readw(RING(1) + 12), ==, 28);
    memread(OUTPUT, out, sizeof(out));
    check_bytes(out, "3ad77bb40d7a3660a89ecaf32466ef97"
                     "f5d3d58503b9699de785895a96fdbaaf");
    g_assert_cmpmem(out + 32, 16, plain, 16);
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/qcom-crypto/cipher", test_cipher);
    qtest_add_func("/qcom-crypto/chip-key", test_chip_key);
    qtest_add_func("/qcom-crypto/hash", test_hash);
    qtest_add_func("/qcom-crypto/unknown", test_unknown);
    qtest_add_func("/qcom-crypto/bam", test_bam);
    qtest_start("-machine mdm9607-modem");
    ret = g_test_run();
    qtest_end();
    return ret;
}
