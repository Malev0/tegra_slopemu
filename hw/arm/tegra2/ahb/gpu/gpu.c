/*
 * ARM NVIDIA X1 emulation.
 *
 * Copyright (c) yellows8
 *
 *  This program is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License as published by the
 *  Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful, but WITHOUT
 *  ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 *  FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 *  for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, see <http://www.gnu.org/licenses/>.
 */

// Based on tegra2 device code by digetx.

// NOTE: Not intended to render anything.

// Various reg names etc are from linux nvgpu.
// Various method related names are from deko3d.

#include "tegra_common.h"

#include "hw/sysbus.h"
#include "sysemu/dma.h"
#include "qemu/log.h"
#include "qemu/cutils.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"

#include "host1x_syncpts.h"

#include "../host1x/modules/dc/registers/dc.h"
#include "devices.h"

#include "iomap.h"
#include "tegra_trace.h"
#include "write_tracker.h"
#include "sysemu/runstate.h"

#include "../../axi/mc/mc.h"
#include "core/gpu_core.h"

#define TYPE_TEGRA_GPU "tegra.gpu"
#define TEGRA_GPU(obj) OBJECT_CHECK(tegra_gpu, (obj), TYPE_TEGRA_GPU)
#define DEFINE_REG32(reg) reg##_t reg
#define WR_MASKED(r, d, m)  r = (r & ~m##_WRMASK) | (d & m##_WRMASK)

#define TEGRA_GPU_DMA_AS(_expr) ((((uint64_t)(_expr)) & (1ULL << 34)) ? s->dma_as : &address_space_memory)

/* A GP_PUT write to process. */
typedef struct TegraGpuSubmit {
    TegraGpuChannelDesc desc;
    uint32_t get, put;
    uint32_t gp_get_reg; /* index of the channel's GP_GET in regs */
    QSIMPLEQ_ENTRY(TegraGpuSubmit) next;
} TegraGpuSubmit;

typedef struct tegra_gpu_state {
    SysBusDevice parent_obj;

    AddressSpace *dma_as;
    TegraGpuCore *core;
    bool trace_methods;
    bool gl;
    /*
     * Process GPFIFOs on a thread of their own. The GP_PUT write that
     * kicks a channel then only queues the work, rather than running it
     * on the vCPU with the BQL held, which stalls that CPU and the main
     * loop for as long as the GPU takes.
     */
    bool async;
    QemuThread worker;
    QemuMutex queue_lock;
    QemuCond queue_cond;
    QSIMPLEQ_HEAD(, TegraGpuSubmit) queue;
    char *egl_device;
    char *shader_dump_dir;

    qemu_irq irq_stall;
    qemu_irq irq_nonstall;
    MemoryRegion iomem;
    uint32_t regs[0x2000000>>2];
} tegra_gpu;

static const VMStateDescription vmstate_tegra_gpu = {
    .name = TYPE_TEGRA_GPU,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, tegra_gpu, 0x2000000>>2),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * Whether [addr, addr + len) is all RAM. Anything else would be accessed
 * as MMIO, a few bytes at a time and each time under the BQL, which reads
 * of unmapped buffers otherwise do.
 */
static bool tegra_gpu_is_ram(tegra_gpu *s, uint64_t addr, uint64_t len, bool is_write)
{
    AddressSpace *as = TEGRA_GPU_DMA_AS(addr);

    RCU_READ_LOCK_GUARD();
    while (len) {
        hwaddr xlat, plen = len;
        MemoryRegion *mr = address_space_translate(as, addr, &xlat, &plen, is_write,
                                                   MEMTXATTRS_UNSPECIFIED);

        if (!memory_region_is_ram(mr) || plen == 0) {
            return false;
        }
        addr += plen;
        len -= plen;
    }
    return true;
}

static bool tegra_gpu_host_phys_read(void *opaque, uint64_t addr, void *buf, uint64_t len)
{
    tegra_gpu *s = opaque;
    AddressSpace *as = TEGRA_GPU_DMA_AS(addr);
    uint8_t *out = buf;

    RCU_READ_LOCK_GUARD();
    while (len) {
        hwaddr xlat, plen = len;
        MemoryRegion *mr = address_space_translate(as, addr, &xlat, &plen, false,
                                                   MEMTXATTRS_UNSPECIFIED);

        if (!memory_region_is_ram(mr) || plen == 0) {
            return false;
        }
        memcpy(out, (uint8_t *)memory_region_get_ram_ptr(mr) + xlat, plen);
        addr += plen;
        out += plen;
        len -= plen;
    }
    return true;
}

