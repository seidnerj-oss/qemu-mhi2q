/*
 * QTest testcases for the mhi2-au491 machine (Audi virtual cockpit, Tegra 3)
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include <sys/un.h>
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"

#define DRAM_BASE       0x80000000u
#define ATAG_BASE       (DRAM_BASE + 0x100)
#define ATAG_CORE       0x54410001u
#define ATAG_CMDLINE    0x54410009u
#define STAGE1_LOAD     0x80a00800u

#define CAR_BASE        0x60006000u
#define CAR_CCLKG_BURST 0x368
#define CAR_PLLX_BASE   0x0e0

#define PMC_BASE        0x7000e400u
#define PMC_CNTRL       0x000
#define PMC_MAIN_RST    (1u << 4)

#define HOST1X_BASE         0x50000000u
#define HOST1X_DMAPUT       0x18
#define HOST1X_DMAGET       0x1c
#define HOST1X_DMACTRL      0x24
#define HOST1X_DMAINITGET   (1u << 2)
#define HOST1X_SYNCPT(id)   (0x3400 + (id) * 4)
#define HOST1X_CMDBUF       0x81000000u

#define MC_BASE             0x7000f000u
#define MC_SMMU_CONFIG      0x010
#define MC_PTB_ASID         0x01c
#define MC_PTB_DATA         0x020
#define MC_DC_ASID          0x240
#define DC_BASE             0x54200000u

/*
 * The smallest image the machine accepts as a decoded stage1: a QNX startup
 * header (signature at +8) whose image_paddr names where the header sits.
 */
static char *make_stage1(void)
{
    uint32_t image[64] = { 0 };
    g_autoptr(GError) err = NULL;
    char *path;
    int fd;

    image[2] = cpu_to_le32(0x00ff7eeb);
    image[2 + 5] = cpu_to_le32(STAGE1_LOAD + 8);
    fd = g_file_open_tmp("au491-stage1-XXXXXX.bin", &path, &err);
    g_assert_no_error(err);
    g_assert_cmpint(write(fd, image, sizeof(image)), ==, sizeof(image));
    close(fd);
    return path;
}

static QTestState *start(char **stage1)
{
    *stage1 = make_stage1();
    return qtest_initf("-machine mhi2-au491 -m 1G -bios %s", *stage1);
}

static void stop(QTestState *qts, char *stage1)
{
    qtest_quit(qts);
    unlink(stage1);
    g_free(stage1);
}

static void test_stage1_loaded(void)
{
    char *stage1;
    QTestState *qts = start(&stage1);

    g_assert_cmphex(qtest_readl(qts, STAGE1_LOAD + 8), ==, 0x00ff7eeb);
    g_assert_cmphex(qtest_readl(qts, STAGE1_LOAD + 0x1c), ==,
                    STAGE1_LOAD + 8);
    stop(qts, stage1);
}

/*
 * A boot image with a boot file system: startup header at +8, imagefs with a
 * root directory entry and the boot script, room for more directory entries,
 * then the script's data.
 */
#define IFS_AT          0x108
#define IFS_DIR         0x5c
#define IFS_SCRIPT_ENT  (IFS_DIR + 28)
#define IFS_SCRIPT_DATA 0x400
#define IFS_BYTES       0x410

static char *make_boot_image(void)
{
    g_autofree uint8_t *image = g_malloc0(IFS_AT + IFS_BYTES);
    uint8_t *ifs = image + IFS_AT;
    uint8_t *script = ifs + IFS_SCRIPT_ENT;
    g_autoptr(GError) err = NULL;
    char *path;
    int fd;

    stl_le_p(image + 8, 0x00ff7eeb);
    stl_le_p(image + 8 + 0x14, STAGE1_LOAD + 8);    /* image_paddr */
    stl_le_p(image + 8 + 0x20, IFS_AT - 8);         /* startup_size */
    memcpy(ifs, "imagefs", 7);
    stl_le_p(ifs + 0x08, IFS_BYTES);
    stl_le_p(ifs + 0x0c, IFS_SCRIPT_ENT + 52);      /* hdr_dir_size */
    stl_le_p(ifs + 0x10, IFS_DIR);
    stl_le_p(ifs + 0x24, 2);                        /* script_ino */
    stw_le_p(ifs + IFS_DIR, 28);
    stl_le_p(ifs + IFS_DIR + 4, 1);
    stl_le_p(ifs + IFS_DIR + 8, 0040755);
    stw_le_p(script, 48);
    stl_le_p(script + 4, 2);
    stl_le_p(script + 8, 0100644);
    stl_le_p(script + 0x18, IFS_SCRIPT_DATA);
    stl_le_p(script + 0x1c, 8);
    strcpy((char *)script + 0x20, "boot/script");
    memcpy(ifs + IFS_SCRIPT_DATA, "\x08\x00\x03\x00hi\0", 8);
    fd = g_file_open_tmp("au491-boot-XXXXXX.bin", &path, &err);
    g_assert_no_error(err);
    g_assert_cmpint(write(fd, image, IFS_AT + IFS_BYTES), ==,
                    IFS_AT + IFS_BYTES);
    close(fd);
    return path;
}

/*
 * guest-files: DIR/lib/ab.so shows up as /emu/lib/ab.so, page aligned in guest
 * memory, and the boot script starts by linking /lib/ab.so to it.
 */
static void test_guest_files(void)
{
    static const char content[] = "guest library";
    static const uint8_t link[] =
        "\x20\x00\x04\x00" "/emu/lib/ab.so\0" "/lib/ab.so\0\0\0";
    const uint32_t ifs = STAGE1_LOAD + IFS_AT;
    const uint32_t ent = ifs + IFS_SCRIPT_ENT + 48;
    g_autofree char *image = make_boot_image();
    g_autofree char *dir = g_dir_make_tmp("au491-files-XXXXXX", NULL);
    g_autofree char *lib = g_build_filename(dir, "lib", NULL);
    g_autofree char *file = g_build_filename(lib, "ab.so", NULL);
    g_autofree uint32_t *words = NULL;
    uint8_t buf[64];
    uint32_t size, at, sum = 0;
    QTestState *qts;

    g_assert_cmpint(g_mkdir(lib, 0755), ==, 0);
    g_assert_true(g_file_set_contents(file, content, sizeof(content), NULL));
    qts = qtest_initf("-machine mhi2-au491,guest-files=%s -m 1G -bios %s",
                      dir, image);

    /* The new directory entry follows the last one. */
    qtest_memread(qts, ent, buf, 48);
    g_assert_cmpuint(lduw_le_p(buf), ==, 48);
    g_assert_cmpuint(ldl_le_p(buf + 4), ==, 3);
    g_assert_cmpuint(ldl_le_p(buf + 8) & 0170000, ==, 0100000);
    g_assert_cmpstr((char *)buf + 0x20, ==, "emu/lib/ab.so");
    g_assert_cmpuint(ldl_le_p(buf + 0x1c), ==, sizeof(content));
    at = ifs + ldl_le_p(buf + 0x18);
    g_assert_cmphex(at & 0xfff, ==, 0);
    qtest_memread(qts, at, buf, sizeof(content));
    g_assert_cmpmem(buf, sizeof(content), content, sizeof(content));

    /* The script gained the link and kept its own command. */
    at = ifs + qtest_readl(qts, ifs + IFS_SCRIPT_ENT + 0x18);
    g_assert_cmpuint(qtest_readl(qts, ifs + IFS_SCRIPT_ENT + 0x1c), ==, 40);
    qtest_memread(qts, at, buf, 40);
    g_assert_cmpmem(buf, 32, link, 32);
    g_assert_cmpmem(buf + 32, 8, "\x08\x00\x03\x00hi\0", 8);

    /* Sizes agree and the image still sums to zero. */
    size = qtest_readl(qts, ifs + 0x08);
    g_assert_cmphex(qtest_readl(qts, STAGE1_LOAD + 8 + 0x2c), ==, size);
    g_assert_cmphex(qtest_readl(qts, STAGE1_LOAD + 8 + 0x24), ==,
                    size + IFS_AT - 8);
    words = g_malloc(size);
    qtest_memread(qts, ifs, words, size);
    for (uint32_t i = 0; i < size / 4; i++) {
        sum += le32_to_cpu(words[i]);
    }
    g_assert_cmphex(sum, ==, 0);

    qtest_quit(qts);
    unlink(file);
    rmdir(lib);
    rmdir(dir);
    unlink(image);
}

/*
 * startup reads RAM from "mem=" and the board ID from field 1 of "nvsku="
 * and takes a value only when a space follows it.
 */
static void test_atag_cmdline(void)
{
    char *stage1;
    QTestState *qts = start(&stage1);
    uint32_t size;
    char cmdline[128] = { 0 };

    g_assert_cmphex(qtest_readl(qts, ATAG_BASE + 4), ==, ATAG_CORE);
    g_assert_cmpuint(qtest_readl(qts, ATAG_BASE), ==, 2);
    size = qtest_readl(qts, ATAG_BASE + 8);
    g_assert_cmphex(qtest_readl(qts, ATAG_BASE + 12), ==, ATAG_CMDLINE);
    g_assert_cmpuint(size, >, 2);
    g_assert_cmpuint((size - 2) * 4, <, sizeof(cmdline));
    qtest_memread(qts, ATAG_BASE + 16, cmdline, (size - 2) * 4);
    g_assert_cmpstr(cmdline, ==,
                    "mem=1024M@0x80000000 nvsku=0-61852-5-1000 ");
    /* ATAG_NONE terminates the list */
    g_assert_cmpuint(qtest_readl(qts, ATAG_BASE + 8 + size * 4), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, ATAG_BASE + 12 + size * 4), ==, 0);
    stop(qts, stage1);
}

