/*
 * MDM9x07 application processor: one Cortex-A7 that runs Linux.
 *
 * The modem DSP of the same chip is the "mdm9607-modem" machine of
 * qemu-system-hexagon.  Addresses and interrupts are those of the device tree
 * of the chip in Linux ("qcom,mdm9607").
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <zlib.h>
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "hw/arm/boot.h"
#include "hw/block/qcom_qpic_nand.h"
#include "hw/char/msm_uart_dm.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/dma/qcom_bam.h"
#include "hw/intc/arm_gic.h"
#include "hw/misc/qcom-mss-loader.h"
#include "hw/misc/qcom-proc-link.h"
#include "hw/misc/qcom-smem.h"
#include "hw/misc/qcom-spmi-pmic-arb.h"
#include "hw/misc/qcom_scm.h"
#include "hw/timer/qct-qtimer.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "target/arm/gtimer.h"

#define TYPE_MDM9607_LINUX_MACHINE MACHINE_TYPE_NAME("mdm9607-linux")
OBJECT_DECLARE_SIMPLE_TYPE(Mdm9607LinuxState, MDM9607_LINUX_MACHINE)

struct Mdm9607LinuxState {
    MachineState parent_obj;

    ARMCPU *cpu;
    DeviceState *gic;
    qemu_irq rpm_doorbell;
    char *link_chardev;         /* to the modem, or NULL */
    char *link_control;
    DeviceState *link;
    MemoryRegion imem;
    MemoryRegion msg_ram;
    MemoryRegion ipc;
    MemoryRegion stub;
    GHashTable *stub_words;
    struct arm_boot_info boot_info;
};

#define RAM_BASE                0x80000000
#define RAM_SIZE                (256 * MiB)
/* Memory that Linux leaves to the secure world, which is not emulated */
#define SECURE_RAM_BASE         0x87c00000
#define SMEM_BASE               0x87d00000
#define SMEM_SIZE               0x00100000
#define SMEM_INFO_REG           0x0193d000

#define MSG_RAM_BASE            0x00060000
#define MSG_RAM_SIZE            0x8000
#define IMEM_BASE               0x08600000
#define IMEM_SIZE               0x1000
/* No device is there.  The stand-in for the secure world needs a place. */
#define SCM_BASE                0x7ff00000

#define GIC_DIST_BASE           0x0b000000
#define GIC_CPU_BASE            0x0b002000
#define NUM_SPI                 256

#define TIMER_FREQ_HZ           19200000
/* The memory-mapped timer: one frame with two views */
#define TIMER_BASE              0x0b020000
#define TIMER_FRAME_BASE        0x0b021000
#define TIMER_SPI               7

static const struct {
    hwaddr base;
    int spi;
} uarts[] = {
    { 0x078b0000, 108 }, /* the first serial port of Linux */
    { 0x078af000, 107 },
};

#define SPMI_CORE_BASE          0x0200f000
#define SPMI_CHNLS_BASE         0x02400000
#define SPMI_OBSRVR_BASE        0x02c00000
#define SPMI_INTR_BASE          0x03800000
#define SPMI_CNFG_BASE          0x0200a000
#define SPMI_SPI                190
#define SPMI_EE_APPS            0

/* NAND flash: the controller and its DMA engine, which the modem uses too */
#define NAND_BASE               0x079b0000
#define NAND_BAM_BASE           0x07984000
#define NAND_BAM_PIPES          7
#define NAND_BAM_SPI            132
#define NAND_BAM_REVISION       (BIT(23) | 4 << 8 | 0x25)
#define NAND_CHIP_ID            0x2690ac2c
#define NAND_PAGE_SIZE          4096
#define NAND_SPARE_SIZE         256
#define NAND_PAGES_PER_BLOCK    64

/* The processor-to-processor interrupt register: one bit for each receiver */
#define IPC_BASE                0x0b011008
#define IPC_SIZE                0x4
#define IPC_RPM                 BIT(0)
#define RPM_SPI                 168
#define IPC_MODEM_SHIFT         12 /* the lines of the link, in their order */
#define MODEM_SPI               25

