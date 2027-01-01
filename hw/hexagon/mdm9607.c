/*
 * Hexagon v55 modem subsystem of the MDM9x07 family.
 *
 * Models the modem DSP on its own: the application processor, the radio and
 * the other bus masters are absent.  Every device that is not modeled is
 * covered by one catch-all region that returns the last value written, or the
 * reset value (zero unless listed in stub_resets).  "-d unimp" lists what the
 * guest asks for there.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "elf.h"
#include "hw/block/qcom_qpic_nand.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/hexagon/hex-subsys.h"
#include "hw/hexagon/hexagon.h"
#include "hw/misc/qcom-crypto.h"
#include "hw/misc/qcom-proc-link.h"
#include "hw/misc/qcom-smd-peer.h"
#include "hw/misc/qcom-smem.h"
#include "hw/misc/qcom-spmi-pmic-arb.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "qemu/timer.h"
#include "system/reset.h"
#include "system/system.h"

#include "machine_cfg_v55_mdm9607.h.inc"

#define TYPE_MDM9607_MACHINE MACHINE_TYPE_NAME("mdm9607-modem")
OBJECT_DECLARE_SIMPLE_TYPE(Mdm9607MachineState, MDM9607_MACHINE)

/* Hardware threads: fixed, the guest kernel is configured for this number. */
#define MDM9607_THREADS 3
/* At most this many channels can be connected to serial ports. */
#define MDM9607_SMD_PEERS 8

struct Mdm9607MachineState {
    HexagonCommonMachineState parent_obj;

    MemoryRegion tcm;
    MemoryRegion prng;
    MemoryRegion ipc;
    qemu_irq rpm_doorbell;
    char *smd_channels;         /* to connect to serial ports, or NULL */
    qemu_irq apps_doorbell[MDM9607_SMD_PEERS]; /* of the peers on them */
    char *link_chardev;         /* to the application processor, or NULL */
    char *link_control;
    DeviceState *link;
    MemoryRegion stub;
    GHashTable *stub_words;
    qemu_irq radio_irq;
    QEMUTimer *radio_timer;
    QcomQpicNandState *nand;
};

/* Random number generator */
#define PRNG_BASE               0x00022000
#define PRNG_SIZE               0x200
#define PRNG_DATA_OUT           0x0
#define PRNG_STATUS             0x4
#define PRNG_STATUS_DATA_AVAIL  1

static uint64_t prng_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t val = 0;

    switch (addr) {
    case PRNG_DATA_OUT:
        qemu_guest_getrandom_nofail(&val, sizeof(val));
        break;
    case PRNG_STATUS:
        val = PRNG_STATUS_DATA_AVAIL;
        break;
    }
    return val;
}

static void prng_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    /* Configuration only: the generator is always on. */
}

