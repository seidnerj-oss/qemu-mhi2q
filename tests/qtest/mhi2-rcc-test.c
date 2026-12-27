/*
 * QTest testcases for the MHI2 RCC PCIe endpoint (TI 104c:b800) behind
 * the tegra30-pcie host bridge on mhi2-harman and the apq8064-pcie root
 * complex on mhi2q.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/units.h"

/* ARM "b ." so the CPU idles while the test drives the bridge. */
static const uint32_t spin_image[] = { 0xeafffffe };

typedef struct Fixture {
    QTestState *qts;
    char *image, *iram;
} Fixture;

static void fixture_teardown(Fixture *f)
{
    qtest_quit(f->qts);
    unlink(f->image);
    g_free(f->image);
    if (f->iram) {
        unlink(f->iram);
        g_free(f->iram);
    }
}

/* Endpoint BAR placement used by every test, inside the bridge window. */
#define EP_BAR0         0x30000000u
#define EP_BAR1         0x30004000u
#define EP_BAR2         0x30008000u
#define EP_BAR3         0x3000c000u

/*
 * Tegra: root port 1 (0x1000) secondary bus 1. Before the AFI BAR0 config
 * aperture is programmed, the model decodes the QNX layout at 0x01000000
 * with bus in bits 16..23.
 */
#define T30_PORT1       0x1000
#define T30_CFG(reg)    (0x01010000u + (reg))
#define T30_MSI_STATUS  0x386c
#define T30_MSI_MASK    0x388c
#define T30_INTR_MASK   0x38b4

static void tegra_setup(Fixture *f)
{
    int fd = g_file_open_tmp("rcc-nor-XXXXXX", &f->image, NULL);

    g_assert(fd >= 0);
    g_assert(write(fd, spin_image, sizeof(spin_image)) == sizeof(spin_image));
    g_assert(!ftruncate(fd, 64 * MiB));
    close(fd);
    fd = g_file_open_tmp("rcc-iram-XXXXXX", &f->iram, NULL);
    g_assert(fd >= 0);
    g_assert(!ftruncate(fd, 256 * KiB));
    close(fd);
    f->qts = qtest_initf("-machine mhi2-harman,iram=%s -bios %s",
                         f->iram, f->image);
}

static void tegra_enumerate(Fixture *f)
{
    QTestState *s = f->qts;

    qtest_writel(s, T30_PORT1 + 0x18, 0x00010100); /* secondary = 1 */
    qtest_writel(s, T30_CFG(0x10), EP_BAR0);
    qtest_writel(s, T30_CFG(0x14), EP_BAR1);
    qtest_writel(s, T30_CFG(0x18), EP_BAR2);
    qtest_writel(s, T30_CFG(0x1c), EP_BAR3);
}

static void test_tegra_config(void)
{
    Fixture f;
    QTestState *s;

    tegra_setup(&f);
    s = f.qts;
    /* No secondary bus yet: nothing answers. */
    g_assert_cmphex(qtest_readl(s, T30_CFG(0)), ==, 0xffffffff);
    qtest_writel(s, T30_PORT1 + 0x18, 0x00010100);
    g_assert_cmphex(qtest_readl(s, T30_CFG(0)), ==, 0xb800104c);
    g_assert_cmphex(qtest_readl(s, T30_CFG(8)), ==, 0x02000001);
    g_assert_cmphex(qtest_readl(s, T30_CFG(0x34)), ==, 0x50);
    g_assert_cmphex(qtest_readl(s, T30_CFG(0x50)), ==, 0x00080005);
    /* Only slot 0 exists. */
    g_assert_cmphex(qtest_readl(s, T30_CFG(0x800)), ==, 0xffffffff);
    /* Read-only identity and capability pointer. */
    qtest_writel(s, T30_CFG(0), 0x12345678);
    qtest_writel(s, T30_CFG(0x34), 0x60);
    g_assert_cmphex(qtest_readl(s, T30_CFG(0)), ==, 0xb800104c);
    g_assert_cmphex(qtest_readl(s, T30_CFG(0x34)), ==, 0x50);
    /* BAR sizing: 4 KiB, 16 KiB, 16 KiB, 4 KiB. */
    static const uint32_t sizes[] = {
        0xfffff000, 0xffffc000, 0xffffc000, 0xfffff000,
    };
    for (unsigned i = 0; i < 4; i++) {
        qtest_writel(s, T30_CFG(0x10 + i * 4), 0xffffffff);
        g_assert_cmphex(qtest_readl(s, T30_CFG(0x10 + i * 4)), ==, sizes[i]);
    }
    qtest_writel(s, T30_CFG(0x14), EP_BAR1 | 0x3fff);
    g_assert_cmphex(qtest_readl(s, T30_CFG(0x14)), ==, EP_BAR1);
    /* BAR4/5 and expansion ROM are absent. */
    qtest_writel(s, T30_CFG(0x20), 0xffffffff);
    g_assert_cmphex(qtest_readl(s, T30_CFG(0x20)), ==, 0);
    /* MSI control: only enable and multiple-message enable are writable. */
    qtest_writel(s, T30_CFG(0x50), 0xffffffff);
    g_assert_cmphex(qtest_readl(s, T30_CFG(0x50)), ==, 0x00790005);
    fixture_teardown(&f);
}

