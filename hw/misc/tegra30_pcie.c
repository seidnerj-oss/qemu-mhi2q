/*
 * Local Tegra30 PCIe host bridge bring-up model.
 * Register layout: Tegra30 TRM and Linux pci-tegra.c. Root port 1 is wired
 * to the MHI2 RCC endpoint (hw/misc/mhi2_rcc_ep.c).
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "hw/misc/mhi2_rcc_ep.h"

#define TYPE_TEGRA30_PCIE "tegra30-pcie"
OBJECT_DECLARE_SIMPLE_TYPE(Tegra30PCIEState, TEGRA30_PCIE)

struct Tegra30PCIEState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq, msi_irq;
    uint32_t regs[0x5000 / 4];
    MHI2RCCEndpoint ep;
};

/* NVIDIA's FPCI layout differs from ECAM; Linux slides a 4 KiB window. */
static bool config_offset(Tegra30PCIEState *s, hwaddr addr, uint32_t *offset)
{
    uint64_t base = s->regs[0x3818 / 4];
    uint64_t size = (uint64_t)s->regs[0x3800 / 4] << 12;
    uint64_t fpci;

    if (size && addr >= base && addr - base < size) {
        fpci = ((uint64_t)s->regs[0x3830 / 4] << 8) + addr - base;
        if (fpci >= 0xfe00000000ULL && fpci < 0xfe20000000ULL) {
            *offset = fpci & 0x0fffffff;
            return true;
        }
        if (fpci >= 0xfdfe000000ULL && fpci < 0xfe00000000ULL) {
            *offset = fpci & 0x00ffffff;
            return true;
        }
    }
    /* Preserve the original QNX model's aperture before BAR programming. */
    if (!size && addr >= 0x01000000 && addr < 0x02000000) {
        *offset = addr & 0x00ffffff;
        return true;
    }
    return false;
}

static int root_offset(hwaddr addr)
{
    if (addr < 0x2000) {
        return addr & 0xfff;
    }
    if (addr >= 0x4000 && addr < 0x5000) {
        return addr - 0x4000;
    }
    return -1;
}

static void update_irq(Tegra30PCIEState *s)
{
    bool pending = false;
    for (unsigned i = 0; i < 8; i++) {
        pending |= (s->regs[(0x386c + i * 4) / 4] &
                    s->regs[(0x388c + i * 4) / 4]) != 0;
    }
    qemu_set_irq(s->msi_irq, pending && (s->regs[0x38b4 / 4] & 0x100));
}

static void pcie_msi(void *opaque, unsigned vector)
{
    Tegra30PCIEState *s = opaque;
    s->regs[(0x386c + (vector / 32) * 4) / 4] |= 1U << (vector % 32);
    update_irq(s);
}

/* Root port 1's secondary bus, slot 0, holds the RCC endpoint. */
static bool endpoint_reg(Tegra30PCIEState *s, uint32_t cfg, unsigned *reg)
{
    unsigned bus = (cfg >> 16) & 0xff, slot = (cfg >> 8) & 0xff;
    unsigned secondary = (s->regs[0x1018 / 4] >> 8) & 0xff;
    *reg = ((cfg >> 16) & 0xf00) | (cfg & 0xff);
    return secondary && bus == secondary && slot == 0;
}

static uint32_t read_word(Tegra30PCIEState *s, hwaddr addr)
{
    uint32_t cfg, value;
    unsigned reg;

    if (addr < sizeof(s->regs)) {
        int offset = root_offset(addr);
        value = s->regs[addr / 4];
        /* Port 1 is wired to the RCC. The other root ports still enumerate. */
        if (addr >= 0x1000 && addr < 0x2000) {
            if (offset == 0xf00) value |= 1U << 30;
            if (offset == 0x90) value |= 1U << 29;
        }
        if (addr == 0x30b4) value |= 1U << 8; /* PADS PLL lock */
        return value;
    }
    /* AFI BAR0 config aperture: bus:device:function = 16:11:8. */
    if (config_offset(s, addr, &cfg)) {
        if (!endpoint_reg(s, cfg, &reg)) return UINT32_MAX;
        return mhi2_rcc_ep_cfg_read(&s->ep, reg);
    }
    if (mhi2_rcc_ep_mem_read(&s->ep, addr, &value)) {
        return value;
    }
    return UINT32_MAX;
}