/* QuickBoot's clock handoff: CPU G cluster on PLLX, PLLX enabled. */
static void test_car_handoff(void)
{
    char *stage1;
    QTestState *qts = start(&stage1);

    g_assert_cmphex(qtest_readl(qts, CAR_BASE + CAR_CCLKG_BURST), ==,
                    0x20008888);
    g_assert_cmphex(qtest_readl(qts, CAR_BASE + CAR_PLLX_BASE), ==,
                    0x48025806);
    stop(qts, stage1);
}

/* procnto's reboot callout writes PMC_CNTRL.MAIN_RST. */
static void test_pmc_main_reset(void)
{
    char *stage1;
    QTestState *qts = start(&stage1);
    QDict *ev;

    qtest_writel(qts, PMC_BASE + PMC_CNTRL, PMC_MAIN_RST);
    ev = qtest_qmp_eventwait_ref(qts, "RESET");
    g_assert_true(qdict_get_bool(qdict_get_qdict(ev, "data"), "guest"));
    qobject_unref(ev);
    g_assert_cmphex(qtest_readl(qts, PMC_BASE + PMC_CNTRL) & PMC_MAIN_RST,
                    ==, 0);
    stop(qts, stage1);
}

/* Run cmds on channel 0 from HOST1X_CMDBUF, with GET reset to the start. */
static void host1x_submit(QTestState *qts, const uint32_t *cmds, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        qtest_writel(qts, HOST1X_CMDBUF + i * 4, cmds[i]);
    }
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMAPUT, HOST1X_CMDBUF);
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMACTRL, HOST1X_DMAINITGET);
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMACTRL, 0);
    qtest_writel(qts, HOST1X_BASE + HOST1X_DMAPUT, HOST1X_CMDBUF + n * 4);
}

/*
 * Run cmds on channel ch from buffer buf with one memwrite and one DMAPUT.
 * The commands are little-endian words, as the CPU stores them.
 */
static void host1x_submit_at(QTestState *qts, unsigned ch, uint32_t buf,
                             const uint32_t *cmds, unsigned n)
{
    uint32_t base = HOST1X_BASE + ch * 0x4000;
    g_autofree uint32_t *le = g_new(uint32_t, n);

    for (unsigned i = 0; i < n; i++) {
        le[i] = cpu_to_le32(cmds[i]);
    }
    qtest_memwrite(qts, buf, le, n * 4);
    qtest_writel(qts, base + HOST1X_DMAPUT, buf);
    qtest_writel(qts, base + HOST1X_DMACTRL, HOST1X_DMAINITGET);
    qtest_writel(qts, base + HOST1X_DMACTRL, 0);
    qtest_writel(qts, base + HOST1X_DMAPUT, buf + n * 4);
}

/* More INCR_SYNCPT 6 words than one run's 4096-word budget covers. */
#define BUDGET_INCRS        2100

static uint32_t *budget_incrs(uint32_t *p)
{
    for (unsigned i = 0; i < BUDGET_INCRS; i++) {
        *p++ = 0x10000001;                  /* INCR_SYNCPT 6 */
        *p++ = 0x00000006;
    }
    return p;
}

/*
 * The Wi-Fi model is unmigratable, so these machines leave it out. Poll
 * query-migrate until it settles and return the final status.
 */
#define AU491_MIGRATABLE "-machine mhi2-au491,wifi=off -m 1G -bios %s"

static char *migration_wait(QTestState *qts)
{
    for (int i = 0; i < 3000; i++) {
        QDict *rsp = qtest_qmp(qts, "{'execute': 'query-migrate'}");
        QDict *ret = qdict_get_qdict(rsp, "return");
        const char *st = qdict_get_try_str(ret, "status");

        if (st && (!strcmp(st, "completed") || !strcmp(st, "failed"))) {
            char *status = g_strdup(st);

            g_test_message("migration %s: %s", st,
                           qdict_get_try_str(ret, "error-desc") ?: "-");
            qobject_unref(rsp);
            return status;
        }
        qobject_unref(rsp);
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

/*
 * Migrate a machine whose channel 0 is stopped at a WAIT_SYNCPT to a file,
 * and return the stream with the offset of the host1x section's first field.
 */
#define HOST1X_IDSTR        "tegra30-host1x"
#define HOST1X_F_STOP_DEPTH (0x24000 + 4 + 3 * 0x80 * 4 + 8 * 4)
#define HOST1X_F_OP_COUNT   (HOST1X_F_STOP_DEPTH + 8 * 4 + 2 * 8 * 4 * 4)
#define HOST1X_F_OP_CODE    (HOST1X_F_OP_COUNT + 8 * 4)
#define HOST1X_F_END        (HOST1X_F_OP_CODE + 4 * 8 * 4 + 4)

static char *host1x_save(gsize *len, gsize *fields)
{
    static const uint32_t cmds[] = {
        0x00000040,                         /* SETCLASS host1x */
        0x10080001, 0x02000001,             /* WAIT_SYNCPT 2 >= 1 */
    };
    g_autoptr(GError) err = NULL;
    g_autofree char *uri = NULL;
    char *stage1 = make_stage1(), *path, *buf, *status;
    QTestState *qts = qtest_initf(AU491_MIGRATABLE, stage1);
    int fd = g_file_open_tmp("au491-host1x-XXXXXX.mig", &path, &err);
    gsize hit = 0;

    g_assert_no_error(err);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    host1x_submit(qts, cmds, ARRAY_SIZE(cmds));
    qtest_qmp_assert_success(qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    status = migration_wait(qts);
    g_assert_cmpstr(status, ==, "completed");
    g_free(status);
    stop(qts, stage1);

    g_assert_true(g_file_get_contents(path, &buf, len, &err));
    g_assert_no_error(err);
    unlink(path);
    g_free(path);

    /* SECTION_FULL: id, idstr length + idstr, instance id, version id. */
    for (gsize i = 0; i + sizeof(HOST1X_IDSTR) < *len; i++) {
        if ((uint8_t)buf[i] == strlen(HOST1X_IDSTR) &&
            !memcmp(buf + i + 1, HOST1X_IDSTR, strlen(HOST1X_IDSTR))) {
            g_assert_cmpuint(hit, ==, 0);
            hit = i + 1 + strlen(HOST1X_IDSTR);
        }
    }
    g_assert_cmpuint(hit, !=, 0);
    g_assert_cmpuint(ldl_be_p(buf + hit + 4), ==, 2);
    *fields = hit + 8;
    g_assert_cmpuint(*fields + HOST1X_F_END + 5, <=, *len);
    /* The layout above is right if the section footer follows the fields. */
    g_assert_cmphex((uint8_t)buf[*fields + HOST1X_F_END], ==, 0x7e);
    g_assert_cmphex(ldl_be_p(buf + *fields + HOST1X_F_END + 1), ==,
                    ldl_be_p(buf + hit - strlen(HOST1X_IDSTR) - 5));
    /* The saved channel is stopped mid-command at gather depth 0. */
    g_assert_cmpuint(ldl_be_p(buf + *fields + HOST1X_F_STOP_DEPTH), ==, 0);
    return buf;
}

/* Load the stream into a fresh machine; return whether migration completed. */
static bool host1x_load(const char *buf, gsize len)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *uri = NULL;
    char *stage1 = make_stage1(), *path, *status;
    int fd = g_file_open_tmp("au491-host1x-XXXXXX.mig", &path, &err);
    QTestState *qts;
    bool ok;

    g_assert_no_error(err);
    g_assert_cmpint(write(fd, buf, len), ==, len);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    qts = qtest_initf(AU491_MIGRATABLE " -incoming defer", stage1);
    qtest_qmp_assert_success(qts, "{'execute': 'migrate-incoming',"
                             " 'arguments': {'uri': %s,"
                             " 'exit-on-error': false}}", uri);
    status = migration_wait(qts);
    ok = !strcmp(status, "completed");
    g_free(status);
    stop(qts, stage1);
    unlink(path);
    g_free(path);
    return ok;
}

/*
 * Resume state from a migration stream indexes the gather stack and picks
 * the opcode handler, so post_load must reject out-of-range values. The
 * unmodified stream and in-range edits must still load.
 */
static void test_host1x_migrate_bounds(void)
{
    gsize len, f;
    char *buf = host1x_save(&len, &f);

    g_assert_true(host1x_load(buf, len));

    stl_be_p(buf + f + HOST1X_F_STOP_DEPTH, 4);         /* depth limit */
    g_assert_true(host1x_load(buf, len));
    stl_be_p(buf + f + HOST1X_F_STOP_DEPTH, 5);
    g_assert_false(host1x_load(buf, len));
    stl_be_p(buf + f + HOST1X_F_STOP_DEPTH, 0);

    stl_be_p(buf + f + HOST1X_F_OP_COUNT, 1);           /* opcode pending */
    stl_be_p(buf + f + HOST1X_F_OP_CODE, 3);            /* MASK */
    g_assert_true(host1x_load(buf, len));
    stl_be_p(buf + f + HOST1X_F_OP_CODE, 4);
    g_assert_false(host1x_load(buf, len));

    stl_be_p(buf + f + HOST1X_F_OP_COUNT, 0x10000);     /* above 16 bits */
    stl_be_p(buf + f + HOST1X_F_OP_CODE, 0);
    g_assert_false(host1x_load(buf, len));
    g_free(buf);
}

/*
 * Migrate while a channel waits for its budget rerun: the destination
 * finishes the stream without another DMAPUT.
 */
static void test_host1x_budget_migrate(void)
{
    g_autofree uint32_t *cmds = g_new(uint32_t, 1 + 2 * BUDGET_INCRS + 2);
    g_autoptr(GError) err = NULL;
    g_autofree char *uri = NULL;
    uint32_t *p = cmds;
    char *stage1 = make_stage1(), *path, *status;
    int fd = g_file_open_tmp("au491-budget-XXXXXX.mig", &path, &err);
    QTestState *qts;

    g_assert_no_error(err);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    *p++ = 0x00000040;                      /* SETCLASS host1x */
    p = budget_incrs(p);
    *p++ = 0x10000001;                      /* INCR_SYNCPT 5 */
    *p++ = 0x00000005;

    qts = qtest_initf(AU491_MIGRATABLE, stage1);
    host1x_submit_at(qts, 0, HOST1X_CMDBUF, cmds, p - cmds);
    g_assert_cmpuint(qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(5)), ==, 0);
    qtest_qmp_assert_success(qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    status = migration_wait(qts);
    g_assert_cmpstr(status, ==, "completed");
    g_free(status);
    qtest_quit(qts);

    qts = qtest_initf(AU491_MIGRATABLE " -incoming defer", stage1);
    qtest_qmp_assert_success(qts, "{'execute': 'migrate-incoming',"
                             " 'arguments': {'uri': %s}}", uri);
    status = migration_wait(qts);
    g_assert_cmpstr(status, ==, "completed");
    g_free(status);
    qtest_clock_step(qts, 1000000);
    g_assert_cmpuint(qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(6)), ==,
                     BUDGET_INCRS);
    g_assert_cmpuint(qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(5)), ==, 1);
    stop(qts, stage1);
    unlink(path);
    g_free(path);
}