static const MemoryRegionOps prng_ops = {
    .read = prng_read,
    .write = prng_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

/* PMIC bus controller */
#define SPMI_CORE_BASE          0x0200f000
#define SPMI_CHNLS_BASE         0x02400000
#define SPMI_OBSRVR_BASE        0x02c00000
#define SPMI_INTR_BASE          0x03800000
#define SPMI_CNFG_BASE          0x0200a000
#define SPMI_L2VIC_IRQ          75
#define SPMI_EE_MODEM           2

/* NAND flash: the controller and its DMA engine */
#define NAND_BASE               0x079b0000
#define NAND_BAM_BASE           0x07984000
#define NAND_BAM_PIPES          7
#define NAND_BAM_EE_MODEM       1
#define NAND_BAM_FIRST_PIPE     3 /* of the modem */
#define NAND_BAM_L2VIC_IRQ      77
/* An ordinary ONFI chip.  Guests read its geometry from it. */
#define NAND_CHIP_ID            0x2690ac2c
#define NAND_PAGE_SIZE          4096
#define NAND_SPARE_SIZE         256
#define NAND_PAGES_PER_BLOCK    64

/* The crypto engine of the modem and its DMA engine */
#define CRYPTO_BASE             0x041fa000
#define CRYPTO_BAM_BASE         0x041c4000
#define CRYPTO_BAM_PIPES        8
#define CRYPTO_BAM_L2VIC_IRQ    74

/* Execution environments in bits 11:8, and command descriptors */
#define BAM_REVISION            (BIT(23) | 4 << 8 | 0x25)

/* Catch-all for devices that are not modeled */
typedef struct StubWord {
    uint32_t val;
    uint32_t reads;
    uint32_t writes;
} StubWord;

/* Registers that do not read as zero after reset */
static const struct {
    uint32_t addr;
    uint32_t val;
} stub_resets[] = {
    { 0x0194d000, 0x20090000 }, /* TCSR chip version: selects driver tables */
    /*
     * The PLL of the DSP: on and locked.  Guests change its frequency without
     * turning it on, so whoever starts the DSP must have done that.
     */
    { 0x04080200, 0x80000007 },
    /*
     * The bus clock of the modem's registers: the 19.2 MHz crystal, undivided.
     * This is an assumption.  Guests accept this setting and two faster ones,
     * and then set the clock themselves.
     */
    { 0x0418110c, 0x00000001 },
    /*
     * The power sequencer (SAW2) of the DSP: bits 31:24 hold the number of
     * words in its sequence memory.  32 is an assumption.  Guests only check
     * that their sequence fits.
     */
    { 0x04130004, 0x20000000 },
    { 0x042f801c, 0x00000001 }, /* the satellite positioning block is off */
    { 0x042f8000, 0x02000000 }, /* and the clock that it can stop runs */
};

/*
 * Mode registers of PLLs.  They take new settings at once, and lock as soon as
 * they are out of bypass and reset.  See the "alpha PLL" clocks of Linux.
 */
static const uint32_t stub_plls[] = {
    0x04080200, /* the PLL of the DSP */
};
#define PLL_BYPASSNL            BIT(1)
#define PLL_RESET_N             BIT(2)
#define PLL_UPDATE              BIT(22)
#define PLL_LOCK_DET            BIT(31)

/* The same for an older kind, which has its lock bit in a status register */
static const uint32_t stub_old_plls[] = {
    0x04181020, /* the first PLL of the modem */
};
#define OLD_PLL_STATUS          0x1c
#define OLD_PLL_LOCK            BIT(16)

static bool pll_is_on(uint32_t mode)
{
    const uint32_t on = PLL_BYPASSNL | PLL_RESET_N;

    return (mode & on) == on;
}

/*
 * A switch of a modem block: bit 0 turns it on, and bit 16 reports that it is.
 * Guests wait for the report and stop without it.
 */
#define SWITCH_REG              0x0418009c
#define SWITCH_ON               BIT(0)
#define SWITCH_IS_ON_SHIFT      16

/*
 * The power switch of the satellite positioning block.  Bit 0 turns the power
 * off, bit 31 reports that it is on, and bits 30:27 hold the state of the
 * switch.  See the "gdsc" power domains of Linux.  The state number for "on"
 * is an assumption: guests wait for this one.
 */
#define GDSC_REG                0x042f801c
#define GDSC_OFF                BIT(0)
#define GDSC_STATUS_SHIFT       27
#define GDSC_STATUS_LENGTH      5
#define GDSC_STATUS_ON          (1 << 4 | 4)

/*
 * The clock control of the same block.  Bit 3 stops a clock, and bit 25
 * reports that it runs.  Guests wait for the report after each change.
 */
#define GNSS_CLOCK              0x042f8000
#define GNSS_CLOCK_STOP_SHIFT   3
#define GNSS_CLOCK_RUNS_SHIFT   25

/*
 * The power control of the DSP's coprocessor, which is not modeled.  Bit 24
 * turns it on.  Guests then wait until bits 1:0 of the status are not zero,
 * and after turning it off until they are.  The value 1 is an assumption.
 */
#define COPROC_POWER            0x040800f0
#define COPROC_POWER_ON_SHIFT   24
#define COPROC_STATUS           0x040800f4
#define COPROC_STATUS_ON        1

/*
 * Command registers of root clock generators, in ascending order.  They take a
 * new configuration at once.  See the "rcg2" clocks of Linux.
 */
static const uint32_t stub_rcgs[] = {
    0x0180100c, 0x0180200c, 0x01802024, 0x01802044, 0x01803000, 0x01803014,
    0x01803034, 0x01804000, 0x01804024, 0x01804044, 0x01805000, 0x01805024,
    0x01805044, 0x01806000, 0x01806024, 0x01806044, 0x01807000, 0x01807024,
    0x01807044, 0x01808004, 0x01809004, 0x0180a004, 0x01816004, 0x0181a034,
    0x0181c010, 0x0181c034, 0x0181c054, 0x0181c06c, 0x0181c084, 0x0181c0d8,
    0x0181c0f0, 0x0181c108, 0x0181c120, 0x0182e004, 0x0182e024, 0x0183d000,
    0x0183d018, 0x0183d030, 0x01841010, 0x01842004, 0x01843004, 0x01844010,
    0x01846000, 0x04080028, 0x04181108, 0x04181118, 0x04181150, 0x04181164,
    0x04181214,
};
#define RCG_UPDATE              BIT(0)

/*
 * Clock branches.  Bit 0 turns one on, and bit 31 reports that it is off.  See
 * the "branch" clocks of Linux.
 */
#define CLK_BRANCH_FIRST        0x0418107c
#define CLK_BRANCH_LAST         0x04181088
#define CLK_BRANCH_ON           BIT(0)
#define CLK_BRANCH_IS_OFF       BIT(31)

static bool is_clk_branch(uint32_t addr)
{
    return addr >= CLK_BRANCH_FIRST && addr <= CLK_BRANCH_LAST;
}

static int compare_addr(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

    return x < y ? -1 : x > y;
}

/* @addr is word aligned: accesses of every size share one register */
static StubWord *stub_word(Mdm9607MachineState *mms, hwaddr addr)
{
    gpointer key = GUINT_TO_POINTER((guint)addr);
    StubWord *w = g_hash_table_lookup(mms->stub_words, key);

    if (!w) {
        w = g_new0(StubWord, 1);
        for (int i = 0; i < ARRAY_SIZE(stub_resets); i++) {
            if (stub_resets[i].addr == addr) {
                w->val = stub_resets[i].val;
            }
        }
        if (is_clk_branch(addr)) {
            w->val = CLK_BRANCH_IS_OFF;
        }
        g_hash_table_insert(mms->stub_words, key, w);
    }
    return w;
}

/* Log when a count reaches a power of two, so a polling loop stays short. */
static void stub_log(const char *dir, hwaddr addr, uint32_t val, uint32_t count)
{
    if (is_power_of_2(count)) {
        qemu_log_mask(LOG_UNIMP, "mdm9607: %s 0x%08" HWADDR_PRIx
                      " value 0x%08" PRIx32 " count %" PRIu32
                      " cpu %d pc 0x%08" PRIx32 "\n", dir, addr, val, count,
                      current_cpu ? current_cpu->cpu_index : -1,
                      current_cpu ? cpu_env(current_cpu)->gpr[HEX_REG_PC] : 0);
    }
}

/*
 * The radio control processor: a small Arm core for which the modem loads a
 * program.  The two share a mailbox in the memory of that program and signal
 * each other through RADIO_SIGNAL.  The processor is not emulated.  It reports
 * that it has started and acknowledges what the modem turns on, but it runs no
 * radio commands.
 */
#define RADIO_FLAGS             0x0430ffc0
#define RADIO_FLAG_LOADED       BIT(0)
#define RADIO_FLAG_READY        BIT(1)
#define RADIO_REQUEST           0x0430ffc4
#define RADIO_ACK               0x0430ffc8
#define RADIO_SIGNAL            0x0431fc08
#define RADIO_SIGNAL_MAILBOX    BIT(0)
#define RADIO_L2VIC_IRQ         27
#define RADIO_DELAY_NS          (100 * SCALE_US)

static void radio_run(void *opaque)
{
    Mdm9607MachineState *mms = opaque;
    StubWord *flags = stub_word(mms, RADIO_FLAGS);

    if (flags->val & RADIO_FLAG_LOADED) {
        flags->val |= RADIO_FLAG_READY;
        stub_word(mms, RADIO_ACK)->val = stub_word(mms, RADIO_REQUEST)->val;
        qemu_log_mask(LOG_UNIMP, "mdm9607: radio processor: on 0x%" PRIx32
                      "\n", stub_word(mms, RADIO_ACK)->val);
        qemu_irq_pulse(mms->radio_irq);
    }
}

static uint64_t stub_read(void *opaque, hwaddr addr, unsigned size)
{
    StubWord *w = stub_word(opaque, QEMU_ALIGN_DOWN(addr, 4));
    uint32_t val = extract32(w->val, (addr & 3) * 8, size * 8);

    stub_log("read ", addr, val, ++w->reads);
    return val;
}

static void stub_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Mdm9607MachineState *mms = opaque;
    uint32_t reg = QEMU_ALIGN_DOWN(addr, 4);
    StubWord *w = stub_word(opaque, reg);

    w->val = deposit32(w->val, (addr & 3) * 8, size * 8, val);
    for (int i = 0; i < ARRAY_SIZE(stub_plls); i++) {
        if (stub_plls[i] == reg) {
            w->val &= ~(PLL_UPDATE | PLL_LOCK_DET);
            w->val |= pll_is_on(w->val) ? PLL_LOCK_DET : 0;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(stub_old_plls); i++) {
        if (stub_old_plls[i] == reg) {
            stub_word(opaque, reg + OLD_PLL_STATUS)->val =
                pll_is_on(w->val) ? OLD_PLL_LOCK : 0;
        }
    }
    if (is_clk_branch(reg)) {
        w->val &= ~CLK_BRANCH_IS_OFF;
        w->val |= w->val & CLK_BRANCH_ON ? 0 : CLK_BRANCH_IS_OFF;
    }
    if (reg == SWITCH_REG) {
        w->val = deposit32(w->val, SWITCH_IS_ON_SHIFT, 1,
                           !!(w->val & SWITCH_ON));
    }
    if (reg == GDSC_REG) {
        w->val = deposit32(w->val, GDSC_STATUS_SHIFT, GDSC_STATUS_LENGTH,
                           w->val & GDSC_OFF ? 0 : GDSC_STATUS_ON);
    }
    if (reg == GNSS_CLOCK) {
        w->val = deposit32(w->val, GNSS_CLOCK_RUNS_SHIFT, 1,
                           !extract32(w->val, GNSS_CLOCK_STOP_SHIFT, 1));
    }
    if (reg == COPROC_POWER) {
        stub_word(opaque, COPROC_STATUS)->val =
            extract32(w->val, COPROC_POWER_ON_SHIFT, 1) ? COPROC_STATUS_ON : 0;
    }
    if (reg == RADIO_FLAGS ||
        (reg == RADIO_SIGNAL && (val & RADIO_SIGNAL_MAILBOX))) {
        timer_mod(mms->radio_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + RADIO_DELAY_NS);
    }
    if (bsearch(&reg, stub_rcgs, ARRAY_SIZE(stub_rcgs), sizeof(reg),
                compare_addr)) {
        w->val &= ~RCG_UPDATE;
    }
    stub_log("write", addr, val, ++w->writes);
}

static const MemoryRegionOps stub_ops = {
    .read = stub_read,
    .write = stub_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

#define SMEM_BASE               0x87d00000
#define SMEM_SIZE               0x00100000
#define SMEM_INFO_REG           0x0193d000

/* The processor-to-processor interrupt register: one bit for each receiver */
#define IPC_BASE                0x04105000
#define IPC_SIZE                0x4
#define IPC_RPM                 BIT(0)
#define IPC_APPS_SMD            BIT(4)
#define RPM_L2VIC_IRQ           32
#define APPS_SMD_L2VIC_IRQ      36
/*
 * The lines of the link begin at the two SMD numbers above and follow in its
 * order.  The bit for SMSM is an assumption.
 */
#define IPC_APPS_SHIFT          4

#define HW_LOCKS_BASE           0x01905000

static uint64_t ipc_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void ipc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Mdm9607MachineState *mms = opaque;

    if (val & IPC_RPM) {
        qemu_irq_pulse(mms->rpm_doorbell);
        val &= ~IPC_RPM;
    }
    if (mms->apps_doorbell[0] && (val & IPC_APPS_SMD)) {
        for (int i = 0; i < MDM9607_SMD_PEERS; i++) {
            qemu_irq_pulse(mms->apps_doorbell[i]);
        }
        val &= ~IPC_APPS_SMD;
    }
    for (int i = 0; mms->link && i < QCOM_PROC_LINK_LINES; i++) {
        if (val & BIT(IPC_APPS_SHIFT + i)) {
            qemu_irq_pulse(qdev_get_gpio_in(mms->link, i));
            val &= ~BIT(IPC_APPS_SHIFT + i);
        }
    }
    if (val) {
        qemu_log_mask(LOG_UNIMP, "mdm9607: interrupt to other processors: 0x%"
                      PRIx64 "\n", val);
    }
}

static const MemoryRegionOps ipc_ops = {
    .read = ipc_read,
    .write = ipc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void mdm9607_init_smem(Mdm9607MachineState *mms)
{
    uint8_t partitions[QCOM_QPIC_NAND_PARTITIONS_SIZE];
    const QcomSmemItem items[] = {
        { QCOM_SMEM_ITEM_PARTITIONS, partitions, sizeof(partitions) },
    };
    bool found = qcom_qpic_nand_find_partitions(mms->nand, partitions);

    stub_word(mms, SMEM_INFO_REG)->val =
        qcom_smem_init(SMEM_BASE, SMEM_SIZE, items,
                       found ? ARRAY_SIZE(items) : 0);
}

static void mdm9607_cpu_reset(void *opaque)
{
    cpu_reset(CPU(opaque));
}

static uint32_t mdm9607_load_image(MachineState *ms)
{
    uint64_t entry;

    if (load_elf_ram_sym(ms->kernel_filename, NULL, NULL, NULL, &entry, NULL,
                         NULL, NULL, 0, EM_HEXAGON, 0, 0,
                         &address_space_memory, false, NULL) <= 0) {
        error_report("could not load ELF image '%s'", ms->kernel_filename);
        exit(EXIT_FAILURE);
    }
    return entry;
}

/* Both BAMs are of one kind.  @enabled: another processor has turned it on. */
static DeviceState *mdm9607_create_bam(HexagonCommonMachineState *hms,
                                       hwaddr base, int irq, uint32_t pipes,
                                       uint8_t ee, bool enabled)
{
    DeviceState *bam = qdev_new(TYPE_QCOM_BAM);

    qdev_prop_set_uint32(bam, "num-pipes", pipes);
    qdev_prop_set_bit(bam, "layout-v1-7", true);
    qdev_prop_set_bit(bam, "enabled", enabled);
    qdev_prop_set_uint32(bam, "revision", BAM_REVISION);
    qdev_prop_set_uint8(bam, "ee", ee);
    object_property_set_link(OBJECT(bam), "memory", OBJECT(get_system_memory()),
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(bam), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(bam), 0, base);
    sysbus_connect_irq(SYS_BUS_DEVICE(bam), 0,
                       qdev_get_gpio_in(hms->l2vic, irq));
    return bam;
}

static void mdm9607_init_crypto(HexagonCommonMachineState *hms)
{
    DeviceState *bam = mdm9607_create_bam(hms, CRYPTO_BAM_BASE,
                                          CRYPTO_BAM_L2VIC_IRQ,
                                          CRYPTO_BAM_PIPES, 0, false);
    DeviceState *crypto = qdev_new(TYPE_QCOM_CRYPTO);

    object_property_set_link(OBJECT(crypto), "bam", OBJECT(bam), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(crypto), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(crypto), 0, CRYPTO_BASE);
}

static void mdm9607_init_nand(Mdm9607MachineState *mms)
{
    HexagonCommonMachineState *hms = HEXAGON_COMMON_MACHINE(mms);
    DriveInfo *dinfo = drive_get(IF_MTD, 0, 0);
    DeviceState *bam = mdm9607_create_bam(hms, NAND_BAM_BASE,
                                          NAND_BAM_L2VIC_IRQ, NAND_BAM_PIPES,
                                          NAND_BAM_EE_MODEM, true);
    DeviceState *nand = qdev_new(TYPE_QCOM_QPIC_NAND);

    object_property_set_link(OBJECT(nand), "bam", OBJECT(bam), &error_fatal);
    qdev_prop_set_uint8(nand, "first-pipe", NAND_BAM_FIRST_PIPE);
    qdev_prop_set_uint32(nand, "chip-id", NAND_CHIP_ID);
    qdev_prop_set_uint32(nand, "page-size", NAND_PAGE_SIZE);
    qdev_prop_set_uint32(nand, "spare-size", NAND_SPARE_SIZE);
    qdev_prop_set_uint32(nand, "pages-per-block", NAND_PAGES_PER_BLOCK);
    if (dinfo) {
        qdev_prop_set_drive_err(nand, "drive", blk_by_legacy_dinfo(dinfo),
                                &error_fatal);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(nand), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(nand), 0, NAND_BASE);
    mms->nand = QCOM_QPIC_NAND(nand);
}

/* Connect channels to the application processor to the serial ports. */
static void mdm9607_init_smd_peers(Mdm9607MachineState *mms)
{
    HexagonCommonMachineState *hms = HEXAGON_COMMON_MACHINE(mms);
    g_auto(GStrv) names = g_strsplit(mms->smd_channels, ":", -1);

    if (g_strv_length(names) > MDM9607_SMD_PEERS) {
        error_report("smd-channels: at most %d channels", MDM9607_SMD_PEERS);
        exit(EXIT_FAILURE);
    }
    for (int i = 0; names[i]; i++) {
        DeviceState *peer = qdev_new(TYPE_QCOM_SMD_PEER);

        qdev_prop_set_uint64(peer, "smem-base", SMEM_BASE);
        qdev_prop_set_string(peer, "channel", names[i]);
        qdev_prop_set_chr(peer, "chardev", serial_hd(i));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(peer), &error_fatal);
        sysbus_connect_irq(SYS_BUS_DEVICE(peer), 0,
                           qdev_get_gpio_in(hms->l2vic, APPS_SMD_L2VIC_IRQ));
        mms->apps_doorbell[i] = qdev_get_gpio_in(peer, 0);
    }
}

static void mdm9607_run_cpu(CPUState *cs, run_on_cpu_data data)
{
    Mdm9607MachineState *mms = data.host_ptr;

    if (!MACHINE(mms)->kernel_filename) {
        cpu_set_pc(cs, qcom_proc_link_entry(mms->link));
    }
    cs->halted = 0;
}

/*
 * The application processor has prepared the shared memory and, if there is no
 * kernel option, loaded the program of the modem.
 */
static void mdm9607_start(void *opaque, int n, int level)
{
    if (level) {
        async_run_on_cpu(first_cpu, mdm9607_run_cpu, RUN_ON_CPU_HOST_PTR(opaque));
    }
}

static void mdm9607_init_link(Mdm9607MachineState *mms)
{
    HexagonCommonMachineState *hms = HEXAGON_COMMON_MACHINE(mms);

    if (mms->smd_channels) {
        error_report("smd-channels stands in for the processor that the link "
                     "connects");
        exit(EXIT_FAILURE);
    }
    mms->link = qcom_proc_link_create(MACHINE(mms), mms->link_chardev,
                                      mms->link_control, false,
                                      !MACHINE(mms)->kernel_filename,
                                      HW_LOCKS_BASE);
    for (int i = 0; i < QCOM_PROC_LINK_LINES; i++) {
        qdev_connect_gpio_out_named(mms->link, "interrupt", i,
                                    qdev_get_gpio_in(hms->l2vic,
                                                     APPS_SMD_L2VIC_IRQ + i));
    }
    qdev_connect_gpio_out_named(mms->link, "start", 0,
                                qemu_allocate_irq(mdm9607_start, mms, 0));
    stub_word(mms, SMEM_INFO_REG)->val = qcom_smem_info_addr(SMEM_BASE,
                                                             SMEM_SIZE);
}

static void mdm9607_init(MachineState *ms)
{
    Mdm9607MachineState *mms = MDM9607_MACHINE(ms);
    HexagonCommonMachineState *hms = HEXAGON_COMMON_MACHINE(ms);
    const struct hexagon_machine_config *cfg = &v55_mdm9607;
    HexagonCPU *cpus[MDM9607_THREADS];
    DeviceState *rpm;
    SysBusDevice *spmi;

    /*
     * The exact revision of this core is not documented; guests that check it
     * accept this one.
     */
    hex_subsys_create(hms, cfg, v56_rev);

    memory_region_init_ram(&mms->tcm, NULL, "tcm.ram", cfg->l2tcm_size,
                           &error_fatal);
    memory_region_add_subregion(get_system_memory(),
                                (hwaddr)cfg->cfgtable.l2tcm_base << 16,
                                &mms->tcm);

    mms->stub_words = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    mms->radio_irq = qdev_get_gpio_in(hms->l2vic, RADIO_L2VIC_IRQ);
    mms->radio_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, radio_run, mms);
    memory_region_init_io(&mms->stub, OBJECT(ms), &stub_ops, mms,
                          "mdm9607.stub", 4 * GiB);
    memory_region_add_subregion_overlap(get_system_memory(), 0, &mms->stub,
                                        -1000);
    memory_region_init_io(&mms->prng, OBJECT(ms), &prng_ops, mms,
                          "mdm9607.prng", PRNG_SIZE);
    memory_region_add_subregion(get_system_memory(), PRNG_BASE, &mms->prng);

    rpm = qdev_new(TYPE_QCOM_SMD_RPM);
    qdev_prop_set_uint64(rpm, "smem-base", SMEM_BASE);
    qdev_prop_set_uint32(rpm, "edge", QCOM_SMD_EDGE_MODEM_RPM);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(rpm), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(rpm), 0,
                       qdev_get_gpio_in(hms->l2vic, RPM_L2VIC_IRQ));
    mms->rpm_doorbell = qdev_get_gpio_in(rpm, 0);
    memory_region_init_io(&mms->ipc, OBJECT(ms), &ipc_ops, mms,
                          "mdm9607.ipc", IPC_SIZE);
    memory_region_add_subregion(get_system_memory(), IPC_BASE, &mms->ipc);

    spmi = SYS_BUS_DEVICE(qdev_new(TYPE_QCOM_SPMI_PMIC_ARB));
    qdev_prop_set_uint8(DEVICE(spmi), "owner", SPMI_EE_MODEM);
    sysbus_realize_and_unref(spmi, &error_fatal);
    sysbus_mmio_map(spmi, 0, SPMI_CORE_BASE);
    sysbus_mmio_map(spmi, 1, SPMI_CHNLS_BASE);
    sysbus_mmio_map(spmi, 2, SPMI_OBSRVR_BASE);
    sysbus_mmio_map(spmi, 3, SPMI_INTR_BASE);
    sysbus_mmio_map(spmi, 4, SPMI_CNFG_BASE);
    sysbus_connect_irq(spmi, 0, qdev_get_gpio_in(hms->l2vic, SPMI_L2VIC_IRQ));
    mdm9607_init_nand(mms);
    mdm9607_init_crypto(hms);
    if (mms->smd_channels) {
        mdm9607_init_smd_peers(mms);
    }
    if (mms->link_chardev || mms->link_control) {
        mdm9607_init_link(mms);
    }

    for (int i = 0; i < MDM9607_THREADS; i++) {
        cpus[i] = HEXAGON_CPU(object_new(ms->cpu_type));
        qemu_register_reset(mdm9607_cpu_reset, cpus[i]);
        qdev_prop_set_uint32(DEVICE(cpus[i]), "htid", i);
        qdev_prop_set_bit(DEVICE(cpus[i]), "start-powered-off",
                          i != 0 || mms->link);
        if (i == 0 && ms->kernel_filename) {
            qdev_prop_set_uint32(DEVICE(cpus[i]), "exec-start-addr",
                                 mdm9607_load_image(ms));
        }
        hex_subsys_add_cpu(hms, DEVICE(cpus[i]));
    }
    if (ms->kernel_filename && !mms->link) {
        mdm9607_init_smem(mms);
    }
    hex_subsys_realize_cluster(hms);
    for (int i = 0; i < MDM9607_THREADS; i++) {
        hex_subsys_realize_cpu(hms, DEVICE(cpus[i]), i == 0);
    }
}

