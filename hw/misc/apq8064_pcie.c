/*
 * Qualcomm APQ8064 PCIe root complex (Synopsys DesignWare), local model.
 *
 * Covers what QNX pci-asic_AF.so (qcpci8064) programs: PARF and ELBI as
 * plain registers, link-up in LNKSTA once ELBI_SYS_CTRL.LTSSM_EN is set,
 * the legacy iATU viewport, and the DWC MSI controller. The AXI window is
 * decoded through the outbound iATU regions to the MHI2 RCC endpoint
 * (hw/misc/mhi2_rcc_ep.c), the only device on the link.
 *
 * Copyright (c) 2026 seidnerj
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/misc/apq8064_pcie.h"

/* DBI (root port configuration space and port logic) */
#define DBI_COMMAND         0x04
#define DBI_BAR0            0x10
#define DBI_BAR1            0x14
#define DBI_ROM             0x38
#define DBI_LNKCTL          0x80    /* PCIe capability at 0x70, +0x10 */
#define  LNKSTA_SPEED_GEN1  (1u << 16)
#define  LNKSTA_WIDTH_X1    (1u << 20)
#define  LNKSTA_DLLLA       (1u << 29)
#define DBI_MSI_ADDR_LO     0x820
#define DBI_MSI_ADDR_HI     0x824
#define DBI_MSI_GROUP0      0x828   /* enable, mask, status; 12 bytes each */
#define DBI_ATU_VIEWPORT    0x900
#define  ATU_INBOUND        (1u << 31)
#define DBI_ATU_CTRL1       0x904
#define DBI_ATU_UTARGET     0x91c
#define  ATU_TYPE_MEM       0
#define  ATU_TYPE_CFG0      4
#define  ATU_TYPE_CFG1      5
#define  ATU_ENABLE         (1u << 31)

/* ELBI */
#define ELBI_SYS_CTRL       0x04
#define  SYS_CTRL_LTSSM_EN  (1u << 0)

static void apq8064_pcie_update_irq(APQ8064PCIeState *s)
{
    bool level = false;

    for (unsigned i = 0; i < APQ8064_PCIE_MSI_GROUPS; i++) {
        level |= (s->msi_status[i] & s->msi_enable[i] & ~s->msi_mask[i]) != 0;
    }
    qemu_set_irq(s->msi_irq, level);
}

/* The endpoint's MSI write of data n lands in the DWC controller. */
static void apq8064_pcie_msi(void *opaque, unsigned vector)
{
    APQ8064PCIeState *s = opaque;

    s->msi_status[vector / 32] |= 1u << (vector % 32);
    apq8064_pcie_update_irq(s);
}

/* DBI */

static uint32_t dbi_get(APQ8064PCIeState *s, hwaddr addr)
{
    if (addr >= DBI_MSI_GROUP0 && addr < DBI_MSI_GROUP0 + 12 * 8) {
        unsigned group = (addr - DBI_MSI_GROUP0) / 12;
        switch ((addr - DBI_MSI_GROUP0) % 12) {
        case 0: return s->msi_enable[group];
        case 4: return s->msi_mask[group];
        default: return s->msi_status[group];
        }
    }
    if (addr == DBI_ATU_VIEWPORT) {
        return s->viewport;
    }
    if (addr >= DBI_ATU_CTRL1 && addr <= DBI_ATU_UTARGET) {
        if (s->viewport & ATU_INBOUND ||
            (s->viewport & 0xff) >= APQ8064_PCIE_ATU_REGIONS) {
            return 0;
        }
        return ((uint32_t *)&s->atu[s->viewport & 0xff])
               [(addr - DBI_ATU_CTRL1) / 4];
    }
    if (addr == DBI_BAR0 || addr == DBI_BAR1 || addr == DBI_ROM) {
        return 0;   /* the root port claims no BARs */
    }
    if (addr == DBI_LNKCTL) {
        return (s->dbi[addr / 4] & 0xffff) |
               (s->link_up ? LNKSTA_DLLLA | LNKSTA_WIDTH_X1 | LNKSTA_SPEED_GEN1
                           : 0);
    }
    return s->dbi[addr / 4];
}