/*
 * SDMMC4 raises its interrupt 10 us of virtual time after the status bit is
 * set. Migrate while that rising edge is still pending: the destination
 * must raise it once when the delay expires, not on load and not again
 * after the guest acknowledges it.
 */
#define SDMMC4_BASE         0x78000600u
#define SDMMC4_GIC_SPI      31
#define SDHC_ARGUMENT       0x08
#define SDHC_CMDREG         0x0e
#define SDHC_CLKCON         0x2c
#define SDHC_NORINTSTS      0x30
#define SDHC_NORINTSTSEN    0x34
#define SDHC_NORINTSIGEN    0x38
#define SDHC_NIS_CMDCMP     0x0001
#define SDHC_SWRST          0x2f
#define SDHC_IRQ_DELAY_NS   10000

static bool sdmmc4_irq(QTestState *qts)
{
    return qtest_get_irq(qts, SDMMC4_GIC_SPI);
}

/* Signal CMDCMP on the interrupt line and send CMD0 (no response). */
static void sdmmc4_cmd0(QTestState *qts)
{
    qtest_writew(qts, SDMMC4_BASE + SDHC_NORINTSTSEN, SDHC_NIS_CMDCMP);
    qtest_writew(qts, SDMMC4_BASE + SDHC_NORINTSIGEN, SDHC_NIS_CMDCMP);
    qtest_writew(qts, SDMMC4_BASE + SDHC_CLKCON, 0x0005);
    qtest_writel(qts, SDMMC4_BASE + SDHC_ARGUMENT, 0);
    qtest_writew(qts, SDMMC4_BASE + SDHC_CMDREG, 0x0000);
    g_assert_cmphex(qtest_readw(qts, SDMMC4_BASE + SDHC_NORINTSTS) &
                    SDHC_NIS_CMDCMP, ==, SDHC_NIS_CMDCMP);
}

static QTestState *sdmmc4_start(char **stage1)
{
    QTestState *qts = start(stage1);

    qtest_irq_intercept_in(qts, "/machine/soc/a9mpcore");
    return qts;
}

/*
 * Acknowledging the status before the delay expires cancels the raise: the
 * line never goes high, and a new completion right after gets a full delay
 * of its own instead of inheriting the cancelled deadline.
 */
static void test_sdmmc_irq_delay_ack(void)
{
    char *stage1;
    QTestState *qts = sdmmc4_start(&stage1);

    sdmmc4_cmd0(qts);
    qtest_clock_step(qts, SDHC_IRQ_DELAY_NS - 1);
    g_assert_false(sdmmc4_irq(qts));
    qtest_clock_step(qts, 1);
    g_assert_true(sdmmc4_irq(qts));
    qtest_writew(qts, SDMMC4_BASE + SDHC_NORINTSTS, SDHC_NIS_CMDCMP);
    g_assert_false(sdmmc4_irq(qts));        /* deassert is immediate */

    sdmmc4_cmd0(qts);
    qtest_clock_step(qts, SDHC_IRQ_DELAY_NS / 2);
    qtest_writew(qts, SDMMC4_BASE + SDHC_NORINTSTS, SDHC_NIS_CMDCMP);
    qtest_clock_step(qts, 1000000);
    g_assert_false(sdmmc4_irq(qts));

    sdmmc4_cmd0(qts);
    qtest_clock_step(qts, SDHC_IRQ_DELAY_NS / 2);
    qtest_writew(qts, SDMMC4_BASE + SDHC_NORINTSTS, SDHC_NIS_CMDCMP);
    qtest_clock_step(qts, 1000);
    sdmmc4_cmd0(qts);
    qtest_clock_step(qts, SDHC_IRQ_DELAY_NS - 1);
    g_assert_false(sdmmc4_irq(qts));
    qtest_clock_step(qts, 1);
    g_assert_true(sdmmc4_irq(qts));
    stop(qts, stage1);
}

/*
 * A software reset with the raise pending leaves the line low, and the next
 * completion waits a full delay rather than firing at the old deadline.
 */
static void test_sdmmc_irq_delay_reset(void)
{
    char *stage1;
    QTestState *qts = sdmmc4_start(&stage1);

    sdmmc4_cmd0(qts);
    qtest_clock_step(qts, SDHC_IRQ_DELAY_NS / 2);
    qtest_writeb(qts, SDMMC4_BASE + SDHC_SWRST, 0x01);     /* RESET_ALL */
    g_assert_false(sdmmc4_irq(qts));
    g_assert_cmphex(qtest_readw(qts, SDMMC4_BASE + SDHC_NORINTSTS), ==, 0);
    qtest_clock_step(qts, 1000000);
    g_assert_false(sdmmc4_irq(qts));

    sdmmc4_cmd0(qts);
    qtest_clock_step(qts, SDHC_IRQ_DELAY_NS / 2);
    qtest_writeb(qts, SDMMC4_BASE + SDHC_SWRST, 0x01);
    sdmmc4_cmd0(qts);
    qtest_clock_step(qts, SDHC_IRQ_DELAY_NS - 1);
    g_assert_false(sdmmc4_irq(qts));
    qtest_clock_step(qts, 1);
    g_assert_true(sdmmc4_irq(qts));
    stop(qts, stage1);
}

/*
 * The machine option overrides the latency: 0 raises the line inside the
 * write that completes the command (the old behaviour, kept reachable for
 * A/B boots), any other value delays it by that many ns.
 */
static void test_sdmmc_irq_delay_option(void)
{
    char *stage1 = make_stage1();
    QTestState *qts;

    qts = qtest_initf("-machine mhi2-au491,sdmmc-irq-delay-ns=0 -m 1G "
                      "-bios %s", stage1);
    qtest_irq_intercept_in(qts, "/machine/soc/a9mpcore");
    sdmmc4_cmd0(qts);
    g_assert_true(sdmmc4_irq(qts));
    qtest_quit(qts);

    qts = qtest_initf("-machine mhi2-au491,sdmmc-irq-delay-ns=2000 -m 1G "
                      "-bios %s", stage1);
    qtest_irq_intercept_in(qts, "/machine/soc/a9mpcore");
    sdmmc4_cmd0(qts);
    qtest_clock_step(qts, 1999);
    g_assert_false(sdmmc4_irq(qts));
    qtest_clock_step(qts, 1);
    g_assert_true(sdmmc4_irq(qts));
    stop(qts, stage1);
}

/*
 * The SNOR DMA-done interrupt must not rise inside the CONFIG write that
 * starts the transfer: libnvnordma waits for it on a separate thread, and
 * a same-instruction completion races that thread's setup.
 */
#define SNOR_BASE           0x70009000u
#define SNOR_GIC_SPI        96
#define SNOR_CONFIG         0x00
#define SNOR_NOR_ADDR       0x08
#define SNOR_AHB_ADDR       0x0c
#define SNOR_DMA_CFG        0x20
#define SNOR_DMA_IE         (1u << 28)
#define SNOR_DMA_IS         (1u << 27)

static void snor_kick(QTestState *qts)
{
    qtest_writel(qts, SNOR_BASE + SNOR_NOR_ADDR, 0x48000000);
    qtest_writel(qts, SNOR_BASE + SNOR_AHB_ADDR, 0x80100000);
    qtest_writel(qts, SNOR_BASE + SNOR_DMA_CFG, SNOR_DMA_IE);
    qtest_writel(qts, SNOR_BASE + SNOR_CONFIG, 1u << 31);
    g_assert_cmphex(qtest_readl(qts, SNOR_BASE + SNOR_DMA_CFG) & SNOR_DMA_IS,
                    ==, SNOR_DMA_IS);
}

static void test_snor_irq_delay(void)
{
    char *stage1 = make_stage1();
    QTestState *qts;

    qts = qtest_initf("-machine mhi2-au491 -m 1G -bios %s", stage1);
    qtest_irq_intercept_in(qts, "/machine/soc/a9mpcore");
    snor_kick(qts);
    g_assert_false(qtest_get_irq(qts, SNOR_GIC_SPI));
    qtest_clock_step(qts, SDHC_IRQ_DELAY_NS - 1);
    g_assert_false(qtest_get_irq(qts, SNOR_GIC_SPI));
    qtest_clock_step(qts, 1);
    g_assert_true(qtest_get_irq(qts, SNOR_GIC_SPI));
    qtest_writel(qts, SNOR_BASE + SNOR_DMA_CFG, SNOR_DMA_IS);   /* W1C ack */
    g_assert_false(qtest_get_irq(qts, SNOR_GIC_SPI));

    /* An ack before the delay expires cancels the raise. */
    snor_kick(qts);
    qtest_clock_step(qts, SDHC_IRQ_DELAY_NS / 2);
    qtest_writel(qts, SNOR_BASE + SNOR_DMA_CFG, SNOR_DMA_IS);
    qtest_clock_step(qts, 1000000);
    g_assert_false(qtest_get_irq(qts, SNOR_GIC_SPI));
    qtest_quit(qts);

    qts = qtest_initf("-machine mhi2-au491,snor-irq-delay-ns=0 -m 1G "
                      "-bios %s", stage1);
    qtest_irq_intercept_in(qts, "/machine/soc/a9mpcore");
    snor_kick(qts);
    g_assert_true(qtest_get_irq(qts, SNOR_GIC_SPI));
    stop(qts, stage1);
}