static void test_tegra_bars(void)
{
    Fixture f;
    QTestState *s;

    tegra_setup(&f);
    s = f.qts;
    tegra_enumerate(&f);
    g_assert_cmphex(qtest_readl(s, EP_BAR0 + 0x300), ==, 1);
    /* ATA mailbox: ready word and the virtual controller clock. */
    g_assert_cmphex(qtest_readl(s, EP_BAR2), ==, 0x80000001);
    g_assert_cmpuint(qtest_readl(s, EP_BAR2 + 4), ==, 100000000);
    qtest_writel(s, EP_BAR2, 0);           /* read-only header */
    g_assert_cmphex(qtest_readl(s, EP_BAR2), ==, 0x80000001);
    /* Ring publish on the 0xdeadbeef handshake. */
    g_assert_cmphex(qtest_readl(s, EP_BAR1), ==, 0);
    qtest_writel(s, EP_BAR0 + 0x7c, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, EP_BAR1), ==, 1);
    g_assert_cmphex(qtest_readl(s, EP_BAR1 + 0x18), ==, 0x48);
    g_assert_cmphex(qtest_readl(s, EP_BAR1 + 0x1c), ==, 32);
    g_assert_cmphex(qtest_readl(s, EP_BAR1 + 0x30), ==, 0x3c8);
    g_assert_cmphex(qtest_readl(s, EP_BAR1 + 0x44), ==, 31);
    /* BAR3 MOST bank is plain storage until a doorbell. */
    qtest_writel(s, EP_BAR3 + 0x40, 0x1234);
    g_assert_cmphex(qtest_readl(s, EP_BAR3 + 0x40), ==, 0x1234);
    /* Past the last BAR: master abort. */
    g_assert_cmphex(qtest_readl(s, EP_BAR3 + 0x1000), ==, 0xffffffff);
    fixture_teardown(&f);
}

/* Link-up raises the net MSI vector (MSI data) once the guest enables MSI. */
static void test_tegra_msi(void)
{
    Fixture f;
    QTestState *s;

    tegra_setup(&f);
    s = f.qts;
    tegra_enumerate(&f);
    qtest_writel(s, EP_BAR0 + 0x7c, 0xdeadbeef);
    qtest_writel(s, T30_CFG(0x58), 37);    /* vector 37: word 1, bit 5 */
    qtest_writel(s, EP_BAR1 + 4, 2);       /* MMX side up */
    qtest_clock_step(s, 2 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(s, T30_MSI_STATUS + 4), ==, 0);
    qtest_writel(s, T30_CFG(0x50), 0x00010000);
    qtest_writel(s, EP_BAR0 + 0x7c, 0xdeadbeef);
    qtest_writel(s, EP_BAR1 + 4, 2);
    qtest_clock_step(s, 2 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(s, T30_MSI_STATUS + 4), ==, 1u << 5);
    g_assert_cmphex(qtest_readl(s, T30_MSI_STATUS), ==, 0);
    /* Only one link notification per ring publish. */
    qtest_writel(s, T30_MSI_STATUS + 4, 1u << 5);
    qtest_clock_step(s, 2 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(s, T30_MSI_STATUS + 4), ==, 0);
    fixture_teardown(&f);
}

/*
 * APQ8064: DesignWare root complex. Addresses and the iATU layout are the
 * ones QNX pci-asic_AF.so programs.
 */
