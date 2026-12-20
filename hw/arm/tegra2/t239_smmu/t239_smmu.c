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
 *   0x008  INVALIDATE    64-bit write: bit n set = STREAM[n]'s tables
 *                        changed. Device models walk the tables on every
 *                        access; models that mirror a stream's mappings (the
 *                        ADSP's bus) rebuild their copy.
 *   0x100 + 8 * n        STREAM[n], n = svc::DeviceName (0..63), 64-bit:
 *                        bit 0 valid, bits 47:12 root table physical address.
 *                        0 = device not attached: its DMA faults.
 *
 * Tables: three levels of 512 64-bit entries over a 39-bit device address,
 * 4 KiB pages only. Entry bit 0 valid, bit 1 read, bit 2 write,
 * bits 47:12 next table or page. Tables are walked on every access (no
 * TLB of our own); the kernel writes INVALIDATE after it changes them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "exec/address-spaces.h"
#include "exec/memory.h"
#include "sysemu/dma.h"
#include "t239_smmu.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239SmmuState, T239_SMMU)

#define T239_SMMU_ID       0x54325331
#define T239_SMMU_VERSION  1
#define REG_INVALIDATE     0x008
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

/* Drop cached translations of a stream (emulated CPUs' TLBs). */
static void t239_smmu_invalidate(T239SmmuStream *st)
{
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = {
            .target_as = &address_space_memory,
            .iova = 0,
            .translated_addr = 0,
            .addr_mask = (1ULL << ADDRESS_BITS) - 1,
            .perm = IOMMU_NONE,
        },
    };

    memory_region_notify_iommu(&st->iommu, 0, event);
}

static void t239_smmu_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    T239SmmuState *s = opaque;

    if (offset == REG_INVALIDATE || offset == REG_INVALIDATE + 4) {
        uint64_t mask = size == 8 ? value : (offset & 4) ? value << 32 : (uint32_t)value;

        for (int i = 0; i < T239_SMMU_STREAMS; i++) {
            if ((mask >> i) & 1) {
                t239_smmu_invalidate(&s->streams[i]);
            }
        }
        return;
    }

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
        if (s->stream[n] != old) {
            t239_smmu_invalidate(&s->streams[n]);
        }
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

void t239_smmu_walk(DeviceState *smmu, int device_name,
                    void (*fn)(void *opaque, uint64_t iova, uint64_t pa, uint64_t size),
                    void *opaque)
{
    T239SmmuState *s = T239_SMMU(smmu);
    uint64_t root = s->stream[device_name];
    uint64_t run_iova = 0, run_pa = 0, run_size = 0;

    if (!(root & ENTRY_VALID)) {
        return;
    }
    for (unsigned i0 = 0; i0 < 512; i0++) {
        uint64_t e0 = ldq_le_phys(&address_space_memory, (root & ENTRY_ADDRESS) + i0 * 8);
        if (!(e0 & ENTRY_VALID)) {
            continue;
        }
        for (unsigned i1 = 0; i1 < 512; i1++) {
            uint64_t e1 = ldq_le_phys(&address_space_memory, (e0 & ENTRY_ADDRESS) + i1 * 8);
            if (!(e1 & ENTRY_VALID)) {
                continue;
            }
            for (unsigned i2 = 0; i2 < 512; i2++) {
                uint64_t e2 = ldq_le_phys(&address_space_memory, (e1 & ENTRY_ADDRESS) + i2 * 8);
                uint64_t iova = ((uint64_t)i0 << 30) | ((uint64_t)i1 << 21) | ((uint64_t)i2 << 12);
                uint64_t pa = e2 & ENTRY_ADDRESS;

                if (!(e2 & ENTRY_VALID)) {
                    continue;
                }
                if (run_size && iova == run_iova + run_size && pa == run_pa + run_size) {
                    run_size += 0x1000;
                    continue;
                }
                if (run_size) {
                    fn(opaque, run_iova, run_pa, run_size);
                }
                run_iova = iova;
                run_pa = pa;
                run_size = 0x1000;
            }
        }
    }
    if (run_size) {
        fn(opaque, run_iova, run_pa, run_size);
    }
}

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

static int t239_smmu_post_load(void *opaque, int version_id)
{
    T239SmmuState *s = opaque;

    /* Tell mirrors of the stream mappings (the ADSP's bus) to rebuild. */
    for (int i = 0; i < T239_SMMU_STREAMS; i++) {
        t239_smmu_invalidate(&s->streams[i]);
    }
    return 0;
}

static const VMStateDescription vmstate_t239_smmu = {
    .name = "t239-smmu",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = t239_smmu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64_ARRAY(stream, T239SmmuState, T239_SMMU_STREAMS),
        VMSTATE_END_OF_LIST()
    },
};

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
    dc->vmsd = &vmstate_t239_smmu;
}

static int t239_smmu_attrs_to_index(IOMMUMemoryRegion *iommu, MemTxAttrs attrs)
{
    return 0;
}

static void t239_smmu_iommu_class_init(ObjectClass *klass, void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(klass);

    imrc->translate = t239_smmu_translate;
    /* Called unconditionally when a CPU (the ADSP) accesses memory through us. */
    imrc->attrs_to_index = t239_smmu_attrs_to_index;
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