#define HW_LOCKS_BASE           0x01905000
#define MSS_LOADER_BASE         0x04020000

/* Clearing this register turns the power off or restarts the chip. */
#define PS_HOLD                 0x004ab000

/*
 * The power controller of the CPU.  Linux stops when it does not know the
 * version, or when the controller has no memory for its command sequences.  The
 * version and the 32 words of memory are assumed.
 */
#define SAW_ID                  0x0b009004
#define SAW_ID_ENTRIES          (32 << 24)
#define SAW_VERSION             0x0b009fd0
#define SAW_VERSION_3_0         0x30000000

/* The random number generator */
#define PRNG_DATA_OUT           0x00022000
#define PRNG_STATUS             0x00022004
#define PRNG_STATUS_DATA_AVAIL  1

/*
 * The clock controller.  A PLL locks when a processor votes for it, a root
 * clock takes a new configuration at once, and a branch reports in bit 31
 * whether it is off.  See the "gcc-mdm9607" driver of Linux.
 */
#define GCC_BASE                0x01800000
#define GCC_SIZE                0x80000
#define GCC_GPLL0_MODE          0x21000
#define GCC_GPLL0_VOTE          0x45000
#define GPLL0_LOCKED            BIT(30)
#define GPLL0_ENABLE            BIT(0)
#define RCG_UPDATE              BIT(0)
#define BRANCH_ON               BIT(0)
#define BRANCH_IS_OFF           BIT(31)

/* Root clocks, in ascending order */
static const uint32_t gcc_rcgs[] = {
    0x0200c, 0x02024, 0x02044, 0x03000, 0x03014, 0x03034, 0x04000, 0x04024,
    0x04044, 0x05000, 0x05024, 0x05044, 0x06000, 0x06024, 0x06044, 0x07000,
    0x07024, 0x07044, 0x08004, 0x09004, 0x0a004, 0x16004, 0x3d000, 0x3d018,
    0x3d030, 0x41010, 0x42004, 0x43004, 0x44010, 0x46000, 0x4e014, 0x4e028,
    0x4e03c,
};

/* Branches with their own switch, in ascending order */
static const uint32_t gcc_branches[] = {
    0x02004, 0x02008, 0x0203c, 0x0300c, 0x03010, 0x0302c, 0x0401c, 0x04020,
    0x0403c, 0x0501c, 0x05020, 0x0503c, 0x0601c, 0x06020, 0x0603c, 0x0701c,
    0x07020, 0x0703c, 0x08000, 0x09000, 0x0a000, 0x3d048, 0x3d04c, 0x3d050,
    0x3d054, 0x3d058, 0x41004, 0x41008, 0x4102c, 0x41030, 0x42018, 0x4201c,
    0x43018, 0x4301c, 0x44004, 0x4400c, 0x49000, 0x49004, 0x4e000, 0x4e008,
    0x4e00c, 0x4e010, 0x4e030, 0x4e034, 0x4e038,
};

static int compare_offsets(const void *a, const void *b)
{
    return *(const uint32_t *)a - *(const uint32_t *)b;
}

#define IN_TABLE(table, offset) \
    bsearch(&(offset), table, ARRAY_SIZE(table), sizeof((table)[0]), \
            compare_offsets)

/*
 * A second shared region, which the boot loaders of this module fill.  Linux
 * takes the use of the serial ports from it, and leaves them off without it.
 * It begins with a magic number.  Then come numbered regions, each with a
 * header and a checksum, one after the other.  Region 1 holds versions and
 * region 2 the table that finds the others.
 */
#define BOARD_SHARED_BASE       0x8ff00000
#define BOARD_SHARED_SIZE       0x00100000
#define BOARD_SHARED_MAGIC      0x5345524d
#define BOARD_SHARED_FORMAT     0x100
#define BOARD_SHARED_VERSION    0x100

enum {
    REGION_VERSIONS = 1,
    REGION_TABLE = 2,
    REGION_HEAP = 3,
    REGION_LOCK = 4,
    REGION_MODEM = 15,
    REGION_BOARD = 21,
    REGION_COUNT = 64,
};