static bool tegra_gpu_host_phys_write(void *opaque, uint64_t addr, const void *buf, uint64_t len)
{
    tegra_gpu *s = opaque;

    /* Through the memory API, which marks the pages dirty and drops stale TBs. */
    return tegra_gpu_is_ram(s, addr, len, true) &&
           dma_memory_write(TEGRA_GPU_DMA_AS(addr), addr, buf, len,
                            MEMTXATTRS_UNSPECIFIED) == MEMTX_OK;
}

static void *tegra_gpu_host_phys_ram_ptr(void *opaque, uint64_t addr, uint64_t len, bool is_write)
{
    tegra_gpu *s = opaque;
    AddressSpace *as = TEGRA_GPU_DMA_AS(addr);
    hwaddr xlat, plen = len;

    RCU_READ_LOCK_GUARD();
    MemoryRegion *mr = address_space_translate(as, addr, &xlat, &plen, is_write,
                                               MEMTXATTRS_UNSPECIFIED);
    if (!memory_region_is_ram(mr) || plen < len) {
        return NULL;
    }
    if (is_write) {
        memory_region_set_dirty(mr, xlat, len);
    }
    return (uint8_t *)memory_region_get_ram_ptr(mr) + xlat;
}

static uint64_t tegra_gpu_host_write_seq(void *opaque, uint64_t addr, uint64_t len)
{
    tegra_gpu *s = opaque;

    return tegra_write_seq(TEGRA_GPU_DMA_AS(addr), addr, len);
}

static void tegra_gpu_host_syncpt_incr(void *opaque, uint32_t id)
{
    /* The worker thread raises host1x interrupts with the BQL, too. */
    if (bql_locked()) {
        host1x_incr_syncpt(id);
    } else {
        bql_lock();
        host1x_incr_syncpt(id);
        bql_unlock();
    }
}

/* A paused VM is inspected (gdb, memory dumps): show what the GPU rendered. */
static void tegra_gpu_vm_state_changed(void *opaque, bool running, RunState state)
{
    if (!running) {
        tegra_gpu_flush_all();
    }
}

static void *tegra_gpu_worker(void *opaque)
{
    tegra_gpu *s = opaque;

    rcu_register_thread();
    qemu_mutex_lock(&s->queue_lock);
    for (;;) {
        TegraGpuSubmit *submit;

        while (QSIMPLEQ_EMPTY(&s->queue)) {
            qemu_cond_wait(&s->queue_cond, &s->queue_lock);
        }
        submit = QSIMPLEQ_FIRST(&s->queue);
        QSIMPLEQ_REMOVE_HEAD(&s->queue, next);
        qemu_mutex_unlock(&s->queue_lock);

        tegra_gpu_core_submit(s->core, &submit->desc, submit->get, submit->put);
        qatomic_set(&s->regs[submit->gp_get_reg], submit->put);
        g_free(submit);

        qemu_mutex_lock(&s->queue_lock);
    }
    return NULL;
}

static void tegra_gpu_host_log(void *opaque, const char *msg)
{
    qemu_log("%s\n", msg);
}

