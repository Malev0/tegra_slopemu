/*
 * NVIDIA T239 PCIe root complex (DesignWare core with Tegra "APPL" glue,
 * the Tegra234 arrangement).
 *
 * Regions (C1 shown; C2 and C3 follow the same pattern):
 *   APPL   0x14100000  application/glue registers (DM type, DBI and iATU
 *                      base, LTSSM enable, link status, interrupts)
 *   DBI    0x30080000  the root port's own configuration space and the
 *                      DesignWare port logic registers
 *   iATU   0x30040000  unrolled address translation unit
 *   CFG    0x30000000  downstream configuration window
 *
 * No endpoint is modelled: the LTSSM stays in Detect and the link never
 * comes up, as with an empty slot. Downstream configuration reads return
 * all ones. Register writes are kept; read-only fields of the root port's
 * header are writable while MISC_CONTROL_1.DBI_RO_WR_EN is set, as in the
 * DesignWare core.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/pci/pci_regs.h"
#include "hw/pci/pci_ids.h"
#include "t239_pcie.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239PcieState, T239_PCIE)

#define APPL_SIZE  0x20000
#define DBI_SIZE   0x1000
#define ATU_SIZE   0x1000
#define CFG_SIZE   0x40000

/* APPL */
#define APPL_CTRL              0x004
#define APPL_CTRL_LTSSM_EN     (1u << 7)
#define APPL_LINK_STATUS       0x0cc
#define APPL_DEBUG             0x0d0

/* DBI: root port configuration space layout */
#define CAP_PM        0x40
#define CAP_MSI       0x50
#define CAP_PCIE      0x70
#define ECAP_AER      0x100
#define ECAP_L1SS     0x148
#define ECAP_END      0x158

/* DBI: DesignWare port logic */
#define PL_MISC_CONTROL_1      0x8bc
#define PL_DBI_RO_WR_EN        (1u << 0)

struct T239PcieState {
    SysBusDevice parent_obj;

    MemoryRegion appl_mr, dbi_mr, atu_mr, cfg_mr;
    qemu_irq irq;

    uint32_t controller;     /* 1..3, for the log */
    uint32_t lanes;

    uint32_t appl[APPL_SIZE / 4];
    uint32_t dbi[DBI_SIZE / 4];
    uint32_t atu[ATU_SIZE / 4];
};

static void dbi_set(T239PcieState *s, unsigned off, unsigned size, uint32_t v)
{
    uint32_t *w = &s->dbi[off / 4];
    unsigned shift = (off & 3) * 8;
    uint32_t mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1) << shift;

    *w = (*w & ~mask) | ((v << shift) & mask);
}