#define DBI             0x1b500000u
#define ELBI            0x1b502000u
#define AXI_CFG         0x0ff00000u
#define AXI_MEM         0x08100000u
#define DBI_LNKCTL      0x80
#define DBI_MSI_ADDR    0x820
#define DBI_MSI_ENABLE(n)   (0x828 + 12 * (n))
#define DBI_MSI_MASK(n)     (0x82c + 12 * (n))
#define DBI_MSI_STATUS(n)   (0x830 + 12 * (n))
#define DBI_ATU_VIEWPORT 0x900
#define LINK_UP         (1u << 29)
#define APQ_BAR0        0x08100000u
#define APQ_BAR1        0x08104000u
#define APQ_BAR2        0x08108000u
#define APQ_BAR3        0x0810c000u

static void apq_setup(Fixture *f, bool rcc)
{
    int fd = g_file_open_tmp("rcc-ifs-XXXXXX", &f->image, NULL);

    g_assert(fd >= 0);
    g_assert(write(fd, spin_image, sizeof(spin_image)) == sizeof(spin_image));
    close(fd);
    f->iram = NULL;
    f->qts = qtest_initf("-machine mhi2q%s -bios %s",
                         rcc ? ",rcc=on" : "", f->image);
}

static void atu_program(QTestState *s, unsigned region, uint32_t type,
                        uint32_t base, uint32_t limit, uint32_t target)
{
    qtest_writel(s, DBI + DBI_ATU_VIEWPORT, region);
    qtest_writel(s, DBI + 0x904, type);
    qtest_writel(s, DBI + 0x90c, base);
    qtest_writel(s, DBI + 0x910, 0);
    qtest_writel(s, DBI + 0x914, limit);
    qtest_writel(s, DBI + 0x918, target);
    qtest_writel(s, DBI + 0x91c, 0);
    qtest_writel(s, DBI + 0x908, 0x80000000);
}

/* The guest's sequence: link up, then the three outbound regions. */
static void apq_bringup(QTestState *s)
{
    qtest_writel(s, ELBI + 4, qtest_readl(s, ELBI + 4) | 1);
    atu_program(s, 1, 4, AXI_CFG, 0x0fffffff, 0x01000000);
    atu_program(s, 3, 0, AXI_MEM, 0x0fefffff, AXI_MEM);
    atu_program(s, 2, 0, 0x08000000, 0x080fffff, 0x08000000);
}

static void apq_enumerate(QTestState *s)
{
    apq_bringup(s);
    qtest_writel(s, AXI_CFG + 0x10, APQ_BAR0);
    qtest_writel(s, AXI_CFG + 0x14, APQ_BAR1);
    qtest_writel(s, AXI_CFG + 0x18, APQ_BAR2);
    qtest_writel(s, AXI_CFG + 0x1c, APQ_BAR3);
}

static void test_apq_absent(void)
{
    Fixture f;

    apq_setup(&f, false);
    g_assert_cmphex(qtest_readl(f.qts, DBI), ==, 0);
    fixture_teardown(&f);
}

static void test_apq_root_port(void)
{
    Fixture f;
    QTestState *s;

    apq_setup(&f, true);
    s = f.qts;
    g_assert_cmphex(qtest_readl(s, DBI + 0x00), ==, 0x010117cb);
    g_assert_cmphex(qtest_readl(s, DBI + 0x08), ==, 0x06040000);
    g_assert_cmphex(qtest_readl(s, DBI + 0x0c), ==, 0x00010000);
    g_assert_cmphex(qtest_readl(s, DBI + 0x34), ==, 0x70);
    g_assert_cmphex(qtest_readl(s, DBI + 0x70), ==, 0x00420010);
    qtest_writel(s, DBI + 0x00, 0);
    g_assert_cmphex(qtest_readl(s, DBI + 0x00), ==, 0x010117cb);
    /* No BARs on the root port. */
    qtest_writel(s, DBI + 0x10, 0xffffffff);
    g_assert_cmphex(qtest_readl(s, DBI + 0x10), ==, 0);
    /* Plain registers keep what the guest writes. */
    qtest_writel(s, DBI + 0x20, 0x7ff01000);
    g_assert_cmphex(qtest_readl(s, DBI + 0x20), ==, 0x7ff01000);
    qtest_writel(s, 0x1b600000 + 0x34, 0x00181822);
    g_assert_cmphex(qtest_readl(s, 0x1b600000 + 0x34), ==, 0x00181822);
    /* Halfword access to the command register. */
    qtest_writew(s, DBI + 0x04, 0x0006);
    g_assert_cmphex(qtest_readl(s, DBI + 0x04), ==, 0x00100006);
    fixture_teardown(&f);
}