static void test_sdmmc_irq_delay_migrate(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *uri = NULL;
    char *stage1 = make_stage1(), *path, *status;
    int fd = g_file_open_tmp("au491-sdmmc-XXXXXX.mig", &path, &err);
    QTestState *qts;

    g_assert_no_error(err);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    qts = qtest_initf(AU491_MIGRATABLE, stage1);
    qtest_irq_intercept_in(qts, "/machine/soc/a9mpcore");
    qtest_writew(qts, SDMMC4_BASE + SDHC_NORINTSTSEN, SDHC_NIS_CMDCMP);
    qtest_writew(qts, SDMMC4_BASE + SDHC_NORINTSIGEN, SDHC_NIS_CMDCMP);
    qtest_writew(qts, SDMMC4_BASE + SDHC_CLKCON, 0x0005);
    qtest_writel(qts, SDMMC4_BASE + SDHC_ARGUMENT, 0);
    qtest_writew(qts, SDMMC4_BASE + SDHC_CMDREG, 0x0000);    /* CMD0 */
    g_assert_cmphex(qtest_readw(qts, SDMMC4_BASE + SDHC_NORINTSTS) &
                    SDHC_NIS_CMDCMP, ==, SDHC_NIS_CMDCMP);
    qtest_clock_step(qts, 5000);
    g_assert_false(qtest_get_irq(qts, SDMMC4_GIC_SPI));
    qtest_qmp_assert_success(qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    status = migration_wait(qts);
    g_assert_cmpstr(status, ==, "completed");
    g_free(status);
    g_assert_false(qtest_get_irq(qts, SDMMC4_GIC_SPI));
    qtest_quit(qts);

    qts = qtest_initf(AU491_MIGRATABLE " -incoming defer", stage1);
    qtest_irq_intercept_in(qts, "/machine/soc/a9mpcore");
    qtest_qmp_assert_success(qts, "{'execute': 'migrate-incoming',"
                             " 'arguments': {'uri': %s}}", uri);
    status = migration_wait(qts);
    g_assert_cmpstr(status, ==, "completed");
    g_free(status);
    g_assert_false(qtest_get_irq(qts, SDMMC4_GIC_SPI));
    g_assert_cmphex(qtest_readw(qts, SDMMC4_BASE + SDHC_NORINTSTS) &
                    SDHC_NIS_CMDCMP, ==, SDHC_NIS_CMDCMP);
    qtest_clock_step(qts, 20000);
    g_assert_true(qtest_get_irq(qts, SDMMC4_GIC_SPI));

    /* Acknowledge: the line drops and the stale delay does not refire. */
    qtest_writew(qts, SDMMC4_BASE + SDHC_NORINTSTS, SDHC_NIS_CMDCMP);
    g_assert_false(qtest_get_irq(qts, SDMMC4_GIC_SPI));
    qtest_clock_step(qts, 1000000);
    g_assert_false(qtest_get_irq(qts, SDMMC4_GIC_SPI));
    g_assert_cmphex(qtest_readw(qts, SDMMC4_BASE + SDHC_NORINTSTS) &
                    SDHC_NIS_CMDCMP, ==, 0);
    stop(qts, stage1);
    unlink(path);
    g_free(path);
}

/*
 * Window A scans out through the SMMU when the MC enables translation for
 * the DC ASID group: the window address is an IOVA, not a physical address.
 */
static void test_dc_smmu_scanout(void)
{
    const uint32_t pd = 0x81100000, pt = 0x81101000, page = 0x81200000;
    const uint32_t iova = 0x10000000;
    char *stage1, *ppm = NULL;
    QTestState *qts = start(&stage1);
    g_autofree char *path = NULL;
    gsize len;
    int fd;

    qtest_writel(qts, page, 0xffff0000);         /* B8G8R8A8: opaque red */
    qtest_writel(qts, pt, 0x80000000 | (page >> 12));
    qtest_writel(qts, pd + (iova >> 22) * 4, 0x90000000 | (pt >> 12));
    qtest_writel(qts, MC_BASE + MC_PTB_ASID, 0);
    qtest_writel(qts, MC_BASE + MC_PTB_DATA, 0x80000000 | (pd >> 12));
    qtest_writel(qts, MC_BASE + MC_DC_ASID, 0x80000000);
    qtest_writel(qts, MC_BASE + MC_SMMU_CONFIG, 1);

    qtest_writel(qts, DC_BASE + 0x042 * 4, 0x10);         /* select window A */
    qtest_writel(qts, DC_BASE + 0x703 * 4, 12);           /* B8G8R8A8 */
    qtest_writel(qts, DC_BASE + 0x705 * 4, (1 << 16) | 1); /* 1x1 */
    qtest_writel(qts, DC_BASE + 0x70a * 4, 4);
    qtest_writel(qts, DC_BASE + 0x800 * 4, iova);
    qtest_writel(qts, DC_BASE + 0x700 * 4, 1u << 30);     /* enable */

    fd = g_file_open_tmp("au491-dc-XXXXXX.ppm", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qobject_unref(qtest_qmp(qts, "{'execute':'screendump',"
                            "'arguments':{'filename':%s}}", path));
    g_assert_true(g_file_get_contents(path, &ppm, &len, NULL));
    g_assert_true(g_str_has_prefix(ppm, "P6\n1 1\n255\n"));
    g_assert_cmpuint(len, >=, 14);
    g_assert_cmphex((uint8_t)ppm[11], ==, 0xff);   /* R */
    g_assert_cmphex((uint8_t)ppm[12], ==, 0);      /* G */
    g_assert_cmphex((uint8_t)ppm[13], ==, 0);      /* B */
    g_free(ppm);
    unlink(path);
    stop(qts, stage1);
}

/*
 * CWM buffers are rendered by GL bottom-up and scanned out with
 * WIN_OPTIONS.V_DIRECTION: the last line in memory is the top of the screen.
 */
static void test_dc_vflip(void)
{
    const uint32_t fb = 0x81300000;
    char *stage1, *ppm = NULL;
    QTestState *qts = start(&stage1);
    g_autofree char *path = NULL;
    gsize len;
    int fd;

    for (unsigned i = 0; i < 4; i++) {
        qtest_writel(qts, fb + i * 4, 0xffff0000);       /* line 0: red */
        qtest_writel(qts, fb + 16 + i * 4, 0xff00ff00);  /* line 1: green */
    }
    qtest_writel(qts, DC_BASE + 0x042 * 4, 0x10);
    qtest_writel(qts, DC_BASE + 0x703 * 4, 12);     /* B8G8R8A8 */
    qtest_writel(qts, DC_BASE + 0x705 * 4, (2 << 16) | 4);  /* 4x2 */
    qtest_writel(qts, DC_BASE + 0x70a * 4, 16);
    qtest_writel(qts, DC_BASE + 0x800 * 4, fb);
    qtest_writel(qts, DC_BASE + 0x700 * 4, (1u << 30) | (1u << 2));

    fd = g_file_open_tmp("au491-dc-XXXXXX.ppm", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qobject_unref(qtest_qmp(qts, "{'execute':'screendump',"
                            "'arguments':{'filename':%s}}", path));
    g_assert_true(g_file_get_contents(path, &ppm, &len, NULL));
    g_assert_true(g_str_has_prefix(ppm, "P6\n4 2\n255\n"));
    /* 4 RGB pixels make a 12-byte row, so no row padding. */
    g_assert_cmpuint(len, >=, 11 + 24);
    g_assert_cmphex((uint8_t)ppm[11], ==, 0);      /* top row: green */
    g_assert_cmphex((uint8_t)ppm[12], ==, 0xff);
    g_assert_cmphex((uint8_t)ppm[23], ==, 0xff);   /* bottom row: red */
    g_assert_cmphex((uint8_t)ppm[24], ==, 0);
    g_free(ppm);
    unlink(path);
    stop(qts, stage1);
}

#define DC_CMD_DISPLAY_COMMAND  (DC_BASE + 0x032 * 4)
#define DC_CMD_CONT_SYNCPT_VSYNC (DC_BASE + 0x028 * 4)
#define DC_CMD_GENERAL_INCR_SYNCPT DC_BASE
#define DC_DISP_CTRL_C_DISPLAY  0x20
#define DC_FRAME_NS             16666667

/*
 * The frame clock starts with the display. A guest that rewrites
 * DISPLAY_COMMAND while running must not delay the next frame end.
 */
static void test_dc_frame_not_rearmed(void)
{
    char *stage1;
    QTestState *qts = start(&stage1);

    qtest_writel(qts, DC_CMD_CONT_SYNCPT_VSYNC, 0x100 | 9);
    qtest_writel(qts, DC_CMD_DISPLAY_COMMAND, DC_DISP_CTRL_C_DISPLAY);
    qtest_clock_step(qts, 10000000);
    qtest_writel(qts, DC_CMD_DISPLAY_COMMAND, DC_DISP_CTRL_C_DISPLAY);
    qtest_clock_step(qts, DC_FRAME_NS - 10000000);
    g_assert_cmpuint(qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(9)), ==, 1);
    qtest_clock_step(qts, DC_FRAME_NS);
    g_assert_cmpuint(qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(9)), ==, 2);
    stop(qts, stage1);
}

/*
 * A frame-conditioned increment queued while the display runs is released
 * when the display stops, once, instead of waiting for a frame that never
 * comes.
 */
static void test_dc_stop_releases_pending(void)
{
    char *stage1;
    QTestState *qts = start(&stage1);

    qtest_writel(qts, DC_CMD_DISPLAY_COMMAND, DC_DISP_CTRL_C_DISPLAY);
    qtest_writel(qts, DC_CMD_GENERAL_INCR_SYNCPT, (1 << 8) | 10);
    g_assert_cmpuint(qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(10)), ==, 0);
    qtest_writel(qts, DC_CMD_DISPLAY_COMMAND, 0);
    g_assert_cmpuint(qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(10)), ==, 1);
    qtest_writel(qts, DC_CMD_DISPLAY_COMMAND, DC_DISP_CTRL_C_DISPLAY);
    qtest_clock_step(qts, 2 * DC_FRAME_NS);
    g_assert_cmpuint(qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(10)), ==, 1);
    stop(qts, stage1);
}

