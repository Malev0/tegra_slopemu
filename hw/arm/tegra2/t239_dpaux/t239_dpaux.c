/*
 * T239 DPAUX: the DisplayPort AUX channel controller at 0x155c0000 (as on
 * T234). vi2 reaches the dock's DisplayPort-to-HDMI bridge through it.
 *
 * Register offsets follow Linux's drivers/gpu/drm/tegra/dpaux.h (word
 * offsets there, byte offsets here). AUXCTL and AUXSTAT fields follow
 * NVIDIA's published PMGR manual (open-gpu-doc, dev_pmgr.ref.txt), which
 * describes the same AUX engine:
 *   AUXCTL  7:0 CMDLEN, 8 ADDRESS_ONLY, 15:12 CMD, 16 TRANSACTREQ,
 *           22:20 SEMA_REQUEST, 26:24 SEMA_GRANT (read-only), 31 RESET
 *   AUXSTAT 7:0 REPLY_M, 8 TIMEOUT, 9 RX_ERROR, 10 SINKSTAT_ERROR,
 *           11 NO_STOP_ERROR, 19:16 REPLYTYPE, 23:20 AUXCTL_STATE,
 *           28 HPD_STATUS
 *
 * Nothing is attached: the console is undocked. The semaphore is granted
 * to whichever client asks while it is free, hot-plug reads as unplugged
 * and every transaction ends at once with a timeout, as it would with no
 * sink on the wire.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "t239_dpaux.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239DpauxState, T239_DPAUX)

#define DPAUX_SIZE            0x10000

#define DPAUX_INTR_EN_AUX     0x004
#define DPAUX_INTR_AUX        0x014
#define DPAUX_INTR_AUX_DONE   (1u << 3)
#define DPAUX_DP_AUXCTL       0x0b4
#define DPAUX_DP_AUXSTAT      0x0c4

#define AUXCTL_TRANSACTREQ    (1u << 16)
#define AUXCTL_SEMA_REQUEST(v) (((v) >> 20) & 7)
#define AUXCTL_SEMA_GRANT_SHIFT 24
#define AUXCTL_SEMA_GRANT_MASK (7u << AUXCTL_SEMA_GRANT_SHIFT)
#define AUXCTL_RESET          (1u << 31)

#define AUXSTAT_TIMEOUT       (1u << 8)
#define AUXSTAT_W1C           (0xfu << 8) /* TIMEOUT, RX/SINKSTAT/NO_STOP errors */

#define MAX_LOGS              64

struct T239DpauxState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[DPAUX_SIZE / 4];
    unsigned logs;
};

static uint64_t t239_dpaux_read(void *opaque, hwaddr off, unsigned size)
{
    T239DpauxState *s = opaque;

    return s->regs[off / 4];
}

static void auxctl_write(T239DpauxState *s, uint32_t v)
{
    uint32_t grant = s->regs[DPAUX_DP_AUXCTL / 4] & AUXCTL_SEMA_GRANT_MASK;
    uint32_t req = AUXCTL_SEMA_REQUEST(v);
    uint32_t owner = grant >> AUXCTL_SEMA_GRANT_SHIFT;

    /* Semaphore: a request is granted while the AUX channel is free; 0 releases it. */
    if (req == 0) {
        if (owner && s->logs < MAX_LOGS) {
            s->logs++;
            qemu_log_mask(LOG_UNIMP, "t239-dpaux: semaphore released by client %u\n", owner);
        }
        grant = 0;
    } else if (owner == 0) {
        grant = req << AUXCTL_SEMA_GRANT_SHIFT;
        if (s->logs < MAX_LOGS) {
            s->logs++;
            qemu_log_mask(LOG_UNIMP, "t239-dpaux: semaphore granted to client %u\n", req);
        }
    }

    if (v & AUXCTL_TRANSACTREQ) {
        /* No sink: the transaction times out straight away. */
        s->regs[DPAUX_DP_AUXSTAT / 4] = (s->regs[DPAUX_DP_AUXSTAT / 4] & ~0xff00ffu) | AUXSTAT_TIMEOUT;
        s->regs[DPAUX_INTR_AUX / 4] |= DPAUX_INTR_AUX_DONE;
        if (s->logs < MAX_LOGS) {
            s->logs++;
            qemu_log_mask(LOG_UNIMP, "t239-dpaux: transaction cmd %u len %u at 0x%05x: no sink, timeout\n",
                          (v >> 12) & 0xf, (v & 0xff) + 1, s->regs[0x0a4 / 4]);
        }
        v &= ~AUXCTL_TRANSACTREQ;
    }
    s->regs[DPAUX_DP_AUXCTL / 4] = (v & ~AUXCTL_SEMA_GRANT_MASK) | grant;
}

static void t239_dpaux_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239DpauxState *s = opaque;

    switch (off) {
    case DPAUX_DP_AUXCTL:
        auxctl_write(s, v);
        break;
    case DPAUX_DP_AUXSTAT:
        /* Error bits are write-1-to-clear; the rest is read-only. */
        s->regs[off / 4] &= ~((uint32_t)v & AUXSTAT_W1C);
        break;
    case DPAUX_INTR_AUX:
        s->regs[off / 4] &= ~(uint32_t)v; /* write-1-to-clear */
        break;
    default:
        s->regs[off / 4] = v;
        break;
    }
}

static const MemoryRegionOps t239_dpaux_ops = {
    .read = t239_dpaux_read,
    .write = t239_dpaux_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void t239_dpaux_reset(DeviceState *dev)
{
    T239DpauxState *s = T239_DPAUX(dev);

    memset(s->regs, 0, sizeof(s->regs)); /* AUXSTAT HPD_STATUS 0: unplugged */
}

static const VMStateDescription vmstate_t239_dpaux = {
    .name = "t239-dpaux",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, T239DpauxState, DPAUX_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void t239_dpaux_realize(DeviceState *dev, Error **errp)
{
    T239DpauxState *s = T239_DPAUX(dev);

    memory_region_init_io(&s->iomem, OBJECT(dev), &t239_dpaux_ops, s, "t239-dpaux", DPAUX_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static void t239_dpaux_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_dpaux_realize;
    dc->reset = t239_dpaux_reset;
    dc->vmsd = &vmstate_t239_dpaux;
    dc->desc = "T239 DisplayPort AUX controller";
}

static const TypeInfo t239_dpaux_info = {
    .name = TYPE_T239_DPAUX,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239DpauxState),
    .class_init = t239_dpaux_class_init,
};

static void t239_dpaux_register_types(void)
{
    type_register_static(&t239_dpaux_info);
}

type_init(t239_dpaux_register_types)