static char *mdm9607_get_smd_channels(Object *obj, Error **errp)
{
    return g_strdup(MDM9607_MACHINE(obj)->smd_channels);
}

static void mdm9607_set_smd_channels(Object *obj, const char *value,
                                     Error **errp)
{
    Mdm9607MachineState *mms = MDM9607_MACHINE(obj);

    g_free(mms->smd_channels);
    mms->smd_channels = g_strdup(value);
}

static char *mdm9607_get_link_chardev(Object *obj, Error **errp)
{
    return g_strdup(MDM9607_MACHINE(obj)->link_chardev);
}

static void mdm9607_set_link_chardev(Object *obj, const char *value,
                                     Error **errp)
{
    Mdm9607MachineState *s = MDM9607_MACHINE(obj);

    g_free(s->link_chardev);
    s->link_chardev = g_strdup(value);
}

static char *mdm9607_get_link_control(Object *obj, Error **errp)
{
    return g_strdup(MDM9607_MACHINE(obj)->link_control);
}

static void mdm9607_set_link_control(Object *obj, const char *value,
                                     Error **errp)
{
    Mdm9607MachineState *s = MDM9607_MACHINE(obj);

    g_free(s->link_control);
    s->link_control = g_strdup(value);
}

static void mdm9607_finalize(Object *obj)
{
    g_free(MDM9607_MACHINE(obj)->link_chardev);
    g_free(MDM9607_MACHINE(obj)->link_control);
    g_free(MDM9607_MACHINE(obj)->smd_channels);
}