/* Returns false if the work was queued and GP_GET advances later. */
static bool tegra_gpu_process_gpfifo(tegra_gpu *s, uint32_t channel_id,
                                     uint32_t original_value, uint32_t value,
                                     uint32_t gp_get_reg)
{
    uint32_t ccsr = s->regs[(0x00800000 + channel_id*8)>>2]; // ccsr_channel_inst

    if (ccsr & 0x80000000) { // ccsr_channel_inst_bind_true_f
        dma_addr_t inst_ptr = (((dma_addr_t)ccsr) & 0xFFFFFFF) << 12;

        uint32_t inst[134]={};
        uint32_t *gp_base = &inst[18]; // ram_fc_gp_base/ram_fc_gp_base_hi_w
        uint32_t *page_dir_base = &inst[128]; // ram_in_page_dir_base_lo_w/ram_in_page_dir_base_hi_w

        if (dma_memory_read(TEGRA_GPU_DMA_AS(inst_ptr), inst_ptr,
                            inst, sizeof(inst),
                            MEMTXATTRS_UNSPECIFIED) == MEMTX_OK) {
            dma_addr_t gpfifo_base = gp_base[0] & (0x1FFFFFFF << 3);
            gpfifo_base |= ((dma_addr_t)gp_base[1] & 0xFF) << 32;

            dma_addr_t gpfifo_entries = (gp_base[1] >> 16) & 0x1F; // pbdma_gp_base_hi_limit2_f
            gpfifo_entries = 1<<gpfifo_entries;

            dma_addr_t pdb = page_dir_base[0] & (0xFFFFF << 12);
            pdb |= ((dma_addr_t)page_dir_base[1] & 0xFF) << 32;

            bool big_page_size = (page_dir_base[0] & 0x800) == 0; // big_page_size. Bit clear for 128kb, set for 64kb.

            TegraGpuChannelDesc desc = {
                .id = channel_id,
                .gpfifo_base = gpfifo_base,
                .gpfifo_entries = gpfifo_entries,
                .pdb = pdb,
                .big_page_64k = !big_page_size,
            };

            if (s->async) {
                TegraGpuSubmit *submit = g_new0(TegraGpuSubmit, 1);

                submit->desc = desc;
                submit->get = original_value;
                submit->put = value;
                submit->gp_get_reg = gp_get_reg;
                qemu_mutex_lock(&s->queue_lock);
                QSIMPLEQ_INSERT_TAIL(&s->queue, submit, next);
                qemu_cond_signal(&s->queue_cond);
                qemu_mutex_unlock(&s->queue_lock);
                return false;
            }
            tegra_gpu_core_submit(s->core, &desc, original_value, value);
        }
    }
    return true;
}

static uint64_t tegra_gpu_priv_read(void *opaque, hwaddr offset,
                                     unsigned size)
{
    tegra_gpu *s = opaque;
    uint64_t ret = 0;

    if (offset+size <= sizeof(s->regs))
        ret = s->regs[offset/sizeof(uint32_t)] & ((1ULL<<size*8)-1);

    TRACE_READ(s->iomem.addr, offset, ret);

    return ret;
}