static void dbi_set(APQ8064PCIeState *s, hwaddr addr, uint32_t value)
{
    if (addr >= DBI_MSI_GROUP0 && addr < DBI_MSI_GROUP0 + 12 * 8) {
        unsigned group = (addr - DBI_MSI_GROUP0) / 12;
        switch ((addr - DBI_MSI_GROUP0) % 12) {
        case 0: s->msi_enable[group] = value; break;
        case 4: s->msi_mask[group] = value; break;
        default: s->msi_status[group] &= ~value; break;   /* W1C */
        }
        apq8064_pcie_update_irq(s);
        return;
    }
    if (addr == DBI_ATU_VIEWPORT) {
        s->viewport = value;
        return;
    }
    if (addr >= DBI_ATU_CTRL1 && addr <= DBI_ATU_UTARGET) {
        if (s->viewport & ATU_INBOUND ||
            (s->viewport & 0xff) >= APQ8064_PCIE_ATU_REGIONS) {
            qemu_log_mask(LOG_UNIMP, "apq8064-pcie: iATU viewport %#x\n",
                          s->viewport);
            return;
        }
        ((uint32_t *)&s->atu[s->viewport & 0xff])
            [(addr - DBI_ATU_CTRL1) / 4] = value;
        return;
    }
    switch (addr) {
    case 0x00: case 0x08: case 0x0c: case 0x34: case 0x70:
    case DBI_BAR0: case DBI_BAR1: case DBI_ROM:
        return;     /* identity, header type, capability chain */
    case DBI_LNKCTL:
        value &= 0xffff;    /* link status is ours */
        break;
    }
    s->dbi[addr / 4] = value;
}

/* AXI window: outbound iATU decode to the endpoint */

static const APQ8064PCIeATU *atu_lookup(APQ8064PCIeState *s, hwaddr cpu,
                                        uint64_t *pci)
{
    for (unsigned i = 0; i < APQ8064_PCIE_ATU_REGIONS; i++) {
        const APQ8064PCIeATU *r = &s->atu[i];
        uint64_t base = ((uint64_t)r->ubase << 32) | r->lbase;
        uint64_t limit = ((uint64_t)r->ubase << 32) | r->limit;

        if ((r->ctrl2 & ATU_ENABLE) && cpu >= base && cpu <= limit) {
            *pci = (((uint64_t)r->utarget << 32) | r->ltarget) + cpu - base;
            return r;
        }
    }
    return NULL;
}

/*
 * A type 0 configuration request reaches the device on the link, which
 * answers as device 0 function 0. Type 1 requests find nothing beyond it.
 * Configuration requests are aborted while the link is down.
 */
static bool cfg_target(APQ8064PCIeState *s, const APQ8064PCIeATU *r,
                       uint64_t pci, unsigned *reg)
{
    *reg = pci & 0xffc;
    return s->link_up && (r->ctrl1 & 0x1f) == ATU_TYPE_CFG0 &&
           ((pci >> 16) & 0xff) == 0;
}

/* The AXI region is mapped at APQ8064_PCIE_AXI; the iATU sees CPU addresses. */
static uint32_t axi_read_word(APQ8064PCIeState *s, hwaddr offset)
{
    hwaddr cpu = APQ8064_PCIE_AXI + offset;
    uint64_t pci;
    uint32_t value;
    unsigned reg;
    const APQ8064PCIeATU *r = atu_lookup(s, cpu, &pci);

    if (!r) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "apq8064-pcie: AXI read %#" HWADDR_PRIx
                      " outside the iATU regions\n", cpu);
        return UINT32_MAX;
    }
    switch (r->ctrl1 & 0x1f) {
    case ATU_TYPE_MEM:
        return mhi2_rcc_ep_mem_read(&s->ep, pci, &value) ? value : UINT32_MAX;
    case ATU_TYPE_CFG0:
    case ATU_TYPE_CFG1:
        return cfg_target(s, r, pci, &reg) ?
               mhi2_rcc_ep_cfg_read(&s->ep, reg) : UINT32_MAX;
    }
    qemu_log_mask(LOG_UNIMP, "apq8064-pcie: iATU type %#x\n", r->ctrl1 & 0x1f);
    return UINT32_MAX;
}