static void test_apq_link(void)
{
    Fixture f;
    QTestState *s;

    apq_setup(&f, true);
    s = f.qts;
    g_assert_cmphex(qtest_readl(s, DBI + DBI_LNKCTL) & LINK_UP, ==, 0);
    /* LNKSTA is read-only; LNKCTL keeps its value. */
    qtest_writel(s, DBI + DBI_LNKCTL, 0xffffffff);
    g_assert_cmphex(qtest_readl(s, DBI + DBI_LNKCTL), ==, 0x0000ffff);
    qtest_writel(s, ELBI + 4, 1);       /* LTSSM_EN */
    g_assert_cmphex(qtest_readl(s, ELBI + 4), ==, 1);
    g_assert_cmphex(qtest_readl(s, DBI + DBI_LNKCTL), ==, 0x2011ffff);
    /* Reset brings the link down again. */
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, DBI + DBI_LNKCTL) & LINK_UP, ==, 0);
    fixture_teardown(&f);
}

static void test_apq_iatu(void)
{
    Fixture f;
    QTestState *s;

    apq_setup(&f, true);
    s = f.qts;
    atu_program(s, 1, 4, AXI_CFG, 0x0fffffff, 0x01000000);
    qtest_writel(s, DBI + DBI_ATU_VIEWPORT, 1);
    g_assert_cmphex(qtest_readl(s, DBI + 0x904), ==, 4);
    g_assert_cmphex(qtest_readl(s, DBI + 0x908), ==, 0x80000000);
    g_assert_cmphex(qtest_readl(s, DBI + 0x90c), ==, AXI_CFG);
    g_assert_cmphex(qtest_readl(s, DBI + 0x914), ==, 0x0fffffff);
    g_assert_cmphex(qtest_readl(s, DBI + 0x918), ==, 0x01000000);
    qtest_writel(s, DBI + DBI_ATU_VIEWPORT, 2);
    g_assert_cmphex(qtest_readl(s, DBI + 0x90c), ==, 0);
    /* Configuration requests abort until the link is up. */
    g_assert_cmphex(qtest_readl(s, AXI_CFG), ==, 0xffffffff);
    qtest_writel(s, ELBI + 4, 1);
    g_assert_cmphex(qtest_readl(s, AXI_CFG), ==, 0xb800104c);
    g_assert_cmphex(qtest_readl(s, AXI_CFG + 0x08), ==, 0x02000001);
    g_assert_cmphex(qtest_readl(s, AXI_CFG + 0x34), ==, 0x50);
    /* Only device 0 function 0 answers on the link. */
    g_assert_cmphex(qtest_readl(s, AXI_CFG + (1u << 19)), ==, 0xffffffff);
    g_assert_cmphex(qtest_readl(s, AXI_CFG + (1u << 16)), ==, 0xffffffff);
    /* Disabling the region removes the window. */
    qtest_writel(s, DBI + DBI_ATU_VIEWPORT, 1);
    qtest_writel(s, DBI + 0x908, 0);
    g_assert_cmphex(qtest_readl(s, AXI_CFG), ==, 0xffffffff);
    /* AXI outside any region: master abort. */
    g_assert_cmphex(qtest_readl(s, 0x0c000000), ==, 0xffffffff);
    fixture_teardown(&f);
}

static void test_apq_bars(void)
{
    Fixture f;
    QTestState *s;

    apq_setup(&f, true);
    s = f.qts;
    apq_bringup(s);
    static const uint32_t sizes[] = {
        0xfffff000, 0xffffc000, 0xffffc000, 0xfffff000,
    };
    for (unsigned i = 0; i < 4; i++) {
        qtest_writel(s, AXI_CFG + 0x10 + i * 4, 0xffffffff);
        g_assert_cmphex(qtest_readl(s, AXI_CFG + 0x10 + i * 4), ==, sizes[i]);
    }
    apq_enumerate(s);
    g_assert_cmphex(qtest_readl(s, AXI_CFG + 0x14), ==, APQ_BAR1);
    g_assert_cmphex(qtest_readl(s, APQ_BAR0 + 0x300), ==, 1);
    g_assert_cmphex(qtest_readl(s, APQ_BAR2), ==, 0x80000001);
    qtest_writel(s, APQ_BAR0 + 0x7c, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, APQ_BAR1), ==, 1);
    g_assert_cmphex(qtest_readl(s, APQ_BAR1 + 0x30), ==, 0x3c8);
    qtest_writel(s, APQ_BAR3 + 0x40, 0x5678);
    g_assert_cmphex(qtest_readl(s, APQ_BAR3 + 0x40), ==, 0x5678);
    /* In a MEM region but outside every BAR. */
    g_assert_cmphex(qtest_readl(s, 0x08200000), ==, 0xffffffff);
    fixture_teardown(&f);
}