#define MC_GR2D_ASID        0x24c
#define GR2D_SYNCPT         7

/* One identity GR2D copy on channel 0, then INCR_SYNCPT GR2D_SYNCPT. */
static void gr2d_copy(QTestState *qts, uint32_t src, uint32_t sstride,
                      uint32_t dst, uint32_t dstride, unsigned w, unsigned h)
{
    const uint32_t size = ((h - 1) << 16) | w;
    const uint32_t cmds[] = {
        0x52 << 6,                              /* SETCLASS GR2D blit */
        0x10090001, 0x38,                       /* trigger on method 0x38 */
        0x10110004, 0x1000, 0, 0x1000, 0,       /* identity stretch */
        0x101c0002, 14 | (14 << 8), 0,          /* 32 bpp, no ROP flags */
        0x102b0001, dst,
        0x102e0001, dstride,
        0x10310001, src,
        0x10330001, sstride,
        0x10370002, size, size,                 /* size, then trigger */
        0x10000001, GR2D_SYNCPT,                /* OP_DONE increment */
    };

    host1x_submit_at(qts, 0, HOST1X_CMDBUF, cmds, ARRAY_SIZE(cmds));
    g_assert_cmpuint(qtest_readl(qts, HOST1X_BASE + HOST1X_SYNCPT(GR2D_SYNCPT)),
                     ==, 1);
}

/*
 * GR2D copies through the SMMU. Rows cross 4 KiB pages that map to
 * non-adjacent physical pages, on both sides, at different offsets; bytes
 * outside the destination rectangle stay untouched.
 */
static void test_gr2d_copy_smmu_pages(void)
{
    const uint32_t pd = 0x81100000, spt = 0x81101000, dpt = 0x81102000;
    const uint32_t sp[2] = { 0x81210000, 0x81230000 };
    const uint32_t dp[2] = { 0x81250000, 0x81270000 };
    const uint32_t siova = 0x20000e00, diova = 0x30000f40;
    const unsigned w = 160, h = 3, stride = 0x400;     /* 640-byte rows */
    g_autofree uint8_t *page = g_malloc(0x1000);
    char *stage1;
    QTestState *qts = start(&stage1);

    for (unsigned i = 0; i < 2; i++) {
        for (unsigned b = 0; b < 0x1000; b++) {
            page[b] = (uint8_t)(b * 7 + i * 131 + 1);
        }
        qtest_memwrite(qts, sp[i], page, 0x1000);
        qtest_memset(qts, dp[i], 0xee, 0x1000);
        qtest_writel(qts, spt + i * 4, 0x80000000 | (sp[i] >> 12));
        qtest_writel(qts, dpt + i * 4, 0x80000000 | (dp[i] >> 12));
    }
    qtest_writel(qts, pd + (siova >> 22) * 4, 0x90000000 | (spt >> 12));
    qtest_writel(qts, pd + (diova >> 22) * 4, 0x90000000 | (dpt >> 12));
    qtest_writel(qts, MC_BASE + MC_PTB_ASID, 1);
    qtest_writel(qts, MC_BASE + MC_PTB_DATA, 0x80000000 | (pd >> 12));
    qtest_writel(qts, MC_BASE + MC_GR2D_ASID, 0x80000001);
    qtest_writel(qts, MC_BASE + MC_SMMU_CONFIG, 1);

    gr2d_copy(qts, siova, stride, diova, stride, w, h);

    /* Walk every destination page byte against what the copy should hold. */
    for (unsigned i = 0; i < 2; i++) {
        qtest_memread(qts, dp[i], page, 0x1000);
        for (unsigned b = 0; b < 0x1000; b++) {
            uint32_t off = (diova & ~0xfffu) + i * 0x1000 + b - diova;
            uint8_t want = 0xee;
            if (off < h * stride && off % stride < w * 4) {
                uint32_t s = siova + off / stride * stride + off % stride;
                unsigned spage = (s >> 12) - (siova >> 12);
                want = (uint8_t)((s & 0xfff) * 7 + spage * 131 + 1);
            }
            if (page[b] != want) {
                g_error("dst page %u byte %03x: got %02x want %02x",
                        i, b, page[b], want);
            }
        }
    }
    stop(qts, stage1);
}

/*
 * A full-screen copy without the SMMU: right result at the corners, and
 * the host time is reported (the copy runs with the BQL held).
 */
static void test_gr2d_copy_fullscreen(void)
{
    const uint32_t src = 0x82000000, dst = 0x83000000;
    const unsigned w = 1440, h = 540, stride = w * 4;
    char *stage1;
    QTestState *qts = start(&stage1);
    gint64 t0;

    qtest_memset(qts, src, 0x5a, stride * h);
    qtest_memset(qts, dst, 0, stride * h + 4);
    t0 = g_get_monotonic_time();
    gr2d_copy(qts, src, stride, dst, stride, w, h);
    g_test_message("1440x540x4 GR2D copy: %" PRId64 " us",
                   g_get_monotonic_time() - t0);
    g_assert_cmphex(qtest_readl(qts, dst), ==, 0x5a5a5a5a);
    g_assert_cmphex(qtest_readl(qts, dst + stride * h - 4), ==, 0x5a5a5a5a);
    g_assert_cmphex(qtest_readl(qts, dst + stride * h), ==, 0);
    stop(qts, stage1);
}

/*
 * Tegra EHCI instance i sits at 0x7d000000 + i * 0x4000 (caps at +0x100, one
 * root port, PORTSC at +0x174). Buses are named usb-bus.<i> in instance
 * order, so usb-bus.0 is the controller the guest's io-usb drives.
 */
#define EHCI_BASE(i)        (0x7d000000u + (i) * 0x4000u)
#define EHCI_CAPLENGTH      0x100
#define EHCI_PORTSC         0x174
#define PORTSC_CCS          (1u << 0)

static void test_ehci_usb_storage(void)
{
    char *stage1;
    QTestState *qts;

    if (!qtest_has_device("usb-storage")) {
        g_test_skip("usb-storage not built");
        return;
    }
    stage1 = make_stage1();
    qts = qtest_initf("-machine mhi2-au491 -m 1G -bios %s "
                      "-blockdev driver=null-co,node-name=stick,size=16777216 "
                      "-device usb-storage,bus=usb-bus.0,drive=stick", stage1);
    /* CAPLENGTH 0x30 (opregs at +0x130), HCIVERSION 0x0100 */
    g_assert_cmphex(qtest_readl(qts, EHCI_BASE(0) + EHCI_CAPLENGTH), ==,
                    0x01000030);
    g_assert_cmphex(qtest_readl(qts, EHCI_BASE(0) + EHCI_PORTSC) & PORTSC_CCS,
                    ==, PORTSC_CCS);
    g_assert_cmphex(qtest_readl(qts, EHCI_BASE(1) + EHCI_PORTSC) & PORTSC_CCS,
                    ==, 0);
    g_assert_cmphex(qtest_readl(qts, EHCI_BASE(2) + EHCI_PORTSC) & PORTSC_CCS,
                    ==, 0);
    stop(qts, stage1);
}

/*
 * A system reset clears the EHCI operational registers but leaves the
 * stick attached: the port reports a connection again afterwards.
 */
#define EHCI_USBINTR        0x138

static void test_ehci_reset(void)
{
    char *stage1;
    QTestState *qts;

    if (!qtest_has_device("usb-storage")) {
        g_test_skip("usb-storage not built");
        return;
    }
    stage1 = make_stage1();
    qts = qtest_initf("-machine mhi2-au491 -m 1G -bios %s "
                      "-blockdev driver=null-co,node-name=stick,size=16777216 "
                      "-device usb-storage,bus=usb-bus.0,drive=stick", stage1);
    qtest_writel(qts, EHCI_BASE(0) + EHCI_USBINTR, 0x3f);
    g_assert_cmphex(qtest_readl(qts, EHCI_BASE(0) + EHCI_USBINTR), ==, 0x3f);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, EHCI_BASE(0) + EHCI_USBINTR), ==, 0);
    g_assert_cmphex(qtest_readl(qts, EHCI_BASE(0) + EHCI_CAPLENGTH), ==,
                    0x01000030);
    g_assert_cmphex(qtest_readl(qts, EHCI_BASE(0) + EHCI_PORTSC) & PORTSC_CCS,
                    ==, PORTSC_CCS);
    stop(qts, stage1);
}

/*
 * audio_player opens /dev/i2c0 (Tegra I2C1) and writes the TLV320DAC3100
 * page and soft-reset registers; with no slave on that bus every transfer
 * NACKs and the app requests a reboot.  The legacy CMD interface takes the
 * 7-bit address shifted left, bit 0 set for a read.
 */
#define I2C1_BASE           0x7000C000
#define I2C_CNFG            0x00
#define I2C_CMD_ADDR0       0x04
#define I2C_CMD_DATA1       0x0c
#define I2C_STATUS          0x1c
#define I2C_CNFG_CMD1       (1u << 6)
#define I2C_CNFG_SEND       (1u << 9)
#define AU491_DAC_I2C_ADDR  0x18

