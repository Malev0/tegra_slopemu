/*
 * T239 research emulator: DMA translation unit (paravirtual)
 *
 * The Switch 2's SMMU is programmed by Nintendo's kernel, which is not
 * available; the emulator runs Mesosphère instead. This device gives that
 * kernel a simple way to translate device DMA, so device models see the
 * device addresses the firmware's drivers program, as they would through
 * the console's SMMU.
 *
 * Registers (little endian):
 *   0x000  ID            "T2S1" (0x54325331), read only
 *   0x004  VERSION       1, read only
 *   0x100 + 8 * n        STREAM[n], n = svc::DeviceName (0..63), 64-bit:
 *                        bit 0 valid, bits 47:12 root table physical address.
 *                        0 = device not attached: its DMA faults.
 *
 * Tables: three levels of 512 64-bit entries over a 39-bit device address,
 * 4 KiB pages only. Entry bit 0 valid, bit 1 read, bit 2 write,
 * bits 47:12 next table or page. Tables are walked on every access (no
 * TLB), so the kernel needs no invalidation.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "exec/address-spaces.h"
#include "exec/memory.h"
#include "sysemu/dma.h"
#include "t239_smmu.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239SmmuState, T239_SMMU)

#define T239_SMMU_ID       0x54325331
#define T239_SMMU_VERSION  1
#define REG_STREAM_TABLE   0x100

#define ENTRY_VALID   (1ULL << 0)
#define ENTRY_READ    (1ULL << 1)
#define ENTRY_WRITE   (1ULL << 2)
#define ENTRY_ADDRESS 0x0000FFFFFFFFF000ULL
#define ADDRESS_BITS  39

typedef struct T239SmmuStream {
    IOMMUMemoryRegion iommu;
    struct T239SmmuState *smmu;
    int device_name;
    uint64_t faults;
} T239SmmuStream;

struct T239SmmuState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    uint64_t stream[T239_SMMU_STREAMS];
    T239SmmuStream streams[T239_SMMU_STREAMS];
};

static IOMMUTLBEntry t239_smmu_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                         IOMMUAccessFlags flag, int iommu_idx)
{
    T239SmmuStream *st = container_of(iommu, T239SmmuStream, iommu);
    T239SmmuState *s = st->smmu;
    IOMMUTLBEntry entry = {
        .target_as = &address_space_memory,
        .iova = addr & ~0xfffULL,
        .translated_addr = 0,
        .addr_mask = 0xfff,
        .perm = IOMMU_NONE,
    };
    const char *why = NULL;
    uint64_t root = s->stream[st->device_name];
    uint64_t table, pte = 0;
    int level;

    if (!(root & ENTRY_VALID)) {
        why = "device not attached";
        goto fault;
    }
    if (addr >> ADDRESS_BITS) {
        why = "address outside the device address range";
        goto fault;
    }

    table = root & ENTRY_ADDRESS;
    for (level = 0; level < 3; level++) {
        unsigned index = (addr >> (30 - 9 * level)) & 0x1ff;
        pte = ldq_le_phys(&address_space_memory, table + index * 8);
        if (!(pte & ENTRY_VALID)) {
            why = "not mapped";
            goto fault;
        }
        table = pte & ENTRY_ADDRESS;
    }

    entry.translated_addr = table;
    entry.perm = (pte & ENTRY_READ ? IOMMU_RO : 0) | (pte & ENTRY_WRITE ? IOMMU_WO : 0);
    if ((flag & entry.perm) != flag) {
        why = "access not permitted";
        goto fault;
    }
    return entry;

fault:
    /* Log the first faults of each device; later ones would flood the log. */
    if (st->faults++ < 16) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "t239-smmu: device %d %s fault at 0x%" HWADDR_PRIx ": %s\n",
                      st->device_name,
                      flag == IOMMU_WO ? "write" : flag == IOMMU_RO ? "read" : "access",
                      addr, why);
    }
    if (why && strcmp(why, "access not permitted") == 0) {
        /* Report the permissions we found; the access itself is refused. */
        return entry;
    }
    entry.perm = IOMMU_NONE;
    return entry;
}