static void tegra_gpu_priv_write(void *opaque, hwaddr offset,
                                  uint64_t value, unsigned size)
{
    tegra_gpu *s = opaque;

    TRACE_WRITE(s->iomem.addr, offset, 0, value);

    // NOTE: Mailbox-ret values for sizes below are dummy values, not the proper values from hardware.

    if (offset+size <= sizeof(s->regs)) {
        if (offset < 4) return; // Ignore id reg.

        if (offset == 0x2638) {
            s->regs[offset>>2] = value;

            s->regs[0x00002a00>>2] |= value;
            if (s->regs[0x00002a00>>2])
                TRACE_IRQ_RAISE(s->iomem.addr, s->irq_nonstall);
            s->regs[0x20290>>2] = 0;
        }
        else if (offset == 0x00002a00) { // fifo_intr_runlist_r
            s->regs[offset>>2] &= ~value;
            if (s->regs[offset>>2] == 0)
                TRACE_IRQ_LOWER(s->iomem.addr, s->irq_nonstall);
            return;
        }

        uint32_t original_value = s->regs[offset/sizeof(uint32_t)];

        s->regs[offset/sizeof(uint32_t)] = (s->regs[offset/sizeof(uint32_t)] & ~((1ULL<<size*8)-1)) | value;

        if ((offset == 0x00070000 || offset == 0x00070004 || offset == 0x00070010) && (value & BIT(0))) // flush_fb_flush/flush_l2_system_invalidate/flush_l2_flush_dirty_r pending
            s->regs[offset>>2] &= ~(BIT(0) | BIT(1)); // Clear pending (from busy) and outstanding.
        else if (offset == 0x100C80 && (value & BIT(12)))
            s->regs[offset>>2] |= 0x1<<16;
        else if (offset == 0x100C80+0x3C && (value & BIT(31)))
            s->regs[0x100C80>>2] |= BIT(15);
        else if (offset == 0x10A004 && (value & BIT(4)))
            s->regs[0x10A008>>2] &= ~BIT(4);
        else if (offset == 0x10A100 && (value & BIT(1))) {
            s->regs[offset>>2] |= BIT(4);
            s->regs[0x10A040>>2] = 0;
        }
        else if (offset == 0x137014 && (value & BIT(30)))
            s->regs[offset>>2] |= BIT(31);
        else if (offset == 0x13701C && (value & BIT(31)))
            s->regs[0x1328A0>>2] |= BIT(24);
        else if (offset == 0x409130 && (value & BIT(1)))
            s->regs[0x409800>>2] = 0x1; // gr_fecs_ctxsw_mailbox(0) = eUcodeHandshakeInitComplete
        else if (offset == 0x409400 && (value & BIT(12)))
            s->regs[offset>>2] &= ~BIT(12);
        else if (offset == 0x409504) { // gr_fecs_method_push
            if (value == 0x00000004) { // gr_fecs_method_push_adr_halt_pipeline_v
                s->regs[(0x409800+(1*4))>>2] = 0x1; // gr_fecs_ctxsw_mailbox(1) = gr_fecs_ctxsw_mailbox_value_pass_v
            }
            else if (value == 0x00000003) { // gr_fecs_method_push_adr_bind_pointer_v
                s->regs[(0x409800+(0*4))>>2] = 0x10; // gr_fecs_ctxsw_mailbox(0)
            }
            else if (value == 0x00000009) { // gr_fecs_method_push_adr_wfi_golden_save_v
                s->regs[(0x409800+(0*4))>>2] = 0x1; // gr_fecs_ctxsw_mailbox(0)
            }
            else if (value == 0x00000015) { // gr_fecs_method_push_adr_restore_golden_v
                s->regs[(0x409800+(0*4))>>2] = 0x1; // gr_fecs_ctxsw_mailbox(0) = gr_fecs_ctxsw_mailbox_value_pass_v
            }
            else if (value == 0x00000010 || value == 0x00000016 || value == 0x00000025) { // gr_fecs_method_push_adr_discover_image_size_v, gr_fecs_method_push_adr_discover_zcull_image_size_v, gr_fecs_method_push_adr_discover_pm_image_size_v
                s->regs[(0x409800+(0*4))>>2] = 0x1; // gr_fecs_ctxsw_mailbox(0)
                //if (value == 0x00000010) s->regs[(0x409800+(0*4))>>2] = 0x4;
                // NOTE: These use the mailbox ret as size values.
            }
            else if (value == 0x00000030) { // gr_fecs_method_push_adr_discover_reglist_image_size_v
                s->regs[(0x409800+(0*4))>>2] = 0x1; // gr_fecs_ctxsw_mailbox(0)
                // NOTE: Mailbox ret is used as a size value.
            }
            else if (value == 0x00000031 || value == 0x00000032) { // gr_fecs_method_push_adr_set_reglist_bind_instance_v, gr_fecs_method_push_adr_set_reglist_virtual_address_v
                s->regs[(0x409800+(4*4))>>2] = 0x1; // gr_fecs_ctxsw_mailbox(4)
            }
            else if (value == 0x00000038 || value == 0x00000038) { // gr_fecs_method_push_adr_stop_ctxsw_v, gr_fecs_method_push_adr_start_ctxsw_v
                s->regs[(0x409800+(1*4))>>2] = 0x1; // gr_fecs_ctxsw_mailbox(1) = gr_fecs_ctxsw_mailbox_value_pass_v
            }
        }
        else if ((offset == 0x409A10 || offset == 0x409B00) && (value & 0x1F))
            s->regs[offset>>2] &= ~0x1F;
        else if ((s->regs[0x2254>>2] & 0x10000000)) { // fifo_bar1_base fifo_bar1_base_valid_true_f
            uint32_t base = (s->regs[0x2254>>2] & 0xFFFFFFF)<<12;
            base+= 0x1000000;
            size_t num_channels = 0x80;
            size_t entrysize = 1<<9;
            if (offset >= base && offset < base+num_channels*entrysize) {
                if (((offset - base) & (entrysize-1)) == 35*4) { // ram_userd_gp_put_w (GPFIFO)
                    uint32_t channel_id = (offset - base) / entrysize;
                    uint32_t gp_get_reg = (base + channel_id*entrysize + 34*4)>>2; // ram_userd_gp_get_w

                    if (tegra_gpu_process_gpfifo(s, channel_id, original_value, value,
                                                 gp_get_reg)) {
                        s->regs[gp_get_reg] = value;
                    }
                }
            }
        }
    }
}