static uint32_t i2c1_xfer(QTestState *qts, bool read, unsigned len,
                          uint32_t *data)
{
    qtest_writel(qts, I2C1_BASE + I2C_CMD_ADDR0,
                 AU491_DAC_I2C_ADDR << 1 | read);
    if (!read) {
        qtest_writel(qts, I2C1_BASE + I2C_CMD_DATA1, *data);
    }
    qtest_writel(qts, I2C1_BASE + I2C_CNFG, (len - 1) << 1 |
                 (read ? I2C_CNFG_CMD1 : 0) | I2C_CNFG_SEND);
    if (read) {
        *data = qtest_readl(qts, I2C1_BASE + I2C_CMD_DATA1);
    }
    return qtest_readl(qts, I2C1_BASE + I2C_STATUS) & 0xf;
}

static void dac_write(QTestState *qts, uint8_t reg, uint8_t val)
{
    uint32_t data = reg | val << 8;

    g_assert_cmpuint(i2c1_xfer(qts, false, 2, &data), ==, 0);
}

static uint8_t dac_read(QTestState *qts, uint8_t reg)
{
    uint32_t data = reg;

    g_assert_cmpuint(i2c1_xfer(qts, false, 1, &data), ==, 0);
    g_assert_cmpuint(i2c1_xfer(qts, true, 1, &data), ==, 0);
    return data & 0xff;
}

static void test_i2c1_dac(void)
{
    char *stage1;
    QTestState *qts = start(&stage1);

    /* Page 0, then soft reset (P0 R1 = 1), as softReset() does. */
    dac_write(qts, 0x00, 0x00);
    dac_write(qts, 0x01, 0x01);
    /* setupDac() then checks the active-low overtemperature flag. */
    g_assert_cmphex(dac_read(qts, 0x03) & 0x02, ==, 0x02);

    /* Registers are paged: a page 1 write must not land in page 0. */
    dac_write(qts, 0x3f, 0xd4);
    dac_write(qts, 0x00, 0x01);
    dac_write(qts, 0x3f, 0x12);
    g_assert_cmphex(dac_read(qts, 0x3f), ==, 0x12);
    dac_write(qts, 0x00, 0x00);
    g_assert_cmphex(dac_read(qts, 0x00), ==, 0x00);
    g_assert_cmphex(dac_read(qts, 0x3f), ==, 0xd4);

    /* Soft reset restores defaults. */
    dac_write(qts, 0x01, 0x01);
    g_assert_cmphex(dac_read(qts, 0x3f), ==, 0x00);
    g_assert_cmphex(dac_read(qts, 0x03) & 0x02, ==, 0x02);
    stop(qts, stage1);
}

/*
 * mostcoreapp drives the MOST INIC (OS81118) on /dev/i2c0 at 7-bit 0x20
 * with whole port messages: one write per message, a 2-byte read of the
 * big-endian length, then a read of the whole message again from byte 0.
 * The INIC pulls GPIO Y5 (most_most_int) low while it has a message
 * queued; mostcoreapp pulses GPIO Z1 (most_rst_in) low to reset it.
 * Messages are longer than CMD mode allows, so these use packet mode.
 */
#define I2C_TX_FIFO         0x50
#define I2C_RX_FIFO         0x54
#define I2C_INT_STATUS      0x68
#define I2C_INT_NACK        (1u << 3)
#define I2C_CNFG_PACKET     (1u << 10)
#define AU491_INIC_I2C_ADDR 0x20
/* Port Y is bank 6 port 0, port Z bank 6 port 1. */
#define GPIO_Y_IN           0x6000d630
#define GPIO_Z_CNF          0x6000d604
#define GPIO_Z_OE           0x6000d614
#define GPIO_Z_OUT          0x6000d624
#define MOST_INT            (1u << 5)
#define MOST_RST            (1u << 1)
/* Guest time the model waits after Protected, and for the 0x303 SetGet. */
#define INIC_VERSION_DELAY_NS   (100 * 1000 * 1000)
#define INIC_VERSION_RETRY_NS   (300 * 1000 * 1000)
/* INT goes high this long between two queued messages (a new edge each). */
#define INIC_INT_GAP_NS         (50 * 1000)

static bool inic_xfer(QTestState *qts, bool read, uint8_t *buf, unsigned len)
{
    qtest_writel(qts, I2C1_BASE + I2C_CNFG, I2C_CNFG_PACKET);
    qtest_writel(qts, I2C1_BASE + I2C_INT_STATUS, 0xffffffff);
    qtest_writel(qts, I2C1_BASE + I2C_TX_FIFO, 0x10);
    qtest_writel(qts, I2C1_BASE + I2C_TX_FIFO, len - 1);
    qtest_writel(qts, I2C1_BASE + I2C_TX_FIFO,
                 AU491_INIC_I2C_ADDR << 1 | (read ? 1u << 19 : 0));
    for (unsigned i = 0; i < len; i += 4) {
        uint32_t w = 0;
        if (read) {
            w = qtest_readl(qts, I2C1_BASE + I2C_RX_FIFO);
            for (unsigned j = 0; j < 4 && i + j < len; j++) {
                buf[i + j] = w >> (8 * j);
            }
        } else {
            for (unsigned j = 0; j < 4 && i + j < len; j++) {
                w |= (uint32_t)buf[i + j] << (8 * j);
            }
            qtest_writel(qts, I2C1_BASE + I2C_TX_FIFO, w);
        }
    }
    return !(qtest_readl(qts, I2C1_BASE + I2C_INT_STATUS) & I2C_INT_NACK);
}

static void inic_write(QTestState *qts, const uint8_t *msg, unsigned len)
{
    uint8_t buf[128];

    memcpy(buf, msg, len);
    g_assert_true(inic_xfer(qts, false, buf, len));
}

/* Read one queued message the way mostcoreapp does: size, then whole. */
static unsigned inic_read(QTestState *qts, uint8_t *buf)
{
    unsigned pml;

    g_assert_true(inic_xfer(qts, true, buf, 2));
    pml = buf[0] << 8 | buf[1];
    if (pml) {
        g_assert_true(inic_xfer(qts, true, buf, pml + 2));
        g_assert_cmpuint(buf[0] << 8 | buf[1], ==, pml);
    }
    return pml;
}

static bool inic_int_low(QTestState *qts)
{
    return !(qtest_readl(qts, GPIO_Y_IN) & MOST_INT);
}

static void inic_expect(QTestState *qts, const uint8_t *msg, unsigned len)
{
    uint8_t buf[128];

    if (!inic_int_low(qts)) {
        qtest_clock_step(qts, INIC_INT_GAP_NS);
    }
    g_assert_true(inic_int_low(qts));
    g_assert_cmpuint(inic_read(qts, buf) + 2, ==, len);
    g_assert_cmpmem(buf, len, msg, len);
}

/* Nothing queued: INT released and a size read returns PML 0. */
#define inic_expect_none(qts) do {                                  \
        uint8_t nbuf_[128];                                         \
        g_assert_false(inic_int_low(qts));                          \
        g_assert_cmpuint(inic_read(qts, nbuf_), ==, 0);             \
    } while (0)