/* Endpoint MSI data n sets status bit n; SPI 238 = status & enable & ~mask. */
static void test_apq_msi(void)
{
    Fixture f;
    QTestState *s;

    apq_setup(&f, true);
    s = f.qts;
    qtest_irq_intercept_out_named(s, "/machine/soc/pcie-rc", "sysbus-irq");
    apq_enumerate(s);
    qtest_writel(s, DBI + DBI_MSI_ADDR, 0x8ff00000);
    qtest_writel(s, AXI_CFG + 0x54, 0x8ff00000);
    qtest_writel(s, AXI_CFG + 0x58, 37);
    qtest_writel(s, AXI_CFG + 0x50, 0x00010000);
    qtest_writel(s, DBI + DBI_MSI_ENABLE(1), 1u << 5);
    qtest_writel(s, DBI + DBI_MSI_MASK(1), 0);
    g_assert_cmphex(qtest_readl(s, DBI + DBI_MSI_ENABLE(1)), ==, 1u << 5);
    g_assert(!qtest_get_irq(s, 0));
    qtest_writel(s, APQ_BAR0 + 0x7c, 0xdeadbeef);
    qtest_writel(s, APQ_BAR1 + 4, 2);
    qtest_clock_step(s, 2 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(s, DBI + DBI_MSI_STATUS(1)), ==, 1u << 5);
    g_assert_cmphex(qtest_readl(s, DBI + DBI_MSI_STATUS(0)), ==, 0);
    g_assert(qtest_get_irq(s, 0));
    qtest_writel(s, DBI + DBI_MSI_MASK(1), 1u << 5);
    g_assert(!qtest_get_irq(s, 0));
    qtest_writel(s, DBI + DBI_MSI_MASK(1), 0);
    g_assert(qtest_get_irq(s, 0));
    qtest_writel(s, DBI + DBI_MSI_ENABLE(1), 0);
    g_assert(!qtest_get_irq(s, 0));
    qtest_writel(s, DBI + DBI_MSI_ENABLE(1), 1u << 5);
    g_assert(qtest_get_irq(s, 0));
    /* Status is write-one-to-clear. */
    qtest_writel(s, DBI + DBI_MSI_STATUS(1), 1u << 4);
    g_assert_cmphex(qtest_readl(s, DBI + DBI_MSI_STATUS(1)), ==, 1u << 5);
    qtest_writel(s, DBI + DBI_MSI_STATUS(1), 1u << 5);
    g_assert_cmphex(qtest_readl(s, DBI + DBI_MSI_STATUS(1)), ==, 0);
    g_assert(!qtest_get_irq(s, 0));
    fixture_teardown(&f);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_machine("mhi2-harman")) {
        qtest_add_func("/mhi2-rcc/tegra/config", test_tegra_config);
        qtest_add_func("/mhi2-rcc/tegra/bars", test_tegra_bars);
        qtest_add_func("/mhi2-rcc/tegra/msi", test_tegra_msi);
    }
    if (qtest_has_machine("mhi2q")) {
        qtest_add_func("/mhi2-rcc/apq8064/absent", test_apq_absent);
        qtest_add_func("/mhi2-rcc/apq8064/root-port", test_apq_root_port);
        qtest_add_func("/mhi2-rcc/apq8064/link", test_apq_link);
        qtest_add_func("/mhi2-rcc/apq8064/iatu", test_apq_iatu);
        qtest_add_func("/mhi2-rcc/apq8064/bars", test_apq_bars);
        qtest_add_func("/mhi2-rcc/apq8064/msi", test_apq_msi);
    }
    return g_test_run();
}