typedef struct QEMU_PACKED RegionHeader {
    uint16_t id;
    uint16_t format;
    uint32_t checksum_offset;   /* from here, less 4 */
    uint16_t reserved;
    uint16_t version;
    uint32_t length;
} RegionHeader;

typedef struct QEMU_PACKED RegionEntry {
    uint32_t used;
    uint32_t offset;
    uint32_t size;
    uint32_t flags;
} RegionEntry;

typedef struct QEMU_PACKED RegionHeap {
    uint32_t valid;
    uint32_t next;
    uint32_t available;
} RegionHeap;

typedef struct QEMU_PACKED RegionBoard {
    uint64_t gpio_flags;
    uint8_t uart_use[2];
    uint8_t ring_owner;
    uint8_t reserved[5];
    uint32_t hsic;
    uint32_t factory_mode;
} RegionBoard;

#define UART_USE_CONSOLE        16

/* The modem does not start all its services without its region. */
#define REGION_MODEM_SIZE       0x159

/* Everything that is not modeled: registers that keep what is written */
typedef struct StubWord {
    uint32_t val;
    uint32_t reads;
    uint32_t writes;
} StubWord;

static StubWord *stub_word(Mdm9607LinuxState *s, hwaddr addr)
{
    gpointer key = GUINT_TO_POINTER((guint)addr);
    StubWord *w = g_hash_table_lookup(s->stub_words, key);

    if (!w) {
        w = g_new0(StubWord, 1);
        g_hash_table_insert(s->stub_words, key, w);
    }
    return w;
}

/* Log when a count reaches a power of two, so a polling loop stays short. */
static void stub_log(const char *dir, hwaddr addr, uint32_t val, uint32_t count)
{
    if (is_power_of_2(count)) {
        qemu_log_mask(LOG_UNIMP, "mdm9607: %s 0x%08" HWADDR_PRIx
                      " value 0x%08" PRIx32 " count %" PRIu32 "\n",
                      dir, addr, val, count);
    }
}

static uint64_t stub_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t reg = QEMU_ALIGN_DOWN(addr, 4);
    StubWord *w = stub_word(opaque, reg);
    uint32_t val;

    if (reg == PRNG_DATA_OUT) {
        qemu_guest_getrandom_nofail(&w->val, sizeof(w->val));
    } else if (reg == PRNG_STATUS) {
        w->val = PRNG_STATUS_DATA_AVAIL;
    }
    if (reg >= GCC_BASE && reg - GCC_BASE < GCC_SIZE) {
        uint32_t offset = reg - GCC_BASE;

        if (IN_TABLE(gcc_branches, offset)) {
            w->val &= ~BRANCH_IS_OFF;
            w->val |= w->val & BRANCH_ON ? 0 : BRANCH_IS_OFF;
        } else if (offset == GCC_GPLL0_MODE) {
            bool on = stub_word(opaque, GCC_BASE + GCC_GPLL0_VOTE)->val &
                      GPLL0_ENABLE;

            w->val = on ? GPLL0_LOCKED : 0;
        }
    }
    val = extract32(w->val, (addr & 3) * 8, size * 8);
    stub_log("read ", addr, val, ++w->reads);
    return val;
}

static void stub_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    uint32_t reg = QEMU_ALIGN_DOWN(addr, 4);
    StubWord *w = stub_word(opaque, reg);

    w->val = deposit32(w->val, (addr & 3) * 8, size * 8, val);
    if (reg >= GCC_BASE) {
        uint32_t offset = reg - GCC_BASE;

        if (IN_TABLE(gcc_rcgs, offset)) {
            w->val &= ~RCG_UPDATE;
        }
    }
    if (reg == PS_HOLD && !(w->val & 1)) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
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