static void mdm9607_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "MDM9x07 modem DSP (Hexagon v55)";
    mc->init = mdm9607_init;
    mc->default_cpu_type = TYPE_HEXAGON_CPU_V55;
    mc->default_ram_size = 256 * MiB;
    mc->default_ram_id = "mdm9607.ram";
    mc->min_cpus = MDM9607_THREADS;
    mc->max_cpus = MDM9607_THREADS;
    mc->default_cpus = MDM9607_THREADS;
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_serial = 1;          /* by default */

    object_class_property_add_str(oc, "smd-channels",
                                  mdm9607_get_smd_channels,
                                  mdm9607_set_smd_channels);
    object_class_property_set_description(oc, "smd-channels",
        "Shared memory channels to connect to the serial ports, separated by ':'");
    object_class_property_add_str(oc, "link-chardev",
                                  mdm9607_get_link_chardev,
                                  mdm9607_set_link_chardev);
    object_class_property_set_description(oc, "link-chardev",
        "Character device that connects this machine to the application processor's");
    object_class_property_add_str(oc, "link-control",
                                  mdm9607_get_link_control,
                                  mdm9607_set_link_control);
    object_class_property_set_description(oc, "link-control",
        "Shared memory backend for the state of the link");
}

static const TypeInfo mdm9607_types[] = {
    {
        .name = TYPE_MDM9607_MACHINE,
        .parent = TYPE_HEXAGON_COMMON_MACHINE,
        .instance_size = sizeof(Mdm9607MachineState),
        .instance_finalize = mdm9607_finalize,
        .class_init = mdm9607_class_init,
    },
};

DEFINE_TYPES(mdm9607_types)