static void test_i2c1_inic(void)
{
    static const uint8_t sync[] = { 0x00, 0x03, 0x02, 0x18, 0xc0 };
    static const uint8_t sync_ack[] = { 0x00, 0x03, 0x02, 0x1a, 0x90 };
    /* TX status 0x04 is XMIT_SUCCESS; 0x20 would read as wrong target. */
    static const uint8_t icm_ack[] = { 0x00, 0x03, 0x02, 0x12, 0x04 };
    static const uint8_t mcm_ack[] = { 0x00, 0x03, 0x02, 0x02, 0x04 };
    /* Host status-type messages (RX credit): the INIC does not answer. */
    static const uint8_t icm_credit[] = { 0x00, 0x03, 0x02, 0x12, 0x44 };
    static const uint8_t mcm_credit[] = { 0x00, 0x03, 0x02, 0x02, 0x44 };
    static const uint8_t ehci_get[] = {
        0x00, 0x06, 0x01, 0x14, 0x30, 0x01, 0x00, 0x00 };
    static const uint8_t ehci_set2[] = {
        0x00, 0x07, 0x01, 0x14, 0x30, 0x00, 0x00, 0x01, 0x02 };
    static const uint8_t ehci_st0[] = {
        0x00, 0x07, 0x01, 0x14, 0x30, 0x0c, 0x00, 0x01, 0x00 };
    static const uint8_t ehci_st2[] = {
        0x00, 0x07, 0x01, 0x14, 0x30, 0x0c, 0x00, 0x01, 0x02 };
    static const uint8_t version[] = {
        0x00, 0x1a, 0x01, 0x14, 0x20, 0x0c, 0x00, 0x14,
        0x00, 0x00, 0x08, 0x11, 0x10, 0x10, 0x04, 0x11, 0x00, 0x90,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    /* Required network statuses, sent once after Protected + Version. */
    static const uint8_t st_40e[] = { 0x00, 0x0b, 0x01, 0x14, 0x40, 0xec,
                                      0x00, 0x05, 0, 0, 0, 0, 0 };
    static const uint8_t st_407[] = { 0x00, 0x07, 0x01, 0x14, 0x40, 0x7c,
                                      0x00, 0x01, 0 };
    static const uint8_t st_503[] = { 0x00, 0x07, 0x01, 0x14, 0x50, 0x3c,
                                      0x00, 0x01, 0 };
    static const uint8_t st_502[] = { 0x00, 0x07, 0x01, 0x14, 0x50, 0x2c,
                                      0x00, 0x01, 0 };
    static const uint8_t st_506[] = { 0x00, 0x07, 0x01, 0x14, 0x50, 0x6c,
                                      0x00, 0x01, 0 };
    static const uint8_t st_50a[] = { 0x00, 0x0a, 0x01, 0x14, 0x50, 0xac,
                                      0x00, 0x04, 0, 0, 0, 0 };
    static const uint8_t st_50e[] = { 0x00, 0x08, 0x01, 0x14, 0x50, 0xec,
                                      0x00, 0x02, 0, 0 };
    static const uint8_t st_30a[] = { 0x00, 0x0b, 0x01, 0x14, 0x30, 0xac,
                                      0x00, 0x05, 0x00, 0x01, 0xf4,
                                      0xff, 0xff };
    /* MCM NetBlock statuses, one per host RX credit on the MCM FIFO. */
    static const uint8_t st_group[] = {
        0x00, 0x0d, 0x06, 0x04, 0x00, 0x00, 0x01, 0x01, 0x00,
        0x00, 0x4c, 0x00, 0x02, 0x03, 0xc8 };
    static const uint8_t st_retry[] = {
        0x00, 0x0d, 0x06, 0x04, 0x00, 0x00, 0x01, 0x01, 0x00,
        0x00, 0x7c, 0x00, 0x02, 0x00, 0x01 };
    static const uint8_t st_node0[] = {
        0x00, 0x0d, 0x06, 0x04, 0x00, 0x00, 0x01, 0x01, 0x00,
        0x00, 0x3c, 0x00, 0x02, 0x01, 0x00 };
    static const uint8_t node_set[] = {
        0x00, 0x0c, 0x05, 0x04, 0x01, 0x00, 0x01, 0x00,
        0x00, 0x30, 0x00, 0x02, 0x01, 0x07 };
    static const uint8_t st_node[] = {
        0x00, 0x0d, 0x06, 0x04, 0x00, 0x00, 0x01, 0x01, 0x00,
        0x00, 0x3c, 0x00, 0x02, 0x01, 0x07 };
    static const uint8_t setget_303[] = {
        0x00, 0x09, 0x01, 0x14, 0x30, 0x32, 0x00, 0x03, 0x01, 0x05, 0x05 };
    static const uint8_t st_303[] = {
        0x00, 0x09, 0x01, 0x14, 0x30, 0x3c, 0x00, 0x03, 0x01, 0x05, 0x05 };
    char *stage1;
    QTestState *qts = start(&stage1);
    uint8_t buf[128];

    /* Idle: INT released, nothing queued. */
    inic_expect_none(qts);

    /* FIFO sync: only its status.  Version waits for the host's Get. */
    inic_write(qts, sync, sizeof(sync));
    inic_expect(qts, sync_ack, sizeof(sync_ack));
    inic_expect_none(qts);
    inic_write(qts, icm_credit, sizeof(icm_credit));
    inic_expect_none(qts);

    /* A size read alone does not consume the message. */
    inic_write(qts, ehci_get, sizeof(ehci_get));
    g_assert_true(inic_xfer(qts, true, buf, 2));
    g_assert_true(inic_xfer(qts, true, buf, 2));
    g_assert_cmphex(buf[1], ==, 0x03);
    inic_expect(qts, icm_ack, sizeof(icm_ack));
    /*
     * The host's INT is edge-triggered: with Protected still queued, INT is
     * released after the read and falls again after a short gap.
     */
    g_assert_false(inic_int_low(qts));
    qtest_clock_step(qts, INIC_INT_GAP_NS - 1);
    g_assert_false(inic_int_low(qts));
    qtest_clock_step(qts, 1);
    g_assert_true(inic_int_low(qts));
    inic_expect(qts, ehci_st0, sizeof(ehci_st0));

    /*
     * The host resets its required-status mask some time after it reads
     * Protected, so Version waits; the host's 0x303 SetGet proves Version
     * was taken, and only then do the required statuses follow.
     */
    inic_expect_none(qts);
    /* The delay runs from when Protected was queued, before the INT gap. */
    qtest_clock_step(qts, INIC_VERSION_DELAY_NS - INIC_INT_GAP_NS - 1);
    inic_expect_none(qts);
    qtest_clock_step(qts, 1);
    inic_expect(qts, version, sizeof(version));
    inic_expect_none(qts);

    inic_write(qts, setget_303, sizeof(setget_303));
    inic_expect(qts, icm_ack, sizeof(icm_ack));
    inic_expect(qts, st_303, sizeof(st_303));
    inic_expect(qts, st_40e, sizeof(st_40e));
    inic_expect(qts, st_407, sizeof(st_407));
    inic_expect(qts, st_503, sizeof(st_503));
    inic_expect(qts, st_502, sizeof(st_502));
    inic_expect(qts, st_506, sizeof(st_506));
    inic_expect(qts, st_50a, sizeof(st_50a));
    inic_expect(qts, st_50e, sizeof(st_50e));
    inic_expect(qts, st_30a, sizeof(st_30a));
    /* MCM NetBlock statuses are unsolicited, one per MCM RX credit. */
    inic_expect(qts, st_node0, sizeof(st_node0));
    inic_expect_none(qts);
    qtest_clock_step(qts, INIC_VERSION_RETRY_NS * 3);
    inic_expect_none(qts);
    inic_write(qts, mcm_credit, sizeof(mcm_credit));
    inic_expect(qts, st_group, sizeof(st_group));
    inic_expect_none(qts);
    /* A host NodeAddress.Set queues behind the pending Retry status. */
    inic_write(qts, node_set, sizeof(node_set));
    inic_expect(qts, mcm_ack, sizeof(mcm_ack));
    inic_expect_none(qts);
    inic_write(qts, mcm_credit, sizeof(mcm_credit));
    inic_expect(qts, st_retry, sizeof(st_retry));
    inic_write(qts, mcm_credit, sizeof(mcm_credit));
    inic_expect(qts, st_node, sizeof(st_node));
    inic_write(qts, mcm_credit, sizeof(mcm_credit));
    inic_expect_none(qts);

    /* GoAttached; a later Get in the same sync cycle repeats nothing. */
    inic_write(qts, ehci_set2, sizeof(ehci_set2));
    inic_expect(qts, icm_ack, sizeof(icm_ack));
    inic_expect(qts, ehci_st2, sizeof(ehci_st2));
    inic_write(qts, ehci_get, sizeof(ehci_get));
    inic_expect(qts, icm_ack, sizeof(icm_ack));
    inic_expect(qts, ehci_st2, sizeof(ehci_st2));
    inic_expect_none(qts);

    /* A reset pulse on Z1 drops the queue and the EHCI state. */
    inic_write(qts, ehci_get, sizeof(ehci_get));
    g_assert_true(inic_int_low(qts));
    qtest_writel(qts, GPIO_Z_CNF, MOST_RST);
    qtest_writel(qts, GPIO_Z_OUT, MOST_RST);
    qtest_writel(qts, GPIO_Z_OE, MOST_RST);
    qtest_writel(qts, GPIO_Z_OUT, 0);
    qtest_writel(qts, GPIO_Z_OUT, MOST_RST);
    inic_expect_none(qts);

    /*
     * No 0x303 SetGet: Version is sent once more, then the model gives up
     * waiting and sends an unsolicited 0x303 status and the rest.
     */
    inic_write(qts, sync, sizeof(sync));
    inic_expect(qts, sync_ack, sizeof(sync_ack));
    inic_write(qts, ehci_get, sizeof(ehci_get));
    inic_expect(qts, icm_ack, sizeof(icm_ack));
    inic_expect(qts, ehci_st0, sizeof(ehci_st0));
    qtest_clock_step(qts, INIC_VERSION_DELAY_NS - INIC_INT_GAP_NS);
    inic_expect(qts, version, sizeof(version));
    qtest_clock_step(qts, INIC_VERSION_RETRY_NS - 1);
    inic_expect_none(qts);
    qtest_clock_step(qts, 1);
    inic_expect(qts, version, sizeof(version));
    inic_expect_none(qts);
    qtest_clock_step(qts, INIC_VERSION_RETRY_NS);
    inic_expect(qts, st_303, sizeof(st_303));
    inic_expect(qts, st_40e, sizeof(st_40e));
    inic_read(qts, buf);
    inic_read(qts, buf);
    inic_read(qts, buf);
    inic_read(qts, buf);
    inic_read(qts, buf);
    inic_read(qts, buf);
    inic_expect(qts, st_30a, sizeof(st_30a));
    inic_expect(qts, st_node0, sizeof(st_node0));
    inic_expect_none(qts);

    /* A new sync cancels a pending Version. */
    inic_write(qts, sync, sizeof(sync));
    inic_expect(qts, sync_ack, sizeof(sync_ack));
    inic_write(qts, ehci_get, sizeof(ehci_get));
    inic_expect(qts, icm_ack, sizeof(icm_ack));
    inic_expect(qts, ehci_st0, sizeof(ehci_st0));
    inic_write(qts, sync, sizeof(sync));
    inic_expect(qts, sync_ack, sizeof(sync_ack));
    qtest_clock_step(qts, INIC_VERSION_DELAY_NS * 10);
    inic_expect_none(qts);
    stop(qts, stage1);
}

/*
 * Save the whole machine (wifi=off: the Marvell SDIO model is unmigratable)
 * to a file and load it into a fresh QEMU: no other device may block it,
 * and the PCIe root port's bus-number register (root port 1, offset 0x18)
 * must come back as the guest left it.
 */
#define PCIE_RP1_BUSNUM     0x1018u

static void wait_migration(QTestState *qts, const char *done)
{
    for (int i = 0; i < 600; i++) {
        QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-migrate' }");
        QDict *ret = qdict_get_qdict(rsp, "return");
        const char *st = qdict_haskey(ret, "status") ?
                         qdict_get_str(ret, "status") : "none";
        bool finished = !strcmp(st, done);

        g_assert_cmpstr(st, !=, "failed");
        qobject_unref(rsp);
        if (finished) {
            return;
        }
        g_usleep(50 * 1000);
    }
    g_assert_not_reached();
}

/* Port DD (29), pin 4: an input that nothing on the board model drives. */
#define GPIO_DD_IN          0x6000d734
#define GPIO_DD4            (29 * 8 + 4)

static void test_gpio_input_high(void)
{
    char *stage1 = make_stage1();
    QTestState *qts;

    qts = qtest_initf("-machine mhi2-au491 -m 1G -bios %s", stage1);
    g_assert_cmphex(qtest_readl(qts, GPIO_DD_IN), ==, 0);
    qtest_quit(qts);

    qts = qtest_initf("-machine mhi2-au491 -m 1G -bios %s "
                      "-global tegra30-gpio.input-high=%d", stage1, GPIO_DD4);
    g_assert_cmphex(qtest_readl(qts, GPIO_DD_IN), ==, 1u << 4);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, GPIO_DD_IN), ==, 1u << 4);
    stop(qts, stage1);
}