static uint64_t ipc_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void ipc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Mdm9607LinuxState *s = opaque;

    if (val & IPC_RPM) {
        qemu_irq_pulse(s->rpm_doorbell);
        val &= ~IPC_RPM;
    }
    for (int i = 0; s->link && i < QCOM_PROC_LINK_LINES; i++) {
        if (val & BIT(IPC_MODEM_SHIFT + i)) {
            qemu_irq_pulse(qdev_get_gpio_in(s->link, i));
            val &= ~BIT(IPC_MODEM_SHIFT + i);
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

/*
 * Do what the secure world does before it starts Linux: install the handler of
 * secure calls, allow the use of the FPU, and go to the non-secure state.
 */
static void mdm9607_write_board_setup(ARMCPU *cpu,
                                      const struct arm_boot_info *info)
{
    static const uint32_t code[] = {
        0xee110f51, /* mrc p15, 0, r0, c1, c1, 2    NSACR */
        0xe3800b03, /* orr r0, r0, #0xc00           CP10, CP11 */
        0xee010f51, /* mcr p15, 0, r0, c1, c1, 2 */
        0xe59f0010, /* ldr r0, [pc, #0x10]          SCM_BASE */
        0xee0c0f30, /* mcr p15, 0, r0, c12, c0, 1   MVBAR */
        0xee110f11, /* mrc p15, 0, r0, c1, c1, 0    SCR */
        0xe3800031, /* orr r0, r0, #0x31            AW, FW, NS */
        0xee010f11, /* mcr p15, 0, r0, c1, c1, 0 */
        0xe12fff1e, /* bx lr */
        SCM_BASE,
    };
    uint32_t blob[ARRAY_SIZE(code)];

    for (int i = 0; i < ARRAY_SIZE(code); i++) {
        blob[i] = cpu_to_le32(code[i]);
    }
    rom_add_blob_fixed("mdm9607.board-setup", blob, sizeof(blob),
                       info->board_setup_addr);
}

/*
 * Returns the offset of the next region.  The checksum is an aligned word, and
 * the header has the length without the padding.
 */
static uint32_t add_region(uint8_t *mem, uint32_t offset, int id,
                           const void *data, uint32_t length)
{
    uint32_t end = offset + sizeof(RegionHeader) + ROUND_UP(length, 4);
    RegionHeader h = {
        .id = cpu_to_le16(id),
        .format = cpu_to_le16(BOARD_SHARED_FORMAT),
        .checksum_offset = cpu_to_le32(end - offset - 4),
        .version = cpu_to_le16(BOARD_SHARED_VERSION),
        .length = cpu_to_le32(length),
    };

    memcpy(mem + offset, &h, sizeof(h));
    memcpy(mem + offset + sizeof(h), data, length);
    stl_le_p(mem + end, ~crc32(0, mem + offset, end - offset));
    return end + 4;
}

static void mdm9607_init_board_shared(void)
{
    static const uint8_t versions[32], lock[64], modem[REGION_MODEM_SIZE];
    const RegionBoard board = {
        .uart_use = { UART_USE_CONSOLE, UART_USE_CONSOLE },
    };
    RegionHeap heap = { .valid = cpu_to_le32(1) };
    const struct {
        int id;
        const void *data;
        uint32_t length;
    } regions[] = {
        { REGION_LOCK, lock, sizeof(lock) },
        { REGION_MODEM, modem, sizeof(modem) },
        { REGION_BOARD, &board, sizeof(board) },
        { REGION_HEAP, &heap, sizeof(heap) },
    };
    const uint32_t overhead = sizeof(RegionHeader) + 4;
    RegionEntry table[REGION_COUNT] = {};
    g_autofree uint8_t *mem = g_malloc0(0x1000);
    uint32_t table_offset, offset;

    stl_le_p(mem, BOARD_SHARED_MAGIC);
    table_offset = add_region(mem, 16, REGION_VERSIONS, versions,
                              sizeof(versions));
    offset = table_offset + sizeof(table) + overhead;
    for (int i = 0; i < ARRAY_SIZE(regions); i++) {
        table[regions[i].id] = (RegionEntry) {
            .used = cpu_to_le32(1),
            .offset = cpu_to_le32(offset),
            .size = cpu_to_le32(ROUND_UP(regions[i].length, 4) + overhead),
        };
        if (regions[i].id == REGION_HEAP) {
            uint32_t next = offset + regions[i].length + overhead;

            heap.next = cpu_to_le32(next);
            heap.available = cpu_to_le32(BOARD_SHARED_SIZE - next);
        }
        offset = add_region(mem, offset, regions[i].id, regions[i].data,
                            regions[i].length);
    }
    add_region(mem, table_offset, REGION_TABLE, table, sizeof(table));
    assert(offset <= 0x1000);
    rom_add_blob_fixed("mdm9607.board-shared", mem, offset, BOARD_SHARED_BASE);
}

static void mdm9607_init_cpu(Mdm9607LinuxState *s)
{
    static const struct {
        int timer;
        int ppi;
    } timers[] = {
        { GTIMER_PHYS, 19 }, { GTIMER_VIRT, 20 },
        { GTIMER_HYP, 17 }, { GTIMER_SEC, 18 },
    };
    DeviceState *cpu = DEVICE(object_new(MACHINE(s)->cpu_type));
    SysBusDevice *gic;

    s->cpu = ARM_CPU(cpu);
    qdev_prop_set_uint64(cpu, "cntfrq", TIMER_FREQ_HZ);
    qdev_prop_set_bit(cpu, "has_el2", false);
    qdev_realize_and_unref(cpu, NULL, &error_fatal);

    s->gic = qdev_new(gic_class_name());
    qdev_prop_set_uint32(s->gic, "num-irq", NUM_SPI + GIC_INTERNAL);
    qdev_prop_set_uint32(s->gic, "revision", 2);
    qdev_prop_set_uint32(s->gic, "num-cpu", 1);
    gic = SYS_BUS_DEVICE(s->gic);
    sysbus_realize_and_unref(gic, &error_fatal);
    sysbus_mmio_map(gic, 0, GIC_DIST_BASE);
    sysbus_mmio_map(gic, 1, GIC_CPU_BASE);
    sysbus_connect_irq(gic, 0, qdev_get_gpio_in(cpu, ARM_CPU_IRQ));
    sysbus_connect_irq(gic, 1, qdev_get_gpio_in(cpu, ARM_CPU_FIQ));
    for (int i = 0; i < ARRAY_SIZE(timers); i++) {
        qdev_connect_gpio_out(cpu, timers[i].timer,
                              qdev_get_gpio_in(s->gic,
                                               NUM_SPI + timers[i].ppi));
    }
}

static void mdm9607_init_nand(Mdm9607LinuxState *s)
{
    DriveInfo *dinfo = drive_get(IF_MTD, 0, 0);
    DeviceState *bam = qdev_new(TYPE_QCOM_BAM);
    DeviceState *nand = qdev_new(TYPE_QCOM_QPIC_NAND);
    uint8_t partitions[QCOM_QPIC_NAND_PARTITIONS_SIZE];
    /*
     * The number of processors that watch state words, and of words.  Linux
     * makes room for this many, or for 3 processors if the item is missing.
     * The modem stops if it then finds less room than it needs, which is 5.
     */
    static const uint32_t smsm_size[4] = {
        const_le32(5), const_le32(8),
    };
    const QcomSmemItem items[] = {
        { QCOM_SMEM_ITEM_SMSM_SIZE, smsm_size, sizeof(smsm_size) },
        { QCOM_SMEM_ITEM_PARTITIONS, partitions, sizeof(partitions) },
    };
    bool found;

    qdev_prop_set_uint32(bam, "num-pipes", NAND_BAM_PIPES);
    qdev_prop_set_bit(bam, "layout-v1-7", true);
    /* The boot loader has turned it on. */
    qdev_prop_set_bit(bam, "enabled", true);
    qdev_prop_set_uint32(bam, "revision", NAND_BAM_REVISION);
    qdev_prop_set_uint8(bam, "ee", 0);
    object_property_set_link(OBJECT(bam), "memory", OBJECT(get_system_memory()),
                             &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(bam), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(bam), 0, NAND_BAM_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(bam), 0,
                       qdev_get_gpio_in(s->gic, NAND_BAM_SPI));

    object_property_set_link(OBJECT(nand), "bam", OBJECT(bam), &error_fatal);
    qdev_prop_set_uint8(nand, "first-pipe", 0);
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

    found = qcom_qpic_nand_find_partitions(QCOM_QPIC_NAND(nand), partitions);
    stub_word(s, SMEM_INFO_REG)->val =
        qcom_smem_init(SMEM_BASE, SMEM_SIZE, items,
                       found ? ARRAY_SIZE(items) : ARRAY_SIZE(items) - 1);
}

static void mdm9607_init_link(Mdm9607LinuxState *s)
{
    s->link = qcom_proc_link_create(MACHINE(s), s->link_chardev,
                                    s->link_control, true, false,
                                    HW_LOCKS_BASE);
    for (int i = 0; i < QCOM_PROC_LINK_LINES; i++) {
        qdev_connect_gpio_out_named(s->link, "interrupt", i,
                                    qdev_get_gpio_in(s->gic, MODEM_SPI + i));
    }
}

static void mdm9607_linux_init(MachineState *ms)
{
    Mdm9607LinuxState *s = MDM9607_LINUX_MACHINE(ms);
    MemoryRegion *mem = get_system_memory();
    SysBusDevice *dev;

    if (ms->ram_size != RAM_SIZE) {
        error_report("this machine has 256 MiB of RAM");
        exit(EXIT_FAILURE);
    }
    mdm9607_init_cpu(s);
    memory_region_add_subregion(mem, RAM_BASE, ms->ram);
    memory_region_init_ram(&s->imem, NULL, "mdm9607.imem", IMEM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(mem, IMEM_BASE, &s->imem);
    memory_region_init_ram(&s->msg_ram, NULL, "mdm9607.msg-ram", MSG_RAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(mem, MSG_RAM_BASE, &s->msg_ram);

    s->stub_words = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    memory_region_init_io(&s->stub, OBJECT(ms), &stub_ops, s, "mdm9607.stub",
                          4 * GiB);
    memory_region_add_subregion_overlap(mem, 0, &s->stub, -1000);

    dev = SYS_BUS_DEVICE(qdev_new(TYPE_QCT_QTIMER));
    qdev_prop_set_uint32(DEVICE(dev), "nr_frames", 1);
    qdev_prop_set_uint32(DEVICE(dev), "nr_views", 2);
    sysbus_realize_and_unref(dev, &error_fatal);
    sysbus_mmio_map(dev, 0, TIMER_BASE);
    sysbus_mmio_map(dev, 1, TIMER_FRAME_BASE);
    sysbus_connect_irq(dev, 0, qdev_get_gpio_in(s->gic, TIMER_SPI));

    dev = SYS_BUS_DEVICE(qdev_new(TYPE_QCOM_SCM));
    qdev_prop_set_uint32(DEVICE(dev), "num-cpu", 1);
    sysbus_realize_and_unref(dev, &error_fatal);
    sysbus_mmio_map(dev, 0, SCM_BASE);

    dev = SYS_BUS_DEVICE(qdev_new(TYPE_QCOM_SMD_RPM));
    qdev_prop_set_uint64(DEVICE(dev), "smem-base", SMEM_BASE);
    qdev_prop_set_uint32(DEVICE(dev), "edge", QCOM_SMD_EDGE_APPS_RPM);
    sysbus_realize_and_unref(dev, &error_fatal);
    sysbus_connect_irq(dev, 0, qdev_get_gpio_in(s->gic, RPM_SPI));
    s->rpm_doorbell = qdev_get_gpio_in(DEVICE(dev), 0);
    memory_region_init_io(&s->ipc, OBJECT(ms), &ipc_ops, s, "mdm9607.ipc",
                          IPC_SIZE);
    memory_region_add_subregion(mem, IPC_BASE, &s->ipc);

    if (s->link_chardev || s->link_control) {
        mdm9607_init_link(s);
    }
    dev = SYS_BUS_DEVICE(qdev_new(TYPE_QCOM_MSS_LOADER));
    object_property_set_link(OBJECT(dev), "link", OBJECT(s->link),
                             &error_fatal);
    sysbus_realize_and_unref(dev, &error_fatal);
    sysbus_mmio_map(dev, 0, MSS_LOADER_BASE);

    for (int i = 0; i < ARRAY_SIZE(uarts); i++) {
        dev = SYS_BUS_DEVICE(qdev_new(TYPE_MSM_UART_DM));
        qdev_prop_set_chr(DEVICE(dev), "chardev", serial_hd(i));
        sysbus_realize_and_unref(dev, &error_fatal);
        sysbus_mmio_map(dev, 0, uarts[i].base);
        sysbus_connect_irq(dev, 0, qdev_get_gpio_in(s->gic, uarts[i].spi));
    }

    dev = SYS_BUS_DEVICE(qdev_new(TYPE_QCOM_SPMI_PMIC_ARB));
    qdev_prop_set_uint8(DEVICE(dev), "owner", SPMI_EE_APPS);
    sysbus_realize_and_unref(dev, &error_fatal);
    sysbus_mmio_map(dev, 0, SPMI_CORE_BASE);
    sysbus_mmio_map(dev, 1, SPMI_CHNLS_BASE);
    sysbus_mmio_map(dev, 2, SPMI_OBSRVR_BASE);
    sysbus_mmio_map(dev, 3, SPMI_INTR_BASE);
    sysbus_mmio_map(dev, 4, SPMI_CNFG_BASE);
    sysbus_connect_irq(dev, 0, qdev_get_gpio_in(s->gic, SPMI_SPI));

    mdm9607_init_nand(s);
    mdm9607_init_board_shared();
    stub_word(s, PS_HOLD)->val = 1;
    stub_word(s, SAW_VERSION)->val = SAW_VERSION_3_0;
    stub_word(s, SAW_ID)->val = SAW_ID_ENTRIES;

    s->boot_info = (struct arm_boot_info) {
        .ram_size = ms->ram_size,
        .loader_start = RAM_BASE,
        .board_id = -1,
        .secure_board_setup = true,
        .board_setup_addr = SECURE_RAM_BASE,
        .write_board_setup = mdm9607_write_board_setup,
    };
    arm_load_kernel(s->cpu, ms, &s->boot_info);
}

static char *mdm9607_get_link_chardev(Object *obj, Error **errp)
{
    return g_strdup(MDM9607_LINUX_MACHINE(obj)->link_chardev);
}

static void mdm9607_set_link_chardev(Object *obj, const char *value,
                                     Error **errp)
{
    Mdm9607LinuxState *s = MDM9607_LINUX_MACHINE(obj);

    g_free(s->link_chardev);
    s->link_chardev = g_strdup(value);
}

static char *mdm9607_get_link_control(Object *obj, Error **errp)
{
    return g_strdup(MDM9607_LINUX_MACHINE(obj)->link_control);
}

static void mdm9607_set_link_control(Object *obj, const char *value,
                                     Error **errp)
{
    Mdm9607LinuxState *s = MDM9607_LINUX_MACHINE(obj);

    g_free(s->link_control);
    s->link_control = g_strdup(value);
}

static void mdm9607_linux_finalize(Object *obj)
{
    g_free(MDM9607_LINUX_MACHINE(obj)->link_chardev);
    g_free(MDM9607_LINUX_MACHINE(obj)->link_control);
}

static void mdm9607_linux_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "MDM9x07 application processor (Cortex-A7)";
    mc->init = mdm9607_linux_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a7");
    mc->default_ram_size = RAM_SIZE;
    mc->default_ram_id = "mdm9607.ram";
    mc->max_cpus = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;

    object_class_property_add_str(oc, "link-chardev",
                                  mdm9607_get_link_chardev,
                                  mdm9607_set_link_chardev);
    object_class_property_set_description(oc, "link-chardev",
        "Character device that connects this machine to the modem's");
    object_class_property_add_str(oc, "link-control",
                                  mdm9607_get_link_control,
                                  mdm9607_set_link_control);
    object_class_property_set_description(oc, "link-control",
        "Shared memory backend for the state of the link");
}

static const TypeInfo mdm9607_linux_types[] = {
    {
        .name = TYPE_MDM9607_LINUX_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(Mdm9607LinuxState),
        .instance_finalize = mdm9607_linux_finalize,
        .class_init = mdm9607_linux_class_init,
    },
};

DEFINE_TYPES(mdm9607_linux_types)