static void t239_pcie_reset(DeviceState *dev)
{
    T239PcieState *s = T239_PCIE(dev);

    memset(s->appl, 0, sizeof(s->appl));
    memset(s->dbi, 0, sizeof(s->dbi));
    memset(s->atu, 0, sizeof(s->atu));

    /* Type 1 header: NVIDIA root port. */
    dbi_set(s, PCI_VENDOR_ID, 2, 0x10de);
    dbi_set(s, PCI_DEVICE_ID, 2, 0x229a);
    dbi_set(s, PCI_STATUS, 2, PCI_STATUS_CAP_LIST);
    dbi_set(s, PCI_REVISION_ID, 1, 0xa1);
    dbi_set(s, PCI_CLASS_PROG, 1, 0x00);
    dbi_set(s, PCI_CLASS_DEVICE, 2, PCI_CLASS_BRIDGE_PCI);
    dbi_set(s, PCI_HEADER_TYPE, 1, PCI_HEADER_TYPE_BRIDGE);
    dbi_set(s, PCI_CAPABILITY_LIST, 1, CAP_PM);

    /* Power management. */
    dbi_set(s, CAP_PM + PCI_CAP_LIST_ID, 1, PCI_CAP_ID_PM);
    dbi_set(s, CAP_PM + PCI_CAP_LIST_NEXT, 1, CAP_MSI);
    dbi_set(s, CAP_PM + PCI_PM_PMC, 2, 0x5bc3);

    /* MSI, 64-bit, per-vector masking. */
    dbi_set(s, CAP_MSI + PCI_CAP_LIST_ID, 1, PCI_CAP_ID_MSI);
    dbi_set(s, CAP_MSI + PCI_CAP_LIST_NEXT, 1, CAP_PCIE);
    dbi_set(s, CAP_MSI + PCI_MSI_FLAGS, 2, PCI_MSI_FLAGS_64BIT | PCI_MSI_FLAGS_MASKBIT);

    /* PCI Express, root port, link down. */
    dbi_set(s, CAP_PCIE + PCI_CAP_LIST_ID, 1, PCI_CAP_ID_EXP);
    dbi_set(s, CAP_PCIE + PCI_CAP_LIST_NEXT, 1, 0);
    dbi_set(s, CAP_PCIE + PCI_EXP_FLAGS, 2, 0x2 | (PCI_EXP_TYPE_ROOT_PORT << 4) | PCI_EXP_FLAGS_SLOT);
    dbi_set(s, CAP_PCIE + PCI_EXP_DEVCAP, 4, 0x00008001);         /* 256-byte payload, RBER */
    dbi_set(s, CAP_PCIE + PCI_EXP_LNKCAP, 4,
            4 |                                  /* 16 GT/s */
            (s->lanes << 4) |                    /* maximum width */
            PCI_EXP_LNKCAP_DLLLARC |             /* reports data link layer active */
            PCI_EXP_LNKCAP_LBNC |
            (s->controller << 24));              /* port number */
    dbi_set(s, CAP_PCIE + PCI_EXP_LNKSTA, 2, 1); /* 2.5 GT/s, width 0, not active */
    dbi_set(s, CAP_PCIE + PCI_EXP_SLTCAP, 4, 0);
    dbi_set(s, CAP_PCIE + PCI_EXP_DEVCAP2, 4, 0x0000081f);
    dbi_set(s, CAP_PCIE + PCI_EXP_LNKCAP2, 4, 0x1e);              /* 2.5 to 16 GT/s */

    /* Extended capabilities: AER, then L1 PM substates. */
    s->dbi[ECAP_AER / 4] = PCI_EXT_CAP_ID_ERR | (2 << 16) | (ECAP_L1SS << 20);
    s->dbi[ECAP_L1SS / 4] = PCI_EXT_CAP_ID_L1SS | (1 << 16) | (0 << 20);
    s->dbi[(ECAP_L1SS + PCI_L1SS_CAP) / 4] = PCI_L1SS_CAP_PCIPM_L1_1 | PCI_L1SS_CAP_PCIPM_L1_2 |
                                             PCI_L1SS_CAP_ASPM_L1_1 | PCI_L1SS_CAP_ASPM_L1_2 |
                                             PCI_L1SS_CAP_L1_PM_SS | (0x28 << 8) | (0x1 << 16) | (0x5 << 19);
}

/* --- APPL ---------------------------------------------------------------- */

static uint64_t t239_pcie_appl_read(void *opaque, hwaddr off, unsigned size)
{
    T239PcieState *s = opaque;

    switch (off) {
    case APPL_LINK_STATUS:
        return 0;            /* RDLH link down */
    case APPL_DEBUG:
        return 0;            /* LTSSM in Detect.Quiet */
    default:
        return s->appl[off / 4];
    }
}

static void t239_pcie_appl_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239PcieState *s = opaque;
    uint32_t old = s->appl[off / 4];

    s->appl[off / 4] = v;
    if (off == APPL_CTRL && (v & APPL_CTRL_LTSSM_EN) && !(old & APPL_CTRL_LTSSM_EN)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "t239-pcie: C%u LTSSM enabled; no endpoint, the link stays down\n",
                      s->controller);
    }
}