static void axi_write_word(APQ8064PCIeState *s, hwaddr offset, uint32_t value)
{
    hwaddr cpu = APQ8064_PCIE_AXI + offset;
    uint64_t pci;
    unsigned reg;
    const APQ8064PCIeATU *r = atu_lookup(s, cpu, &pci);

    if (!r) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "apq8064-pcie: AXI write %#" HWADDR_PRIx
                      " outside the iATU regions\n", cpu);
        return;
    }
    switch (r->ctrl1 & 0x1f) {
    case ATU_TYPE_MEM:
        mhi2_rcc_ep_mem_write(&s->ep, pci, value);
        return;
    case ATU_TYPE_CFG0:
    case ATU_TYPE_CFG1:
        if (cfg_target(s, r, pci, &reg)) {
            mhi2_rcc_ep_cfg_write(&s->ep, reg, value);
        }
        return;
    }
    qemu_log_mask(LOG_UNIMP, "apq8064-pcie: iATU type %#x\n", r->ctrl1 & 0x1f);
}

/* Byte and halfword accesses: read-modify-write of the containing dword. */
#define DWORD_OPS(name, rd, wr)                                              \
static uint64_t name##_read(void *opaque, hwaddr addr, unsigned size)        \
{                                                                            \
    return rd(opaque, addr & ~3ULL) >> ((addr & 3) * 8);                     \
}                                                                            \
static void name##_write(void *opaque, hwaddr addr, uint64_t value,          \
                         unsigned size)                                      \
{                                                                            \
    unsigned shift = (addr & 3) * 8;                                         \
    if (size < 4) {                                                          \
        uint32_t mask = ((1u << (size * 8)) - 1) << shift;                   \
        value = (rd(opaque, addr & ~3ULL) & ~mask) | ((value << shift) & mask); \
    }                                                                        \
    wr(opaque, addr & ~3ULL, value);                                         \
}                                                                            \
static const MemoryRegionOps name##_ops = {                                  \
    .read = name##_read, .write = name##_write,                              \
    .endianness = DEVICE_LITTLE_ENDIAN,                                      \
    .valid = { .min_access_size = 1, .max_access_size = 4 },                 \
    .impl = { .min_access_size = 1, .max_access_size = 4 },                  \
};

static uint32_t elbi_get(APQ8064PCIeState *s, hwaddr addr)
{
    return s->elbi[addr / 4];
}

static void elbi_set(APQ8064PCIeState *s, hwaddr addr, uint32_t value)
{
    s->elbi[addr / 4] = value;
    /* Link training succeeds at once: the endpoint is always present. */
    if (addr == ELBI_SYS_CTRL && (value & SYS_CTRL_LTSSM_EN)) {
        s->link_up = true;
    }
}

static uint32_t parf_get(APQ8064PCIeState *s, hwaddr addr)
{
    return s->parf[addr / 4];
}

static void parf_set(APQ8064PCIeState *s, hwaddr addr, uint32_t value)
{
    s->parf[addr / 4] = value;
}

DWORD_OPS(dbi, dbi_get, dbi_set)
DWORD_OPS(elbi, elbi_get, elbi_set)
DWORD_OPS(parf, parf_get, parf_set)
DWORD_OPS(axi, axi_read_word, axi_write_word)

static void apq8064_pcie_reset(DeviceState *dev)
{
    APQ8064PCIeState *s = APQ8064_PCIE(dev);

    memset(s->dbi, 0, sizeof(s->dbi));
    memset(s->elbi, 0, sizeof(s->elbi));
    memset(s->parf, 0, sizeof(s->parf));
    memset(s->atu, 0, sizeof(s->atu));
    memset(s->msi_enable, 0, sizeof(s->msi_enable));
    memset(s->msi_mask, 0, sizeof(s->msi_mask));
    memset(s->msi_status, 0, sizeof(s->msi_status));
    s->viewport = 0;
    s->link_up = false;
    /* Type 1 root port header (Linux pcie-qcom: 17cb:0101) */
    s->dbi[0x00 / 4] = 0x010117cb;
    s->dbi[0x04 / 4] = 0x00100000;          /* capabilities list */
    s->dbi[0x08 / 4] = 0x06040000;          /* PCI-to-PCI bridge */
    s->dbi[0x0c / 4] = 0x00010000;          /* header type 1 */
    s->dbi[0x34 / 4] = 0x70;
    s->dbi[0x70 / 4] = 0x00420010;          /* PCIe v2, root port */
    mhi2_rcc_ep_reset(&s->ep);
    apq8064_pcie_update_irq(s);
}