static void write_word(Tegra30PCIEState *s, hwaddr addr, uint32_t value)
{
    uint32_t cfg;
    unsigned reg;

    if (addr < sizeof(s->regs)) {
        int offset = root_offset(addr);
        if (offset == 0 || offset == 8 || offset == 0xc) return;
        if (offset == 0x10 || offset == 0x14) return;
        if (addr >= 0x386c && addr < 0x388c) s->regs[addr / 4] &= ~value;
        else s->regs[addr / 4] = value;
        update_irq(s);
        return;
    }
    if (config_offset(s, addr, &cfg)) {
        if (endpoint_reg(s, cfg, &reg)) {
            mhi2_rcc_ep_cfg_write(&s->ep, reg, value);
        }
        return;
    }
    mhi2_rcc_ep_mem_write(&s->ep, addr, value);
}

static uint64_t pcie_read(void *opaque, hwaddr addr, unsigned size)
{
    return read_word(opaque, addr & ~3ULL) >> ((addr & 3) * 8);
}

static void pcie_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    Tegra30PCIEState *s = opaque;
    unsigned shift = (addr & 3) * 8;
    if (size < 4) {
        uint32_t mask = ((1U << (size * 8)) - 1) << shift;
        value = (read_word(s, addr & ~3ULL) & ~mask) | ((value << shift) & mask);
    }
    write_word(s, addr & ~3ULL, value);
}

static const MemoryRegionOps pcie_ops = {
    .read = pcie_read, .write = pcie_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void pcie_reset(DeviceState *dev)
{
    Tegra30PCIEState *s = TEGRA30_PCIE(dev);
    memset(s->regs, 0, sizeof(s->regs));
    mhi2_rcc_ep_reset(&s->ep);
    const unsigned ports[] = { 0, 0x1000, 0x4000 };
    for (unsigned i = 0; i < 3; i++) {
        unsigned base = ports[i] / 4;
        s->regs[base] = 0x0e1c10de;
        s->regs[base + 8 / 4] = 0x060400a1;
        s->regs[base + 0xc / 4] = 0x00010000;
        s->regs[base + 0x34 / 4] = 0x80;
        s->regs[base + 0x80 / 4] = 0x00420010;
    }
    update_irq(s);
    qemu_set_irq(s->irq, 0);
}

static void pcie_init(Object *obj)
{
    Tegra30PCIEState *s = TEGRA30_PCIE(obj);
    memory_region_init_io(&s->mmio, obj, &pcie_ops, s, TYPE_TEGRA30_PCIE, 0x40000000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->msi_irq);
    mhi2_rcc_ep_init(&s->ep, DEVICE(obj), pcie_msi, s);
}

static void pcie_realize(DeviceState *dev, Error **errp)
{
    mhi2_rcc_ep_realize(&TEGRA30_PCIE(dev)->ep, TYPE_TEGRA30_PCIE, errp);
}

static const Property pcie_properties[] = {
    DEFINE_NIC_PROPERTIES(Tegra30PCIEState, ep.conf),
    DEFINE_PROP_STRING("dvd-drive", Tegra30PCIEState, ep.ata_drive),
};

static const VMStateDescription vmstate_tegra30_pcie = {
    .name = TYPE_TEGRA30_PCIE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Tegra30PCIEState, 0x5000 / 4),
        VMSTATE_STRUCT(ep, Tegra30PCIEState, 1, vmstate_mhi2_rcc_ep,
                       MHI2RCCEndpoint),
        VMSTATE_END_OF_LIST()
    }
};

static void pcie_class_init(ObjectClass *klass, const void *data)
{
    DEVICE_CLASS(klass)->vmsd = &vmstate_tegra30_pcie;
    device_class_set_legacy_reset(DEVICE_CLASS(klass), pcie_reset);
    DEVICE_CLASS(klass)->realize = pcie_realize;
    device_class_set_props(DEVICE_CLASS(klass), pcie_properties);
}

static const TypeInfo pcie_info = {
    .name = TYPE_TEGRA30_PCIE, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Tegra30PCIEState), .instance_init = pcie_init,
    .class_init = pcie_class_init,
};
static void pcie_register_types(void) { type_register_static(&pcie_info); }
type_init(pcie_register_types)