static uint64_t t239_smmu_read(void *opaque, hwaddr offset, unsigned size)
{
    T239SmmuState *s = opaque;

    if (offset == 0x000) {
        return T239_SMMU_ID;
    }
    if (offset == 0x004) {
        return T239_SMMU_VERSION;
    }
    if (offset >= REG_STREAM_TABLE && offset < REG_STREAM_TABLE + 8 * T239_SMMU_STREAMS) {
        unsigned n = (offset - REG_STREAM_TABLE) / 8;
        uint64_t v = s->stream[n];
        if (size == 4) {
            return (offset & 4) ? (v >> 32) : (uint32_t)v;
        }
        return v;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "t239-smmu: read of unknown register 0x%" HWADDR_PRIx "\n", offset);
    return 0;
}

static void t239_smmu_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    T239SmmuState *s = opaque;

    if (offset >= REG_STREAM_TABLE && offset < REG_STREAM_TABLE + 8 * T239_SMMU_STREAMS) {
        unsigned n = (offset - REG_STREAM_TABLE) / 8;
        uint64_t old = s->stream[n];
        if (size == 4) {
            if (offset & 4) {
                s->stream[n] = (old & 0xffffffffULL) | (value << 32);
            } else {
                s->stream[n] = (old & ~0xffffffffULL) | (uint32_t)value;
            }
        } else {
            s->stream[n] = value;
        }
        if (s->stream[n] != old && (s->stream[n] & ENTRY_VALID) != (old & ENTRY_VALID)) {
            qemu_log_mask(LOG_GUEST_ERROR, "t239-smmu: device %u %s (root 0x%" PRIx64 ")\n", n,
                          (s->stream[n] & ENTRY_VALID) ? "attached" : "detached",
                          s->stream[n] & ENTRY_ADDRESS);
        }
        s->streams[n].faults = 0;
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "t239-smmu: write of unknown register 0x%" HWADDR_PRIx "\n", offset);
}

static const MemoryRegionOps t239_smmu_ops = {
    .read = t239_smmu_read,
    .write = t239_smmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

MemoryRegion *t239_smmu_dma_region(DeviceState *smmu, int device_name)
{
    T239SmmuState *s = T239_SMMU(smmu);

    assert(device_name >= 0 && device_name < T239_SMMU_STREAMS);
    return MEMORY_REGION(&s->streams[device_name].iommu);
}

static void t239_smmu_reset(DeviceState *dev)
{
    T239SmmuState *s = T239_SMMU(dev);

    memset(s->stream, 0, sizeof(s->stream));
}

static void t239_smmu_realize(DeviceState *dev, Error **errp)
{
    T239SmmuState *s = T239_SMMU(dev);
    int i;

    memory_region_init_io(&s->mmio, OBJECT(s), &t239_smmu_ops, s, "t239-smmu", T239_SMMU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);

    for (i = 0; i < T239_SMMU_STREAMS; i++) {
        g_autofree char *name = g_strdup_printf("t239-smmu-device-%d", i);
        s->streams[i].smmu = s;
        s->streams[i].device_name = i;
        memory_region_init_iommu(&s->streams[i].iommu, sizeof(s->streams[i].iommu),
                                 TYPE_T239_SMMU_IOMMU_MEMORY_REGION, OBJECT(s), name,
                                 1ULL << ADDRESS_BITS);
    }
}

static void t239_smmu_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_smmu_realize;
    dc->reset = t239_smmu_reset;
    dc->desc = "T239 research emulator DMA translation unit";
}

static void t239_smmu_iommu_class_init(ObjectClass *klass, void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(klass);

    imrc->translate = t239_smmu_translate;
}

static const TypeInfo t239_smmu_types[] = {
    {
        .name = TYPE_T239_SMMU,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(T239SmmuState),
        .class_init = t239_smmu_class_init,
    },
    {
        .name = TYPE_T239_SMMU_IOMMU_MEMORY_REGION,
        .parent = TYPE_IOMMU_MEMORY_REGION,
        .class_init = t239_smmu_iommu_class_init,
    },
};

DEFINE_TYPES(t239_smmu_types)