static void test_migrate_file(void)
{
    char *stage1 = make_stage1();
    QTestState *src, *dst;
    g_autofree char *mig = NULL;
    g_autofree char *uri = NULL;
    int fd = g_file_open_tmp("au491-mig-XXXXXX", &mig, NULL);
    QDict *rsp;

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", mig);
    src = qtest_initf("-machine mhi2-au491,wifi=off -m 1G -bios %s", stage1);
    qtest_writel(src, PCIE_RP1_BUSNUM, 0x00020100);
    qtest_qmp_assert_success(src, "{ 'execute': 'stop' }");
    qtest_qmp_assert_success(src, "{ 'execute': 'migrate', 'arguments':"
                             " { 'uri': %s } }", uri);
    wait_migration(src, "completed");
    qtest_quit(src);

    dst = qtest_initf("-machine mhi2-au491,wifi=off -m 1G -bios %s "
                      "-incoming file:%s",
                      stage1, mig);
    for (int i = 0; i < 600; i++) {
        const char *st;
        bool loading;

        rsp = qtest_qmp(dst, "{ 'execute': 'query-status' }");
        st = qdict_get_str(qdict_get_qdict(rsp, "return"), "status");
        loading = !strcmp(st, "inmigrate");
        qobject_unref(rsp);
        if (!loading) {
            break;
        }
        g_usleep(50 * 1000);
    }
    g_assert_cmphex(qtest_readl(dst, PCIE_RP1_BUSNUM), ==, 0x00020100);
    unlink(mig);
    stop(dst, stage1);
}

/*
 * Every vCPU must stop when QEMU quits after a system reset.  Five of the
 * six vCPUs (the other A9s, the LP core, the AVP) stay halted, so their
 * dummy-accel threads hold a pending kick while CPU0's thread sits in its
 * wait.  On macOS a sigwait() takes a SIGUSR1 that pthread_kill() aimed at
 * another thread, so a halted vCPU's kick could be eaten by CPU0 and the
 * vCPU never saw its stop request: QEMU hung in pause_all_vcpus() at exit
 * and libqtest killed it after 30 s (about one run in seven).
 */
static void test_reset_then_quit(void)
{
    int i;

    for (i = 0; i < 30; i++) {
        char *stage1;
        QTestState *qts = start(&stage1);

        qtest_system_reset(qts);
        stop(qts, stage1);
    }
}

/*
 * UARTD (the 4th 8250, regshift 2) on a socket chardev.  A byte that arrives
 * before the guest driver opens the port sits in RBR with the FIFO off, so
 * the backend stops reading.  The driver's FIFO reset (FCR RFR) then drops
 * that byte; the bytes queued behind it must still be delivered.
 */
#define UARTD_BASE      0x70006300u
#define UART_RBR        0x00
#define UART_FCR        0x08
#define UART_LSR        0x14
#define LSR_DR          0x01

static int uart_wait_dr(QTestState *qts, int want)
{
    int i;

    for (i = 0; i < 400; i++) {
        if (!!(qtest_readl(qts, UARTD_BASE + UART_LSR) & LSR_DR) == want) {
            return 1;
        }
        g_usleep(5000);
    }
    return 0;
}

static void uart_rfr_case(uint32_t fcr)
{
    g_autofree char *dir = g_dir_make_tmp("au491-uart-XXXXXX", NULL);
    g_autofree char *sock = g_build_filename(dir, "s", NULL);
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    char *stage1 = make_stage1();
    QTestState *qts;
    int fd, i;

    qts = qtest_initf("-machine mhi2-au491 -m 1G -bios %s "
                      "-serial null -serial null -serial null "
                      "-chardev socket,id=link,path=%s,server=on,wait=off "
                      "-serial chardev:link", stage1, sock);
    g_assert_cmpuint(strlen(sock), <, sizeof(addr.sun_path));
    strcpy(addr.sun_path, sock);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(connect(fd, (struct sockaddr *)&addr, sizeof(addr)), ==, 0);

    /* Early byte: lands in RBR, FIFO off, backend stops reading. */
    g_assert_cmpint(write(fd, "A", 1), ==, 1);
    g_assert_true(uart_wait_dr(qts, 1));
    g_assert_cmpint(write(fd, "BC", 2), ==, 2);
    for (i = 0; i < 20; i++) {
        qtest_readl(qts, UARTD_BASE + UART_LSR);   /* let the main loop run */
        g_usleep(5000);
    }

    /* Driver open: FIFO reset drops the early byte... */
    qtest_writel(qts, UARTD_BASE + UART_FCR, fcr);
    /* ...and the queued bytes must still arrive. */
    g_assert_true(uart_wait_dr(qts, 1));
    g_assert_cmphex(qtest_readl(qts, UARTD_BASE + UART_RBR) & 0xff, ==, 'B');
    g_assert_true(uart_wait_dr(qts, 1));
    g_assert_cmphex(qtest_readl(qts, UARTD_BASE + UART_RBR) & 0xff, ==, 'C');

    close(fd);
    stop(qts, stage1);
    unlink(sock);
    rmdir(dir);
}

/* FIFO stays off: RFR alone. */
static void test_uart_rfr_fifo_off(void)
{
    uart_rfr_case(0x02);
}

/* The stand-in's own open sequence: FIFO on + reset both FIFOs. */
static void test_uart_rfr_fifo_on(void)
{
    uart_rfr_case(0x07);
}

/*
 * Generic qtests (qom-test, device-introspect-test) start every machine
 * without -bios; the MHI2 boards must come up under qtest without firmware.
 */
static void test_no_bios(const void *data)
{
    const char *machine = data;
    QTestState *qts;
    QDict *resp;

    if (!qtest_has_machine(machine)) {
        g_test_skip("machine not built");
        return;
    }
    qts = qtest_initf("-machine %s", machine);
    resp = qtest_qmp(qts, "{ 'execute': 'query-status' }");
    g_assert(qdict_haskey(resp, "return"));
    qobject_unref(resp);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    static const char * const no_bios_machines[] = {
        "mhi2-au491", "mhi2-harman", "mhi2q",
    };

    g_test_init(&argc, &argv, NULL);

    for (int i = 0; i < ARRAY_SIZE(no_bios_machines); i++) {
        g_autofree char *path = g_strdup_printf("/mhi2-au491/no-bios/%s",
                                                no_bios_machines[i]);

        qtest_add_data_func(path, no_bios_machines[i], test_no_bios);
    }

    qtest_add_func("/mhi2-au491/uart/rfr-fifo-off", test_uart_rfr_fifo_off);
    qtest_add_func("/mhi2-au491/uart/rfr-fifo-on", test_uart_rfr_fifo_on);

    qtest_add_func("/mhi2-au491/stage1/loaded", test_stage1_loaded);
    qtest_add_func("/mhi2-au491/stage1/guest-files", test_guest_files);
    qtest_add_func("/mhi2-au491/atags/cmdline", test_atag_cmdline);
    qtest_add_func("/mhi2-au491/car/handoff", test_car_handoff);
    qtest_add_func("/mhi2-au491/pmc/main-reset", test_pmc_main_reset);
    qtest_add_func("/mhi2-au491/host1x/migrate-bounds",
                   test_host1x_migrate_bounds);
    qtest_add_func("/mhi2-au491/host1x/budget-migrate",
                   test_host1x_budget_migrate);
    qtest_add_func("/mhi2-au491/sdmmc/irq-delay-ack",
                   test_sdmmc_irq_delay_ack);
    qtest_add_func("/mhi2-au491/sdmmc/irq-delay-reset",
                   test_sdmmc_irq_delay_reset);
    qtest_add_func("/mhi2-au491/sdmmc/irq-delay-option",
                   test_sdmmc_irq_delay_option);
    qtest_add_func("/mhi2-au491/snor/irq-delay", test_snor_irq_delay);
    qtest_add_func("/mhi2-au491/sdmmc/irq-delay-migrate",
                   test_sdmmc_irq_delay_migrate);
    qtest_add_func("/mhi2-au491/dc/smmu-scanout", test_dc_smmu_scanout);
    qtest_add_func("/mhi2-au491/dc/vflip", test_dc_vflip);
    qtest_add_func("/mhi2-au491/ehci/usb-storage", test_ehci_usb_storage);
    qtest_add_func("/mhi2-au491/ehci/reset", test_ehci_reset);
    qtest_add_func("/mhi2-au491/dc/frame-not-rearmed",
                   test_dc_frame_not_rearmed);
    qtest_add_func("/mhi2-au491/dc/stop-releases-pending",
                   test_dc_stop_releases_pending);
    qtest_add_func("/mhi2-au491/gr2d/copy-smmu-pages",
                   test_gr2d_copy_smmu_pages);
    qtest_add_func("/mhi2-au491/gr2d/copy-fullscreen",
                   test_gr2d_copy_fullscreen);
    qtest_add_func("/mhi2-au491/i2c1/dac", test_i2c1_dac);
    qtest_add_func("/mhi2-au491/i2c1/inic", test_i2c1_inic);
    qtest_add_func("/mhi2-au491/gpio/input-high", test_gpio_input_high);
    qtest_add_func("/mhi2-au491/migration/file", test_migrate_file);
    qtest_add_func("/mhi2-au491/cpus/reset-then-quit", test_reset_then_quit);
    return g_test_run();
}