static void apq8064_pcie_init(Object *obj)
{
    APQ8064PCIeState *s = APQ8064_PCIE(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->dbi_mr, obj, &dbi_ops, s, "apq8064-pcie.dbi",
                          APQ8064_PCIE_REG_SIZE);
    memory_region_init_io(&s->elbi_mr, obj, &elbi_ops, s, "apq8064-pcie.elbi",
                          APQ8064_PCIE_REG_SIZE);
    memory_region_init_io(&s->parf_mr, obj, &parf_ops, s, "apq8064-pcie.parf",
                          APQ8064_PCIE_REG_SIZE);
    memory_region_init_io(&s->axi_mr, obj, &axi_ops, s, "apq8064-pcie.axi",
                          APQ8064_PCIE_AXI_SIZE);
    sysbus_init_mmio(sbd, &s->dbi_mr);
    sysbus_init_mmio(sbd, &s->elbi_mr);
    sysbus_init_mmio(sbd, &s->parf_mr);
    sysbus_init_mmio(sbd, &s->axi_mr);
    sysbus_init_irq(sbd, &s->msi_irq);
    mhi2_rcc_ep_init(&s->ep, DEVICE(obj), apq8064_pcie_msi, s);
}

static void apq8064_pcie_realize(DeviceState *dev, Error **errp)
{
    mhi2_rcc_ep_realize(&APQ8064_PCIE(dev)->ep, TYPE_APQ8064_PCIE, errp);
}

static const Property apq8064_pcie_properties[] = {
    DEFINE_NIC_PROPERTIES(APQ8064PCIeState, ep.conf),
    DEFINE_PROP_STRING("dvd-drive", APQ8064PCIeState, ep.ata_drive),
};

static const VMStateDescription vmstate_apq8064_pcie_atu = {
    .name = "apq8064-pcie/atu",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl1, APQ8064PCIeATU),
        VMSTATE_UINT32(ctrl2, APQ8064PCIeATU),
        VMSTATE_UINT32(lbase, APQ8064PCIeATU),
        VMSTATE_UINT32(ubase, APQ8064PCIeATU),
        VMSTATE_UINT32(limit, APQ8064PCIeATU),
        VMSTATE_UINT32(ltarget, APQ8064PCIeATU),
        VMSTATE_UINT32(utarget, APQ8064PCIeATU),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_apq8064_pcie = {
    .name = TYPE_APQ8064_PCIE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(dbi, APQ8064PCIeState, APQ8064_PCIE_REG_SIZE / 4),
        VMSTATE_UINT32_ARRAY(elbi, APQ8064PCIeState,
                             APQ8064_PCIE_REG_SIZE / 4),
        VMSTATE_UINT32_ARRAY(parf, APQ8064PCIeState,
                             APQ8064_PCIE_REG_SIZE / 4),
        VMSTATE_UINT32(viewport, APQ8064PCIeState),
        VMSTATE_STRUCT_ARRAY(atu, APQ8064PCIeState, APQ8064_PCIE_ATU_REGIONS,
                             1, vmstate_apq8064_pcie_atu, APQ8064PCIeATU),
        VMSTATE_UINT32_ARRAY(msi_enable, APQ8064PCIeState,
                             APQ8064_PCIE_MSI_GROUPS),
        VMSTATE_UINT32_ARRAY(msi_mask, APQ8064PCIeState,
                             APQ8064_PCIE_MSI_GROUPS),
        VMSTATE_UINT32_ARRAY(msi_status, APQ8064PCIeState,
                             APQ8064_PCIE_MSI_GROUPS),
        VMSTATE_BOOL(link_up, APQ8064PCIeState),
        VMSTATE_STRUCT(ep, APQ8064PCIeState, 1, vmstate_mhi2_rcc_ep,
                       MHI2RCCEndpoint),
        VMSTATE_END_OF_LIST()
    }
};

static void apq8064_pcie_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, apq8064_pcie_reset);
    dc->realize = apq8064_pcie_realize;
    dc->vmsd = &vmstate_apq8064_pcie;
    device_class_set_props(dc, apq8064_pcie_properties);
}

static const TypeInfo apq8064_pcie_info = {
    .name = TYPE_APQ8064_PCIE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(APQ8064PCIeState),
    .instance_init = apq8064_pcie_init,
    .class_init = apq8064_pcie_class_init,
};

static void apq8064_pcie_register_types(void)
{
    type_register_static(&apq8064_pcie_info);
}

type_init(apq8064_pcie_register_types)