static void tegra_gpu_priv_reset(DeviceState *dev)
{
    tegra_gpu *s = TEGRA_GPU(dev);

    /* Drop queued work; waiting for the worker could deadlock on the BQL. */
    if (s->async) {
        qemu_mutex_lock(&s->queue_lock);
        while (!QSIMPLEQ_EMPTY(&s->queue)) {
            TegraGpuSubmit *submit = QSIMPLEQ_FIRST(&s->queue);

            QSIMPLEQ_REMOVE_HEAD(&s->queue, next);
            g_free(submit);
        }
        qemu_mutex_unlock(&s->queue_lock);
    }

    memset(s->regs, 0, sizeof(s->regs));

    s->regs[0x0] = tegra_board >= TEGRAX1PLUS_BOARD ? 0x12E000A1 : 0x12B000A1;

    s->regs[0x1010000>>2] = 0x33;

    // TODO: Use actual values from hardware?
    s->regs[0x120074>>2] = 0x1;
    s->regs[0x120078>>2] = 0x1;
    s->regs[0x22430>>2] = 0x1;
    s->regs[0x22434>>2] = 0x1;
    s->regs[0x22438>>2] = 0x1;
}

static const MemoryRegionOps tegra_gpu_mem_ops = {
    .read = tegra_gpu_priv_read,
    .write = tegra_gpu_priv_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static void tegra_gpu_priv_realize(DeviceState *dev, Error **errp)
{
    tegra_gpu *s = TEGRA_GPU(dev);

    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq_stall);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq_nonstall);

    memory_region_init_io(&s->iomem, OBJECT(dev), &tegra_gpu_mem_ops, s,
                          TYPE_TEGRA_GPU, sizeof(s->regs));
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);

    s->dma_as = tegra_mc_get_iommu_address_space(TegraIommuDeviceName_Gpub, NULL);

    TegraGpuHost host = {
        .opaque = s,
        .phys_read = tegra_gpu_host_phys_read,
        .phys_write = tegra_gpu_host_phys_write,
        .phys_ram_ptr = tegra_gpu_host_phys_ram_ptr,
        .write_seq = tegra_gpu_host_write_seq,
        .syncpt_incr = tegra_gpu_host_syncpt_incr,
        .log = tegra_gpu_host_log,
    };
    s->core = tegra_gpu_core_new(&host);
    if (s->gl) {
        g_autofree char *cache = g_build_filename(g_get_user_cache_dir(), "switch2slopemu",
                                                  "shaders", NULL);

        tegra_gpu_core_set_shader_cache_dir(s->core, cache);
        tegra_gpu_core_init_gl(s->core, s->egl_device);
    }
    tegra_gpu_core_set_shader_dump_dir(s->core, s->shader_dump_dir);
    tegra_gpu_core_set_trace(s->core, s->trace_methods);
    qemu_add_vm_change_state_handler(tegra_gpu_vm_state_changed, s);

    if (s->async) {
        qemu_mutex_init(&s->queue_lock);
        qemu_cond_init(&s->queue_cond);
        QSIMPLEQ_INIT(&s->queue);
        qemu_thread_create(&s->worker, "tegra-gpu", tegra_gpu_worker, s,
                           QEMU_THREAD_DETACHED);
    }
}

static Property tegra_gpu_properties[] = {
    DEFINE_PROP_BOOL("trace-methods", tegra_gpu, trace_methods, false),
    DEFINE_PROP_BOOL("gl", tegra_gpu, gl, true),
    /* Process GPFIFOs on a thread of their own. */
    DEFINE_PROP_BOOL("async", tegra_gpu, async, true),
    /* DRM node of the host GPU to render with, e.g. /dev/dri/renderD128. */
    DEFINE_PROP_STRING("egl-device", tegra_gpu, egl_device),
    /* Directory to write the GLSL of translated shaders to. */
    DEFINE_PROP_STRING("shader-dump-dir", tegra_gpu, shader_dump_dir),
    DEFINE_PROP_END_OF_LIST(),
};

static void tegra_gpu_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_props(dc, tegra_gpu_properties);
    dc->realize = tegra_gpu_priv_realize;
    dc->vmsd = &vmstate_tegra_gpu;
    dc->reset = tegra_gpu_priv_reset;
}

static const TypeInfo tegra_gpu_info = {
    .name = TYPE_TEGRA_GPU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(tegra_gpu),
    .class_init = tegra_gpu_class_init,
};

static void tegra_gpu_register_types(void)
{
    type_register_static(&tegra_gpu_info);
}

type_init(tegra_gpu_register_types)