static const MemoryRegionOps t239_pcie_appl_ops = {
    .read = t239_pcie_appl_read,
    .write = t239_pcie_appl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* --- DBI ----------------------------------------------------------------- */

static bool dbi_read_only(T239PcieState *s, unsigned off)
{
    if (s->dbi[PL_MISC_CONTROL_1 / 4] & PL_DBI_RO_WR_EN) {
        return false;
    }
    /* IDs, class/revision, header type, capability pointers and headers. */
    return off < 0x04 || off == 0x08 || off == PCI_CAPABILITY_LIST ||
           off == ECAP_AER || off == ECAP_L1SS ||
           off == CAP_PCIE + PCI_EXP_LNKCAP || off == (CAP_PCIE + PCI_EXP_LNKCTL);
}

static uint64_t t239_pcie_dbi_read(void *opaque, hwaddr off, unsigned size)
{
    T239PcieState *s = opaque;
    uint32_t v;

    /* The root port has no BARs or expansion ROM. */
    if (off == PCI_BASE_ADDRESS_0 || off == PCI_BASE_ADDRESS_1 || off == PCI_ROM_ADDRESS1) {
        return 0;
    }
    v = s->dbi[off / 4];
    return size == 4 ? v : (v >> ((off & 3) * 8)) & ((1u << (size * 8)) - 1);
}

static void t239_pcie_dbi_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239PcieState *s = opaque;
    unsigned aligned = off & ~3;

    if (aligned == (CAP_PCIE + PCI_EXP_LNKCTL)) {
        /* Link control is writable; link status (upper half) is not. */
        uint32_t cur = s->dbi[aligned / 4];
        uint32_t nv = cur;
        unsigned shift = (off & 3) * 8;
        uint32_t mask = (size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1)) << shift;
        nv = (cur & ~mask) | ((v << shift) & mask);
        s->dbi[aligned / 4] = (nv & 0xffff) | (cur & 0xffff0000);
        return;
    }
    if (dbi_read_only(s, aligned)) {
        return;
    }
    dbi_set(s, off, size, v);
}

static const MemoryRegionOps t239_pcie_dbi_ops = {
    .read = t239_pcie_dbi_read,
    .write = t239_pcie_dbi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* --- iATU ---------------------------------------------------------------- */

static uint64_t t239_pcie_atu_read(void *opaque, hwaddr off, unsigned size)
{
    T239PcieState *s = opaque;

    return s->atu[off / 4];
}

static void t239_pcie_atu_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239PcieState *s = opaque;

    s->atu[off / 4] = v;
}

static const MemoryRegionOps t239_pcie_atu_ops = {
    .read = t239_pcie_atu_read,
    .write = t239_pcie_atu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* --- downstream configuration window ------------------------------------ */

static uint64_t t239_pcie_cfg_read(void *opaque, hwaddr off, unsigned size)
{
    /* Link down: nothing answers. */
    return size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1;
}

static void t239_pcie_cfg_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
}

static const MemoryRegionOps t239_pcie_cfg_ops = {
    .read = t239_pcie_cfg_read,
    .write = t239_pcie_cfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void t239_pcie_init(Object *obj)
{
    T239PcieState *s = T239_PCIE(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->appl_mr, obj, &t239_pcie_appl_ops, s, "t239-pcie-appl", APPL_SIZE);
    memory_region_init_io(&s->dbi_mr, obj, &t239_pcie_dbi_ops, s, "t239-pcie-dbi", DBI_SIZE);
    memory_region_init_io(&s->atu_mr, obj, &t239_pcie_atu_ops, s, "t239-pcie-atu", ATU_SIZE);
    memory_region_init_io(&s->cfg_mr, obj, &t239_pcie_cfg_ops, s, "t239-pcie-cfg", CFG_SIZE);
    sysbus_init_mmio(sbd, &s->appl_mr);
    sysbus_init_mmio(sbd, &s->dbi_mr);
    sysbus_init_mmio(sbd, &s->atu_mr);
    sysbus_init_mmio(sbd, &s->cfg_mr);
    sysbus_init_irq(sbd, &s->irq);
}

static const VMStateDescription vmstate_t239_pcie = {
    .name = "t239-pcie",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(appl, T239PcieState, APPL_SIZE / 4),
        VMSTATE_UINT32_ARRAY(dbi, T239PcieState, DBI_SIZE / 4),
        VMSTATE_UINT32_ARRAY(atu, T239PcieState, ATU_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static Property t239_pcie_props[] = {
    DEFINE_PROP_UINT32("controller", T239PcieState, controller, 1),
    DEFINE_PROP_UINT32("lanes", T239PcieState, lanes, 1),
    DEFINE_PROP_END_OF_LIST(),
};

static void t239_pcie_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->reset = t239_pcie_reset;
    dc->vmsd = &vmstate_t239_pcie;
    device_class_set_props(dc, t239_pcie_props);
    dc->desc = "NVIDIA T239 PCIe root complex (DesignWare)";
}

static const TypeInfo t239_pcie_info = {
    .name = TYPE_T239_PCIE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239PcieState),
    .instance_init = t239_pcie_init,
    .class_init = t239_pcie_class_init,
};

static void t239_pcie_register_types(void)
{
    type_register_static(&t239_pcie_info);
}

type_init(t239_pcie_register_types)
