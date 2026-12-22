/*
 * Tegra X1 GM20B GPU core: Maxwell 3D engine (MAXWELL_B).
 *
 * Register layout as in yuzu's video_core/engines/maxwell_3d.h
 * (Copyright 2018 yuzu Emulator Project, GPL-2.0-or-later).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <set>
#include <unordered_map>
#include <utility>

#include "channel.h"
#include "core.h"
#include "draw.h"
#include "engine.h"
#include "i2m.h"
#include "renderer.h"
#include "surface.h"
#include "texture.h"
#include "video_core/textures/astc.h"

namespace tegra_gpu {

namespace {

/* Word offsets. */
enum : uint32_t {
    /* Turing and later: a whole draw in one method, state from the two before it. */
    kDrawControlA = 0x98, /* topology 3:0, instances 9, no base vertex 10 / instance 11 */
    kDrawControlB = 0x99, /* instance count */
    kDrawIndicesFirst = 0x9a,
    kDrawIndicesCount = 0x9b,
    kDrawVerticesFirst = 0x9c,
    kDrawVerticesCount = 0x9d,
    kSyncptAction = 0xb2,
    kVertexBufferFirst = 0x35d,
    kVertexBufferCount = 0x35e,
    kVertexArrayInstanceFirst = 0x485,
    kVertexArrayInstanceSubsequent = 0x486,
    kInlineIndex4x8 = 0x4c0,
    kGlobalBaseVertex = 0x50d,
    kGlobalBaseInstance = 0x50e,
    kDrawInlineIndex = 0x57a,
    kInlineIndex2x16 = 0x57b,
    kDrawEnd = 0x585,
    kDrawBegin = 0x586,
    kIndexBufferAddress = 0x5f2,
    kIndexBufferFormat = 0x5f6,
    kIndexBufferFirst = 0x5f7,
    kIndexBufferCount = 0x5f8,
    kIndexBuffer32First = 0x5f9,
    kIndexBuffer8Subsequent = 0x5fe,
    kRootTableVisibility0 = 0x90, /* 8 tables, 4 bits for each binding group */
    kRootTableSelector = 0x141,   /* table 2:0, byte offset 15:8 */
    kLoadRootTable = 0x142,
    kRenderTarget0 = 0x200, /* 8 targets, 0x10 words each */
    kClearRect = 0x35b,
    kClearColor = 0x360,
    kClearDepth = 0x364,
    kClearStencil = 0x368,
    kScissor0 = 0x380,
    kZeta = 0x3f8,
    kClearControl = 0x43e,
    kTopologyControl = 0x652, /* bit 0: kTopology replaces what draws ask for */
    kTopology = 0x65c,
    kRtControl = 0x487,
    kSamplerBinding = 0x48d,
    kRenderEnableA = 0x554, /* address high, low, mode */
    kRenderEnableC = 0x556,
    kTexSamplerAddress = 0x557,
    kTexSamplerLimit = 0x559,
    kTexHeaderAddress = 0x55d,
    kTexHeaderLimit = 0x55f,
    kPrimitiveRestartEnable = 0x591,
    kVertexStreamInstanced0 = 0x620,
    kVertexStream0 = 0x700, /* 4 words each */
    kVertexStreamLimit0 = 0x7c0, /* 2 words each */
    kVertexStreamSize0 = 0x180, /* Ampere/NVN: SET_VERTEX_STREAM_SIZE_A/B, 2 words each */
    kZetaSize = 0x48a,
    kZetaEnable = 0x54e,
    kClearSurface = 0x674,
    kStencilFrontMask = 0x4e7,
    kClearReportValue = 0x54c,
    kZetaLayer = 0x5e7,
    kReportSemaphoreA = 0x6c0, /* address high */
    kReportSemaphoreC = 0x6c2, /* payload */
    kReportSemaphoreD = 0x6c3, /* operation, triggers */
    kFalcon4 = 0x8c4,
    kPipeline0 = 0x800, /* 6 programs, 0x10 words each */
    kCbSize = 0x8e0,
    kCbAddressHigh = 0x8e1,
    kCbOffset = 0x8e3,
    kCbData0 = 0x8e4, /* 16 words */
    kBindGroup0 = 0x904, /* 5 stages, 8 words each */
    kShadowScratch0 = 0xd00,
    kRasterizeEnable = 0xdf,
    kColorMaskCommon = 0x3e4,
    kDepthTestEnable = 0x4b3,
    kDepthWriteEnable = 0x4ba,
    kStencilEnable = 0x4e0,
    kColorMask0 = 0x680,
};

enum : uint32_t {
    kRtAddressHigh = 0,
    kRtWidth = 2,
    kRtHeight = 3,
    kRtFormat = 4,
    kRtTileMode = 5,
};

class ThreedEngine : public Engine {
public:
    ThreedEngine(Channel &channel, uint32_t class_id) : Engine(channel, class_id), i2m_(channel)
    {
        set_defaults();
    }

protected:
    /*
     * A draw held back to see whether instances follow executes before
     * anything that could change what it draws.
     */
    void before_write(uint32_t method, uint32_t value) override
    {
        if (!draw_pending_) {
            return;
        }
        const bool subsequent_begin = method == kDrawBegin && ((value >> 26) & 3) == 1;
        const bool keeps_state = reg(method) == value && !is_action(method);
        if (!subsequent_begin && method != kDrawEnd && !keeps_state) {
            draw_deferred();
        }
    }

    void on_write(uint32_t method, uint32_t value) override
    {
        if (i2m_.write(*this, method, value)) {
            return;
        }
        if (method >= kCbData0 && method < kCbData0 + 16) {
            const_buffer_data(&value, 1);
            return;
        }
        if (method >= kBindGroup0 && method < kBindGroup0 + 8 * kNumStages &&
            (method - kBindGroup0) % 8 == 0) {
            bind_const_buffer((method - kBindGroup0) / 8, value);
            return;
        }
        if (method >= kRootTableVisibility0 && method < kRootTableVisibility0 + kNumRootTables) {
            show_root_table(method - kRootTableVisibility0);
            return;
        }
        switch (method) {
        case kLoadRootTable:
            load_root_table(value);
            break;
        case kDrawBegin:
            draw_begin(value);
            break;
        case kDrawEnd:
            draw_end();
            break;
        case kIndexBufferCount:
            draw_indexed_ = true;
            break;
        case kIndexBuffer32First ... kIndexBuffer8Subsequent:
            draw_index_small(value, method >= kIndexBuffer32First + 3);
            break;
        case kVertexArrayInstanceFirst:
        case kVertexArrayInstanceSubsequent:
            draw_array_instanced(value, method == kVertexArrayInstanceSubsequent);
            break;
        case kDrawIndicesCount:
        case kDrawVerticesCount:
            if (one_method_draws()) {
                draw_whole(method == kDrawIndicesCount);
            }
            break;
        case kDrawInlineIndex:
            push_inline_indices(value, 32, 1);
            break;
        case kInlineIndex2x16:
            push_inline_indices(value, 16, 2);
            break;
        case kInlineIndex4x8:
            push_inline_indices(value, 8, 4);
            break;
        case kSyncptAction:
            if (value & (1u << 20)) {
                channel_.syncpt_incr(value & 0xfff);
            }
            break;
        case kClearReportValue:
            if (value == 1) {
                samples_passed_ = 0;
            }
            break;
        case kClearSurface:
            if (render_enabled_) {
                clear(value);
            }
            break;
        case kRenderEnableC:
            draw_deferred(); /* the same mode again, but the memory may have changed */
            render_enabled_ = channel_.render_condition(reg64(kRenderEnableA), value);
            break;
        case kReportSemaphoreD:
            report_semaphore(value);
            break;
        case kFalcon4:
            /*
             * Firmware call 4 changes registers that don't matter here.
             * Macros wait for it by polling shadow scratch 0, as in yuzu.
             */
            set_reg(kShadowScratch0, 1);
            break;
        default:
            break;
        }
    }

    size_t on_write_run(uint32_t method, const uint32_t *data, size_t count, bool increment,
                        uint32_t shadow_control) override
    {
        if (const size_t n = i2m_.run_length(method, count, increment)) {
            /* As before_write(): a value that changes the register ends a held draw. */
            const uint32_t old = reg(method);
            if (std::any_of(data, data + n, [old](uint32_t v) { return v != old; })) {
                draw_deferred();
            }
            store_run(method, data, n, increment, shadow_control);
            i2m_.load_run(data, n);
            return n;
        }
        if (method < kCbData0 || method >= kCbData0 + 16) {
            return 0;
        }
        const size_t n = increment ? std::min<size_t>(count, kCbData0 + 16 - method) : count;
        if (reg(kCbOffset) + 4ull * n > UINT32_MAX) {
            return 0; /* the offset wraps: word by word */
        }
        draw_deferred();
        store_run(method, data, n, increment, shadow_control);
        const_buffer_data(data, n);
        return n;
    }

    void flush_pending() override { draw_deferred(); }

    void save_private(SnapWriter &w) const override
    {
        i2m_.save(w);
        w.u32(uint32_t(draw_mode_));
        w.u32(uint32_t(topology_));
        w.boolean(draw_indexed_);
        w.u32(instance_count_);
        w.u32(array_instance_);
        w.boolean(draw_pending_);
        w.u32(uint32_t(pending_.topology));
        w.boolean(pending_.indexed);
        w.u32(pending_.first);
        w.u32(pending_.count);
        w.u32(pending_.instance_count);
        w.u32(pending_.base_vertex);
        w.u32(pending_.base_instance);
        w.u64(pending_.index_address);
        w.u32(pending_.index_format);
        w.vec32(pending_.inline_indices);
        w.vec32(inline_indices_);
        for (uint32_t st = 0; st < kNumStages; st++) {
            for (uint32_t i = 0; i < kNumConstBuffers; i++) {
                w.u64(const_buffers_[st][i].address);
                w.u32(const_buffers_[st][i].size);
            }
        }
        for (const auto &table : root_tables_) {
            for (uint32_t v : table) {
                w.u32(v);
            }
        }
    }

    bool load_private(SnapReader &r) override
    {
        if (!i2m_.load(r)) {
            return false;
        }
        draw_mode_ = r.u32() == uint32_t(DrawMode::InlineIndex) ? DrawMode::InlineIndex
                                                                 : DrawMode::General;
        topology_ = Topology(r.u32());
        draw_indexed_ = r.boolean();
        instance_count_ = r.u32();
        array_instance_ = r.u32();
        draw_pending_ = r.boolean();
        pending_.topology = Topology(r.u32());
        pending_.indexed = r.boolean();
        pending_.first = r.u32();
        pending_.count = r.u32();
        pending_.instance_count = r.u32();
        pending_.base_vertex = r.u32();
        pending_.base_instance = r.u32();
        pending_.index_address = r.u64();
        pending_.index_format = r.u32();
        r.vec32(pending_.inline_indices, size_t(1) << 28);
        r.vec32(inline_indices_, size_t(1) << 28);
        for (uint32_t st = 0; st < kNumStages; st++) {
            for (uint32_t i = 0; i < (r.version < 2 ? 18 : kNumConstBuffers); i++) {
                const_buffers_[st][i].address = r.u64();
                const_buffers_[st][i].size = r.u32();
            }
        }
        if (r.version >= 2) {
            for (uint32_t i = 0; i < kNumRootTables; i++) {
                for (uint32_t &v : root_tables_[i]) {
                    v = r.u32();
                }
                show_root_table(i);
            }
        }
        if (!reg(kRenderEnableC) && !reg64(kRenderEnableA)) {
            set_reg(kRenderEnableC, 1); /* saved before it had a default */
        }
        render_enabled_ = channel_.render_condition(reg64(kRenderEnableA), reg(kRenderEnableC));
        return r.ok();
    }

private:
    enum class DrawMode { General, InlineIndex };

    /*
     * Registers that NVN expects to have these values without writing them,
     * as in yuzu's Maxwell3D::InitializeRegisterDefaults.
     */
    void set_defaults()
    {
        constexpr uint32_t kOne = 0x3f800000; /* 1.0f */
        constexpr uint32_t kBlendAdd = 1, kBlendOne = 2, kBlendZero = 1;
        for (uint32_t i = 0; i < 16; i++) {
            set_default(0x280 + 8 * i + 6, 0x6420); /* viewport swizzle: +X +Y +Z +W */
            set_default(0x300 + 4 * i + 3, kOne);   /* depth range far */
        }
        const uint32_t blend[6] = { kBlendAdd, kBlendOne, kBlendZero, kBlendAdd, kBlendOne,
                                    kBlendZero };
        for (uint32_t k = 0; k < 5; k++) {
            set_default(0x4d0 + k, blend[k]);
        }
        set_default(0x4d6, kBlendZero); /* alpha dest */
        for (uint32_t i = 0; i < 8; i++) {
            for (uint32_t k = 0; k < 6; k++) {
                set_default(0x780 + 8 * i + 1 + k, blend[k]);
            }
            set_default(0x680 + i, 0x1111); /* color mask RGBA */
        }
        for (uint32_t i = 0; i < 32; i++) {
            set_default(0x458 + i, 1u << 6); /* vertex attributes constant */
        }
        set_default(0xdf, 1);    /* rasterize enable */
        set_default(kRenderEnableC, 1); /* always */
        set_default(0x3eb, 1);   /* color target MRT enable */
        set_default(0x56e, 1);   /* framebuffer sRGB */
        set_default(0x4ba, 1);     /* depth write enable */
        set_default(0x4c3, 0x207); /* depth test func: always */
        set_default(0x4e4, 0x207); /* stencil front func: always */
        set_default(0x4e6, 0xff);  /* stencil front func mask */
        set_default(0x4e7, 0xff);  /* stencil front write mask */
        set_default(0x569, 0x207); /* stencil back func: always */
        set_default(0x655, 0xff);  /* stencil back func mask */
        set_default(0x656, 0xff);  /* stencil back write mask */
        set_default(0x546, kOne);  /* point size */
        set_default(0x647, 0x900); /* front face: clockwise */
        set_default(0x648, 0x405); /* cull face: back */
    }

    /* Methods that act when written, whatever the value. */
    static bool is_action(uint32_t method)
    {
        return method == kLoadRootTable || method == kDrawIndicesCount || method == kDrawVerticesCount ||
               (method >= kCbData0 && method < kCbData0 + 16) ||
               (method >= kFirstEngineMethod && method < kFirstEngineMethod + 0x10) ||
               (method >= kIndexBuffer32First && method <= kIndexBuffer8Subsequent) ||
               method == kVertexArrayInstanceFirst || method == kVertexArrayInstanceSubsequent ||
               method == kDrawInlineIndex || method == kInlineIndex2x16 ||
               method == kInlineIndex4x8 || method == kSyncptAction ||
               method == kClearSurface || method == kClearReportValue || method == kReportSemaphoreD || method == kFalcon4;
    }

    /*
     * An instanced draw is begun and ended once per instance: first with
     * instance ID 0, then "subsequent" ones. The first draw is held back
     * until it is clear how many instances follow, and executes once with
     * all of them, as Ryujinx's DrawManager does.
     */
    bool one_method_draws() const
    {
        return class_id() >= 0xc597;
    }

    void draw_whole(bool indexed)
    {
        const uint32_t control = reg(kDrawControlA);
        DrawCall call;

        call.topology = Topology(control & 0xf);
        call.instance_count = (control & (1u << 9)) ? reg(kDrawControlB) : 1;
        call.base_vertex = (control & (1u << 10)) ? 0 : reg(kGlobalBaseVertex);
        call.base_instance = (control & (1u << 11)) ? 0 : reg(kGlobalBaseInstance);
        call.indexed = indexed;
        if (indexed) {
            set_index_buffer(call, reg(kDrawIndicesFirst), reg(kDrawIndicesCount));
        } else {
            call.first = reg(kDrawVerticesFirst);
            call.count = reg(kDrawVerticesCount);
        }
        if (call.count && call.instance_count) {
            draw(call);
        }
    }

    /* The topology a draw uses: its own, or the separate state (D3D numbering). */
    Topology draw_topology(Topology own) const
    {
        if (!(reg(kTopologyControl) & 1)) {
            return own;
        }
        switch (const uint32_t v = reg(kTopology) & 0xffff) {
        case 1:
        case 0x1001:
            return Topology::Points;
        case 2:
        case 0x100f:
            return Topology(1); /* lines */
        case 3 ... 5:
        case 0xa ... 0xe:
            return Topology(v);
        case 0x1010:
            return Topology(3); /* line strip */
        case 0x1012:
            return Topology(4); /* triangles */
        case 0x1013:
            return Topology(5); /* triangle strip */
        case 0x1015:
            return Topology(6); /* triangle fan */
        default:
            return own;
        }
    }

    void draw_begin(uint32_t value)
    {
        const uint32_t instance_id = (value >> 26) & 3;
        if (instance_id == 0) {
            draw_deferred();
            instance_count_ = 0;
        } else if (instance_id == 1 && draw_pending_) {
            instance_count_++;
        }
        topology_ = Topology(value & 0xffff);
    }

    void draw_end()
    {
        if (draw_mode_ == DrawMode::InlineIndex) {
            DrawCall call = make_call(1);
            call.indexed = true;
            call.count = inline_indices_.size();
            call.inline_indices = std::move(inline_indices_);
            inline_indices_.clear();
            draw_mode_ = DrawMode::General;
            draw(call);
            return;
        }
        if (draw_pending_) {
            /* A subsequent instance: same draw, counted at its begin. */
            return;
        }
        pending_ = make_call(1);
        pending_.indexed = draw_indexed_;
        if (pending_.indexed) {
            set_index_buffer(pending_, reg(kIndexBufferFirst), reg(kIndexBufferCount));
        } else {
            pending_.first = reg(kVertexBufferFirst);
            pending_.count = reg(kVertexBufferCount);
        }
        draw_indexed_ = false;
        draw_pending_ = true;
    }

    void draw_deferred()
    {
        if (!draw_pending_) {
            return;
        }
        draw_pending_ = false;
        pending_.instance_count = instance_count_ + 1;
        instance_count_ = 0;
        draw(pending_);
    }

    DrawCall make_call(uint32_t instance_count) const
    {
        DrawCall call;
        call.topology = topology_;
        call.instance_count = instance_count;
        call.base_vertex = reg(kGlobalBaseVertex);
        call.base_instance = reg(kGlobalBaseInstance);
        return call;
    }

    void set_index_buffer(DrawCall &call, uint32_t first, uint32_t count) const
    {
        call.index_address = reg64(kIndexBufferAddress);
        call.index_format = reg(kIndexBufferFormat);
        call.first = first;
        call.count = count;
    }

    void draw_index_small(uint32_t value, bool subsequent)
    {
        if (subsequent) {
            channel_.log_unimp("3d: instanced small index draw");
        }
        DrawCall call;
        call.topology = Topology(value >> 28);
        call.indexed = true;
        call.base_vertex = reg(kGlobalBaseVertex);
        call.base_instance = reg(kGlobalBaseInstance);
        set_index_buffer(call, value & 0xffff, (value >> 16) & 0xfff);
        draw(call);
    }

    void draw_array_instanced(uint32_t value, bool subsequent)
    {
        if (!subsequent) {
            array_instance_ = 0;
        }
        DrawCall call;
        call.topology = Topology((value >> 28) & 7);
        call.first = value & 0xffff;
        call.count = (value >> 16) & 0xfff;
        call.base_instance = array_instance_++;
        draw(call);
    }

    void push_inline_indices(uint32_t value, uint32_t bits, uint32_t n)
    {
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t mask = bits == 32 ? UINT32_MAX : (1u << bits) - 1;
            inline_indices_.push_back((value >> (i * bits)) & mask);
        }
        draw_mode_ = DrawMode::InlineIndex;
    }

    void draw(const DrawCall &requested)
    {
        if (!render_enabled_) {
            return;
        }
        DrawCall separate;
        const Topology topology = draw_topology(requested.topology);
        if (topology != requested.topology) {
            separate = requested;
            separate.topology = topology;
        }
        const DrawCall &call = topology != requested.topology ? separate : requested;
        uint32_t stages = 0;
        for (uint32_t i = 0; i < 6; i++) {
            if (reg(kPipeline0 + 0x10 * i) & 1) {
                stages |= 1u << ((reg(kPipeline0 + 0x10 * i) >> 4) & 0xf);
            }
        }
        log_draw(call, stages);
        const GraphicsPipeline *pipeline = channel_.core().shaders().get(
            channel_.memory(), regs(), const_buffers_, call.topology);
        if (!pipeline) {
            return;
        }
        channel_.trace("3d: draw topology %u first %u count %u instances %u indexed %d",
                       uint32_t(call.topology), call.first, call.count, call.instance_count,
                       call.indexed);
        execute(call, *pipeline);
    }

    /* Log each kind of draw once, formatting nothing for one seen before. */
    void log_draw(const DrawCall &call, uint32_t stages)
    {
        const uint32_t format = reg(kRenderTarget0 + uint32_t(kRtFormat));
        const bool indexed = call.indexed, inlined = !call.inline_indices.empty();
        const bool many = call.instance_count > 1;
        const std::pair<uint64_t, uint32_t> kind{
            uint64_t(call.topology) | uint64_t(indexed) << 32 | uint64_t(inlined) << 33 |
                uint64_t(many) << 34,
            format,
        };
        if (!logged_draws_.insert({ kind, stages }).second) {
            return;
        }
        channel_.log_once("3d: draw topology %u%s%s, instances %s, programs 0x%x, rt0 format 0x%x",
                          uint32_t(call.topology), indexed ? ", indexed" : "",
                          inlined ? " inline" : "", many ? "many" : "1", stages, format);
    }

    /* Gather what the draw reads and have the renderer draw. */
    void execute(const DrawCall &call, const GraphicsPipeline &pipeline)
    {
        Core &core = channel_.core();
        if (!core.has_renderer()) {
            return;
        }
        GpuMemory &memory = channel_.memory();
        DrawInput in;
        in.pipeline = &pipeline;
        in.pipeline_owner = pipeline.shared_from_this();
        in.regs = snapshot();
        in.call = call;

        if (core.uses_images()) {
            execute_with_images(in, pipeline);
            return;
        }
        RenderTargetCache &targets = core.targets();
        const uint32_t rt_control = reg(kRtControl);
        for (uint32_t i = 0; i < std::min(rt_control & 0xf, kNumRenderTargets); i++) {
            const uint32_t base = kRenderTarget0 + ((rt_control >> (4 + 3 * i)) & 7) * 0x10;
            const uint32_t format = reg(base + kRtFormat);
            const uint32_t bpp = rt_format_bytes(format);
            if (!bpp) {
                continue;
            }
            const Surface surface = make_surface(reg64(base + kRtAddressHigh), reg(base + kRtWidth),
                                                 reg(base + kRtHeight), reg(base + kRtTileMode), bpp,
                                                 channel_.turing_color(reg64(base + kRtAddressHigh)));
            RenderTargetData &t = in.targets[i];
            t.id = targets.acquire(memory, surface, format);
            t.height = surface.height;
            static const bool rt_log = std::getenv("T239_GPU_RT_LOG") != nullptr;
            if (rt_log) {
                uint64_t left = 0;
                const auto pa = memory.translate(surface.address, true, left);
                channel_.log_once("3d: rt%u va 0x%llx pa 0x%llx %ux%u format 0x%x tile 0x%x", i,
                                  (unsigned long long)surface.address,
                                  (unsigned long long)(pa ? *pa : 0), surface.width,
                                  surface.height, format, reg(base + kRtTileMode));
            }
            if (!t.id) {
                channel_.log_unimp("3d: render target format 0x%x at 0x%llx", format,
                                   (unsigned long long)surface.address);
            }
        }
        if (reg(kZetaEnable)) {
            const uint64_t zaddr = reg64(kZeta);
            const uint32_t zfmt = reg(kZeta + 2);
            const uint32_t zw = reg(kZetaSize);
            const uint32_t zh = reg(kZetaSize + 1);
            if (zaddr && zfmt && zw && zh) {
                in.depth_target = {
                    hash_bytes(&zaddr, sizeof(zaddr), memory.pdb()) | 1,
                    zw, zh, zfmt
                };
            }
        }

        if (!gather_indices(in) || !gather_vertex_streams(in)) {
            return;
        }
        uint32_t unit = 0;
        for (uint32_t s = 0; s < kNumHostStages; s++) {
            if (pipeline.present[s]) {
                gather_stage(in, s, pipeline.info[s], unit);
            }
        }

        debug_dump_draw(in);
        const bool writes_memory =
            std::any_of(in.storage_buffers.begin(), in.storage_buffers.end(),
                        [](const StorageBufferData &b) { return b.written && !b.ref; });
        if (core.async_gl() && !writes_memory) {
            /*
             * Nothing but the targets changes: queue it. Whether it draws is
             * not known; marking the targets dirty only costs a write-back.
             */
            const auto targets_used = in.targets;
            core.draw_queued(std::move(in));
            for (const RenderTargetData &t : targets_used) {
                if (t.id) {
                    targets.mark_dirty(t.id);
                }
            }
            return;
        }
        if (!core.draw(in)) {
            return;
        }
        for (const StorageBufferData &b : in.storage_buffers) {
            if (b.written) {
                memory.write(b.address, b.data.data(), b.data.size());
            }
        }
        for (const RenderTargetData &t : in.targets) {
            if (t.id) {
                targets.mark_dirty(t.id);
            }
        }
    }

    /* execute() for renderers that keep images. */
    void execute_with_images(DrawInput &in, const GraphicsPipeline &pipeline)
    {
        Core &core = channel_.core();
        ImageCache &images = core.images();
        in.uses_images = true;
        trace_draw(in);
        if (!gather_indices(in) || !gather_vertex_streams(in)) {
            return;
        }
        for (uint32_t s = 0; s < kNumHostStages; s++) {
            if (pipeline.present[s]) {
                gather_buffers(in, s, pipeline.info[s]);
            }
        }
        TexturePools pools;
        pools.headers = reg64(kTexHeaderAddress);
        pools.header_limit = reg(kTexHeaderLimit);
        pools.samplers = reg64(kTexSamplerAddress);
        pools.sampler_limit = reg(kTexSamplerLimit);
        pools.via_header = reg(kSamplerBinding) & 1;
        /* Again if one of them replaced an image that an earlier one is a view of. */
        for (int tries = 0; tries < 3; tries++) {
            const uint64_t removals = images.removals();
            in.bound_textures.clear();
            in.bound_images.clear();
            for (uint32_t s = 0; s < kNumHostStages; s++) {
                if (pipeline.present[s]) {
                    images.gather(channel_, pools, pipeline.info[s],
                                  [&](uint32_t index, uint32_t offset) {
                                      return read_cbuf_word(s, index, offset);
                                  },
                                  in.bound_textures, in.bound_images);
                }
            }
            gather_targets(in);
            if (images.removals() == removals) {
                break;
            }
        }
        debug_dump_draw(in);

        std::vector<ImageView> changed;
        if (reg(kRasterizeEnable)) {
            for (uint32_t i = 0; i < kNumRenderTargets; i++) {
                const uint32_t mask = reg(reg(kColorMaskCommon) ? kColorMask0 : kColorMask0 + i);
                if (in.color_views[i].image && mask) {
                    changed.push_back(in.color_views[i]);
                }
            }
            const bool writes_depth = reg(kDepthTestEnable) && reg(kDepthWriteEnable);
            if (in.depth_view.image && (writes_depth || reg(kStencilEnable))) {
                changed.push_back(in.depth_view);
            }
        }
        for (const BoundImage &b : in.bound_images) {
            if (b.written && b.view.image) {
                changed.push_back(b.view);
            }
        }
        samples_passed_ += 1024;
        const bool writes_memory =
            std::any_of(in.storage_buffers.begin(), in.storage_buffers.end(),
                        [](const StorageBufferData &b) { return b.written && !b.ref; });
        const std::vector<StorageBufferData> written = kept_buffers_written(in.storage_buffers);
        if (core.async_gl() && !writes_memory) {
            core.draw_queued(std::move(in));
        } else {
            if (!core.draw(in)) {
                return;
            }
            for (const StorageBufferData &b : in.storage_buffers) {
                if (b.written && !b.ref) {
                    channel_.memory().write(b.address, b.data.data(), b.data.size());
                }
            }
        }
        for (const StorageBufferData &b : written) {
            core.buffers().mark_dirty(channel_.memory(), b.address + b.lead, b.size - b.lead);
        }
        for (const ImageView &view : changed) {
            images.mark_dirty(view);
        }
    }

    /* The image behind the render target whose registers start at @base; no levels if none. */
    ImageDesc color_target_desc(uint32_t base)
    {
        ImageDesc d;
        d.address = reg64(base + kRtAddressHigh);
        const uint32_t format = reg(base + kRtFormat);
        const auto host = color_target_format(format);
        if (!host || !d.address) {
            if (format) {
                channel_.log_unimp("3d: render target format 0x%x", format);
            }
            return {};
        }
        d.format = host->host;
        d.block_bytes = host->bytes;
        const uint32_t tile = reg(base + kRtTileMode), depth = reg(base + 6) & 0xffff;
        d.height = reg(base + kRtHeight);
        d.pitch_linear = tile & (1u << 12);
        if (d.pitch_linear) {
            /* For pitch linear targets the width register holds the pitch. */
            d.pitch = reg(base + kRtWidth);
            d.width = d.pitch / d.block_bytes;
        } else {
            d.width = reg(base + kRtWidth);
            d.tile_spacing = tile & 0xf;
            d.block_height = (tile >> 4) & 0xf;
            d.block_depth = (tile >> 8) & 0xf;
            d.is_3d = tile & (1u << 16);
            (d.is_3d ? d.depth : d.layers) = std::max(depth, 1u);
            d.layer_stride = uint64_t(reg(base + 7)) * 4;
            d.turing_gobs = channel_.turing_color(d.address);
        }
        return d.finish() ? d : ImageDesc{};
    }

    ImageDesc depth_target_desc()
    {
        ImageDesc d;
        d.address = reg64(kZeta);
        const uint32_t format = reg(kZeta + 2), tile = reg(kZeta + 3), size = reg(kZetaSize + 2);
        const auto host = depth_target_format(format);
        if (!host || !d.address) {
            channel_.log_unimp("3d: zeta format 0x%x", format);
            return {};
        }
        d.format = host->host;
        d.block_bytes = host->bytes;
        d.width = reg(kZetaSize);
        d.height = reg(kZetaSize + 1);
        d.tile_spacing = tile & 0xf;
        d.block_height = (tile >> 4) & 0xf;
        d.block_depth = (tile >> 8) & 0xf;
        d.layers = size & (1u << 16) ? 1 : std::max(size & 0xffff, 1u);
        d.layer_stride = uint64_t(reg(kZeta + 4)) * 4;
        d.turing_gobs = channel_.turing_color(d.address);
        return d.finish() ? d : ImageDesc{};
    }

    /* The view of all layers of a target. */
    ImageView target_view(const ImageDesc &d, ImageCache::Use use)
    {
        ImageView v;
        uint32_t level = 0, layer = 0;
        if (!d.size) {
            return v;
        }
        v.image = channel_.core().images().acquire(channel_.memory(), d, use, level, layer);
        if (!v.image) {
            channel_.log_unimp("3d: cannot use target at 0x%llx", (unsigned long long)d.address);
            return {};
        }
        v.format = d.format;
        v.level = level;
        v.layer = layer;
        v.layers = d.is_3d ? d.depth : d.layers;
        v.width = d.width;
        v.height = d.height;
        return v;
    }

    void gather_targets(DrawInput &in)
    {
        const uint32_t rt_control = reg(kRtControl);
        in.color_views = {};
        in.depth_view = {};
        for (uint32_t i = 0; i < std::min(rt_control & 0xf, kNumRenderTargets); i++) {
            const uint32_t base = kRenderTarget0 + ((rt_control >> (4 + 3 * i)) & 7) * 0x10;
            in.color_views[i] = target_view(color_target_desc(base), ImageCache::Use::Write);
        }
        if (reg(kZetaEnable)) {
            in.depth_view = target_view(depth_target_desc(), ImageCache::Use::Write);
        }
        /* OpenGL wants all targets layered or none; layers only matter if all have them. */
        bool single = false;
        const auto each = [&](auto &&f) {
            for (ImageView &v : in.color_views) {
                if (v.image) {
                    f(v);
                }
            }
            if (in.depth_view.image) {
                f(in.depth_view);
            }
        };
        each([&](ImageView &v) { single |= v.layers == 1; });
        if (single) {
            each([](ImageView &v) { v.layers = 1; });
        }
    }

    /* Clear on the renderer. False if the target cannot be there. */
    bool clear_image(const ImageDesc &d, uint32_t layer, const Rect &area, ImageClear &c)
    {
        if (!d.size) {
            return false;
        }
        c.x0 = area.x0;
        c.y0 = area.y0;
        c.x1 = std::min(area.x1, d.width);
        c.y1 = std::min(area.y1, d.height);
        const bool stencil = d.format == HostFormat::D24S8 || d.format == HostFormat::S8D24 ||
                             d.format == HostFormat::D32FS8 || d.format == HostFormat::S8;
        const bool all = format_is_depth(d.format)
                             ? (c.clear_depth || d.format == HostFormat::S8) &&
                                   (!stencil || (c.clear_stencil && c.stencil_mask == 0xff))
                             : c.color_mask == 0xf;
        const bool whole = c.x0 == 0 && c.y0 == 0 && c.x1 == d.width && c.y1 == d.height &&
                           d.layers == 1 && d.depth == 1 && all;
        ImageView view = target_view(d, whole ? ImageCache::Use::Overwrite : ImageCache::Use::Write);
        if (!view.image) {
            return false;
        }
        if (layer >= view.layers) {
            return true;
        }
        view.layer += layer;
        view.layers = 1;
        c.view = view;
        if (c.x0 < c.x1 && c.y0 < c.y1) {
            channel_.core().clear_image(c);
            channel_.core().images().mark_dirty(view);
        }
        return true;
    }

    /* Debug: T239_GPU_DRAW_DUMP=<dir> writes the inputs of the first draws there. */
    /* T239_GPU_DRAW_TRACE=<file>: one record per draw, to compare the frames of a running game. */
    static FILE *trace_file()
    {
        static FILE *f = [] {
            const char *name = std::getenv("T239_GPU_DRAW_TRACE");
            return name ? fopen(name, "wb") : nullptr;
        }();
        return f;
    }
    static uint64_t trace_time()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();
    }
    /* Reports are records with program 0. */
    void trace_report(uint64_t va, uint64_t control, uint64_t value)
    {
        if (FILE *f = trace_file()) {
            const uint64_t record[] = { trace_time(), 0, control, va, value, samples_passed_ };
            fwrite(record, sizeof(record), 1, f);
        }
    }
    void trace_draw(const DrawInput &in)
    {
        FILE *f = trace_file();
        if (!f) {
            return;
        }
        const uint64_t record[] = {
            trace_time(),
            in.pipeline->id,
            in.call.count | uint64_t(in.call.instance_count) << 32,
            in.call.index_address + in.call.first,
            reg64(kRenderTarget0 + kRtAddressHigh) | uint64_t(reg(kRenderTarget0 + kRtFormat)) << 48,
            (reg(kZetaEnable) ? reg64(kZeta) : 0) | uint64_t(reg(kDepthTestEnable) & 1) << 62 |
                uint64_t(reg(kDepthWriteEnable) & 1) << 63,
        };
        fwrite(record, sizeof(record), 1, f);
    }

    void debug_dump_draw(const DrawInput &in)
    {
        static const char *dir = std::getenv("T239_GPU_DRAW_DUMP");
        static uint32_t dumped = 0;
        if (!dir || dumped >= 8) {
            return;
        }
        const uint32_t n = dumped++;
        const auto write = [&](const char *what, uint32_t i, const void *data, size_t size) {
            char name[512];
            snprintf(name, sizeof(name), "%s/draw%u_%s%u.bin", dir, n, what, i);
            if (FILE *f = fopen(name, "wb")) {
                fwrite(data, 1, size, f);
                fclose(f);
            }
        };
        write("idx", 0, in.indices.data(), in.indices.size());
        for (uint32_t j = 0; j < kNumVertexStreams; j++) {
            if (in.streams[j].enabled) {
                write("stream", j, in.streams[j].data.data(), in.streams[j].data.size());
            }
        }
        for (uint32_t i = 0; i < in.uniform_buffers.size(); i++) {
            write("ubo", i, in.uniform_buffers[i].data(), in.uniform_buffers[i].size());
        }
        for (uint32_t i = 0; i < in.storage_buffers.size(); i++) {
            write("ssbo", i, in.storage_buffers[i].data.data(), in.storage_buffers[i].data.size());
        }
        write("regs", 0, in.regs.data(), in.regs.size() * sizeof(in.regs[0]));
        for (uint32_t s = 0; s < kNumHostStages; s++) {
            if (in.pipeline->present[s]) {
                write("glsl", s, in.pipeline->glsl[s].data(), in.pipeline->glsl[s].size());
            }
        }
        channel_.core().log("gpu: 3d: dumped draw %u: count %u first %u base_vertex %u index format %u", n,
                     in.call.count, in.call.first, in.call.base_vertex, in.call.index_format);
    }

    bool gather_indices(DrawInput &in)
    {
        DrawCall &call = in.call;
        if (!call.indexed) {
            return true;
        }
        if (!call.inline_indices.empty()) {
            in.indices.resize(call.inline_indices.size() * 4);
            std::memcpy(in.indices.data(), call.inline_indices.data(), in.indices.size());
            call.index_format = kIndexU32;
            call.count = call.inline_indices.size();
        } else {
            const uint32_t size = 1u << std::min(call.index_format, 2u);
            const uint64_t at = call.index_address + uint64_t(call.first) * size;
            if (in.uses_images && !(at % size)) {
                in.index_ref = channel_.core().buffers().acquire(channel_.memory(), at,
                                                                 uint64_t(call.count) * size);
                if (in.index_ref) {
                    call.first = 0;
                    return true;
                }
            }
            in.indices.resize(size_t(call.count) * size);
            if (!channel_.memory().read(call.index_address + uint64_t(call.first) * size,
                                        in.indices.data(), in.indices.size())) {
                channel_.log_unimp("3d: cannot read index buffer at 0x%llx",
                                   (unsigned long long)call.index_address);
                return false;
            }
        }
        call.first = 0;
        return true;
    }

    /* The vertices and instances a draw fetches, if that can be told. */
    struct FetchRange {
        bool valid = false;
        uint64_t first_vertex = 0, last_vertex = 0;
        uint64_t first_instance = 0, instance_count = 1;
    };

    FetchRange fetch_range(const DrawInput &in)
    {
        FetchRange r;
        const DrawCall &call = in.call;
        if (!buffer_opts_enabled() || call.count == 0 || call.instance_count == 0 ||
            reg(kPrimitiveRestartEnable)) {
            return r;
        }
        int64_t lo, hi;
        if (call.indexed) {
            const uint32_t size = 1u << std::min(call.index_format, 2u);
            const uint8_t *p = in.indices.data();
            if (in.indices.size() < size_t(call.count) * size) {
                return r;
            }
            uint32_t mn = UINT32_MAX, mx = 0;
            for (uint32_t i = 0; i < call.count; i++) {
                uint32_t v;
                if (size == 1) {
                    v = p[i];
                } else if (size == 2) {
                    uint16_t w;
                    std::memcpy(&w, p + 2 * size_t(i), 2);
                    v = w;
                } else {
                    std::memcpy(&v, p + 4 * size_t(i), 4);
                }
                mn = std::min(mn, v);
                mx = std::max(mx, v);
            }
            lo = int64_t(mn) + int32_t(call.base_vertex);
            hi = int64_t(mx) + int32_t(call.base_vertex);
        } else {
            lo = call.first;
            hi = int64_t(call.first) + call.count - 1;
        }
        if (lo < 0 || hi < lo) {
            return r;
        }
        r.valid = true;
        r.first_vertex = lo;
        r.last_vertex = hi;
        r.first_instance = call.base_instance;
        r.instance_count = call.instance_count;
        return r;
    }

    bool gather_vertex_streams(DrawInput &in)
    {
        std::optional<FetchRange> known_range;
        constexpr uint64_t kMaxStreamSize = 64ull << 20;
        for (uint32_t j = 0; j < kNumVertexStreams; j++) {
            const uint32_t config = reg(kVertexStream0 + 4 * j);
            const uint64_t address = reg64(kVertexStream0 + 4 * j + 1);
            uint64_t limit = reg64(kVertexStreamLimit0 + 2 * j);
            if (!limit && address) {
                /* Ampere drivers give the size instead of the end address. */
                const uint64_t stream_size = reg64(kVertexStreamSize0 + 2 * j);
                limit = stream_size ? address + stream_size - 1 : 0;
            }
            if (!(config & (1u << 12)) || !address || limit < address) {
                continue;
            }
            VertexStreamData &d = in.streams[j];
            const uint64_t total = std::min(limit - address + 1, kMaxStreamSize);
            uint64_t size = total;
            d.divisor = reg(kVertexStreamInstanced0 + j) ? reg(kVertexStream0 + 4 * j + 3) : 0;
            if (in.uses_images) {
                d.ref = channel_.core().buffers().acquire(channel_.memory(), address, total);
                if (d.ref) {
                    d.enabled = true;
                    d.stride = config & 0xfff;
                    continue;
                }
            }
            if (!known_range) {
                known_range = fetch_range(in);
            }
            const FetchRange &range = *known_range;
            if (range.valid && (config & 0xfff)) {
                /* Only the vertices the draw can fetch, plus slack for attributes past the stride. */
                const uint64_t stride = config & 0xfff;
                const uint64_t lo = d.divisor ? range.first_instance : range.first_vertex;
                const uint64_t hi = d.divisor ? range.first_instance +
                                                    (range.instance_count - 1) / d.divisor
                                              : range.last_vertex;
                d.base = std::min(lo * stride, total);
                size = std::min((hi + 1) * stride + 256, total);
                size = std::max(size, d.base);
            }
            d.data.resize(size - d.base);
            if (!channel_.memory().read(address + d.base, d.data.data(), d.data.size())) {
                channel_.log_unimp("3d: cannot read vertex stream at 0x%llx",
                                   (unsigned long long)address);
                return false;
            }
            d.enabled = true;
            d.stride = config & 0xfff;
        }
        return true;
    }

    /* Constant and storage buffers. */
    void gather_buffers(DrawInput &in, uint32_t stage, const Shader::Info &info)
    {
        for (const auto &desc : info.constant_buffer_descriptors) {
            for (uint32_t k = 0; k < desc.count; k++) {
                const uint32_t used = info.constant_buffer_used_sizes[desc.index + k];
                std::vector<uint8_t> &data = in.uniform_buffers.emplace_back(
                    uniform_block_bytes(info, std::max(used,
                                                       info.constant_buffer_used_sizes[desc.index])));
                const ConstBufferBinding &b = const_buffers_[stage][desc.index + k];
                /* The rest of the buffer stays zero; the shader never reads it. */
                if (b.root) {
                    std::memcpy(data.data(), b.root,
                                std::min<size_t>(kRootTableBytes, data.size()));
                    continue;
                }
                const uint32_t size = std::min({ b.size, kUniformBufferSize, used });
                if (b.address && size) {
                    const size_t mapped = channel_.memory().read_partial(b.address, data.data(), size);
                    if (mapped == 0) {
                        channel_.log_unimp("3d: cannot read constant buffer at 0x%llx",
                                           (unsigned long long)b.address);
                    }
                }
            }
        }
        for (const auto &desc : info.storage_buffers_descriptors) {
            for (uint32_t k = 0; k < desc.count; k++) {
                gather_storage_buffer(in, stage, desc.cbuf_index, desc.cbuf_offset + 16 * k,
                                      desc.is_written);
            }
        }
    }

    void gather_stage(DrawInput &in, uint32_t stage, const Shader::Info &info, uint32_t &unit)
    {
        gather_buffers(in, stage, info);
        if (!info.image_descriptors.empty() || !info.image_buffer_descriptors.empty()) {
            channel_.log_unimp("3d: images");
        }
        for (const auto &desc : info.texture_buffer_descriptors) {
            channel_.log_unimp("3d: texture buffers");
            for (uint32_t k = 0; k < desc.count; k++) {
                in.textures.emplace_back().unit = unit++;
            }
        }
        for (const auto &desc : info.texture_descriptors) {
            for (uint32_t k = 0; k < desc.count; k++) {
                TextureData &t = in.textures.emplace_back();
                t.unit = unit++;
                gather_texture(stage, desc, k, t);
            }
        }
    }

    /*
     * As yuzu's BufferCache::StorageBufferBinding: the constant buffer holds
     * the address, and in NVN's driver buffer (0) the size after it. The
     * shader addresses the buffer from the address aligned down as the
     * recompiler's min_ssbo_alignment.
     */
    void gather_storage_buffer(DrawInput &in, uint32_t stage, uint32_t cbuf_index,
                               uint32_t cbuf_offset, bool written)
    {
        constexpr uint32_t kDefaultSize = 0x10000;
        constexpr uint64_t kAlignment = 256;
        StorageBufferData &b = in.storage_buffers.emplace_back();
        const uint64_t address = read_cbuf_word(stage, cbuf_index, cbuf_offset) |
                                 uint64_t(read_cbuf_word(stage, cbuf_index, cbuf_offset + 4)) << 32;
        uint32_t size = cbuf_index == 0 ? read_cbuf_word(stage, cbuf_index, cbuf_offset + 8) : 0;
        const bool known = size != 0;
        if (!size) {
            size = kDefaultSize;
        }
        b.address = address & ~(kAlignment - 1);
        b.written = written;
        if (address && in.uses_images && (known || !written)) {
            b.size = address - b.address + size;
            b.ref = channel_.core().buffers().acquire(channel_.memory(), b.address, b.size);
            if (b.ref) {
                b.lead = address - b.address;
                return;
            }
        }
        b.data.resize(address - b.address + size);
        if (!address || !channel_.memory().read(b.address, b.data.data(), b.data.size())) {
            channel_.log_unimp("3d: cannot read storage buffer at 0x%llx",
                               (unsigned long long)address);
            b.written = false;
        }
    }

    uint32_t read_cbuf_word(uint32_t stage, uint32_t index, uint32_t offset)
    {
        uint32_t value = 0;
        if (index >= kNumConstBuffers) {
            return 0;
        }
        const ConstBufferBinding &b = const_buffers_[stage][index];
        if (b.root) {
            return offset / 4 < kRootTableBytes / 4 ? b.root[offset / 4] : 0;
        }
        if (offset + 4 <= b.size) {
            channel_.memory().read32(b.address + offset, value);
        }
        return value;
    }

    void gather_texture(uint32_t stage, const Shader::TextureDescriptor &desc, uint32_t k,
                        TextureData &t)
    {
        /* The handle, as yuzu's GraphicsPipeline::ConfigureImpl reads it. */
        const uint32_t index_offset = k << desc.size_shift;
        uint32_t raw = read_cbuf_word(stage, desc.cbuf_index, desc.cbuf_offset + index_offset);
        if (desc.has_secondary) {
            raw = (raw << desc.shift_left) |
                  (read_cbuf_word(stage, desc.secondary_cbuf_index,
                                  desc.secondary_cbuf_offset + index_offset)
                   << desc.secondary_shift_left);
        }
        const bool via_header = reg(kSamplerBinding) & 1;
        const uint32_t tic_index = via_header ? raw : raw & 0xfffff;
        const uint32_t tsc_index = via_header ? raw : raw >> 20;
        const bool array = desc.type == Shader::TextureType::ColorArray2D;
        t.array = array;
        if (tic_index > reg(kTexHeaderLimit) || tsc_index > reg(kTexSamplerLimit) ||
            !channel_.memory().read(reg64(kTexHeaderAddress) + tic_index * 32ull, t.tic.raw,
                                    32) ||
            !channel_.memory().read(reg64(kTexSamplerAddress) + tsc_index * 32ull, t.tsc, 32)) {
            channel_.log_unimp("3d: cannot read texture descriptor 0x%x", raw);
            return;
        }
        if ((desc.type != Shader::TextureType::Color2D &&
             desc.type != Shader::TextureType::Color2DRect && !array) || desc.is_depth) {
            channel_.log_unimp("3d: texture type %u%s", uint32_t(desc.type),
                               desc.is_depth ? " (depth)" : "");
            return;
        }
        const auto format = texture_format(t.tic);
        if (!format) {
            channel_.log_unimp("3d: texture format 0x%x, type %u", t.tic.format(),
                               t.tic.r_type());
            return;
        }
        if (!t.tic.pitch_linear() && t.tic.tile_width_spacing()) {
            channel_.log_unimp("3d: texture tile width spacing");
        }
        t.format = *format;
        t.array = array;
        t.layers = array ? t.tic.depth() : 1;

        Surface s;
        s.address = t.tic.address();
        s.turing_color = channel_.turing_color(s.address) && !t.tic.maxwell_gobs();
        if (t.tic.maxwell_gobs() && channel_.memory().maxwell_sectors(s.address)) {
            channel_.log_unimp("3d: texture with Maxwell GOBs in both its header and mapping");
        }
        s.bytes_per_pixel = format->block_bytes;
        s.width = (t.tic.width() + format->block_width - 1) / format->block_width;
        s.height = (t.tic.height() + format->block_height - 1) / format->block_height;
        uint64_t layer_stride = 0;
        if (t.tic.pitch_linear()) {
            s.pitch_linear = true;
            s.pitch = t.tic.pitch();
            t.layers = 1;
        } else {
            s.block_height_log2 = texture_level_block_height(t.tic, *format, 0);
            layer_stride = texture_layer_stride(t.tic, *format);
        }

        uint64_t span_begin, span_end;
        s.row_span(s.width * s.bytes_per_pixel, 0, s.height, span_begin, span_end);
        const uint64_t span = (t.layers - 1) * layer_stride + span_end;
        if (span > kMaxSurfaceSize ||
            !channel_.memory().write_seq(s.address, span, t.seq, &texture_runs_)) {
            channel_.log_unimp("3d: cannot read texture at 0x%llx",
                               (unsigned long long)s.address);
            return;
        }
        /* With where it is mapped: another buffer at the same address need not be newer. */
        t.key = hash_bytes(t.tic.raw, sizeof(t.tic.raw), channel_.memory().pdb());
        t.key = hash_bytes(texture_runs_.data(), texture_runs_.size() * sizeof(uint64_t),
                           t.key) | 1;
        static const bool check = std::getenv("T239_GPU_TRACK_CHECK") != nullptr;
        if (check) {
            check_texture(t.key, t.seq, s.address, span);
        }
        if (channel_.core().has_texture(t.key, t.seq)) {
            return;
        }
        std::vector<SurfaceWindow> windows(t.layers);
        for (uint32_t layer = 0; layer < t.layers; layer++) {
            Surface ls = s;
            ls.address += layer * layer_stride;
            if (!windows[layer].load(channel_.memory(), ls, s.width * s.bytes_per_pixel, 0,
                                     s.height)) {
                channel_.log_unimp("3d: cannot read texture at 0x%llx",
                                   (unsigned long long)ls.address);
                t.key = 0;
                return;
            }
        }
        if (!format->astc) {
            /* The renderer converts the layout. */
            t.layout = s;
            t.layer_bytes = windows[0].raw().size();
            for (const SurfaceWindow &window : windows) {
                t.data.insert(t.data.end(), window.raw().begin(), window.raw().end());
            }
            return;
        }
        std::vector<uint8_t> layer_data;
        t.linear = true;
        for (SurfaceWindow &window : windows) {
            window_to_linear(window, layer_data);
            const size_t offset = t.data.size();
            t.data.resize(offset + size_t(t.tic.width()) * t.tic.height() * 4);
            Tegra::Texture::ASTC::Decompress(
                layer_data, t.tic.width(), t.tic.height(), 1, format->block_width,
                format->block_height, std::span(t.data).subspan(offset));
        }
    }

    /*
     * T239_GPU_TRACK_CHECK=1: report textures whose memory changed while its
     * write_seq did not, which would be drawn from a stale copy.
     */
    void check_texture(uint64_t key, uint64_t seq, uint64_t address, uint64_t span)
    {
        channel_.log_once("3d: checking textures against memory");
        std::vector<uint8_t> data(span);
        channel_.memory().read_partial(address, data.data(), data.size());
        const uint64_t hash = hash_bytes(data.data(), data.size(), 0);
        auto [it, added] = checked_textures_.try_emplace(key, seq, hash);
        if (!added && it->second.first == seq && it->second.second != hash) {
            uint64_t now = seq;
            channel_.memory().write_seq(address, span, now, &check_runs_);
            if (now == seq) {
                channel_.log_unimp("3d: stale texture at 0x%llx, %llu bytes",
                                   (unsigned long long)address, (unsigned long long)span);
            }
        }
        it->second = { seq, hash };
    }

    /* Write into the constant buffer being updated and advance the offset. */
    void const_buffer_data(const uint32_t *values, size_t n)
    {
        const uint32_t offset = reg(kCbOffset), size = reg(kCbSize);
        /* How many of the words end within the size. */
        const size_t fit = n == 1 ? (offset + 4 <= size ? 1 : 0)
                           : offset < size ? std::min<size_t>(n, (size - offset) / 4)
                                           : 0;
        if (fit) {
            channel_.mem_write_words(reg64(kCbAddressHigh) + offset, values, fit);
        }
        if (fit < n) {
            channel_.log_unimp("3d: constant buffer update past its size");
        }
        set_reg(kCbOffset, offset + uint32_t(4 * n));
    }

    void bind_const_buffer(uint32_t stage, uint32_t value)
    {
        const uint32_t slot = (value >> 4) & 0x1f;
        if (slot >= kNumConstBuffers) {
            return;
        }
        ConstBufferBinding &b = const_buffers_[stage][slot];
        if (value & 1) {
            b.address = reg64(kCbAddressHigh);
            b.size = reg(kCbSize);
        } else {
            b.address = 0;
            b.size = 0;
        }
    }

    /*
     * Turing and later keep eight small constant buffers in the GPU, which the
     * stages they are visible to read as the last eight constant buffers.
     */
    void show_root_table(uint32_t table)
    {
        const uint32_t groups = reg(kRootTableVisibility0 + table);
        for (uint32_t stage = 0; stage < kNumStages; stage++) {
            const bool visible = (groups >> (4 * stage)) & 3;
            const_buffers_[stage][kFirstRootTableSlot + table].root =
                visible ? root_tables_[table] : nullptr;
        }
    }

    void load_root_table(uint32_t value)
    {
        const uint32_t selector = reg(kRootTableSelector);
        const uint32_t offset = (selector >> 8) & 0xff;
        root_tables_[selector & 7][offset / 4] = value;
        set_reg(kRootTableSelector, (selector & ~0xff00u) | ((offset + 4) & 0xff) << 8);
    }

    float reg_float(uint32_t method) const
    {
        float f;
        const uint32_t raw = reg(method);
        std::memcpy(&f, &raw, sizeof(f));
        return f;
    }

    /* The area a clear covers, before clipping to the surface. */
    Rect clear_area() const
    {
        Rect r = { 0, 0, UINT32_MAX, UINT32_MAX };
        const uint32_t control = reg(kClearControl);
        auto clip = [&](uint32_t xr, uint32_t yr) {
            r.x0 = std::max(r.x0, xr & 0xffff);
            r.x1 = std::min(r.x1, xr >> 16);
            r.y0 = std::max(r.y0, yr & 0xffff);
            r.y1 = std::min(r.y1, yr >> 16);
        };
        if ((control & (1u << 8)) && (reg(kScissor0) & 1)) {
            clip(reg(kScissor0 + 1), reg(kScissor0 + 2));
        }
        if (control & (1u << 4)) {
            clip(reg(kClearRect), reg(kClearRect + 1));
        }
        return r;
    }

    void clear(uint32_t control)
    {
        const bool depth = control & (1u << 0);
        const bool stencil = control & (1u << 1);
        const uint32_t color_mask = (control >> 2) & 0xf;
        const uint32_t rt_index = (control >> 6) & 0xf;
        const uint32_t layer = (control >> 10) & 0xffff;

        if (layer != 0 && !channel_.core().uses_images()) {
            channel_.log_unimp("3d: clear of layer %u", layer);
        }
        const Rect area = clear_area();
        if (color_mask) {
            clear_color(rt_index, color_mask, layer, area);
        }
        if (depth || stencil) {
            clear_depth(depth, stencil, layer, area);
        }
    }

    void clear_color(uint32_t rt_index, uint32_t color_mask, uint32_t layer, const Rect &area)
    {
        const uint32_t rt_control = reg(kRtControl);
        if (rt_index >= 8) {
            return;
        }
        const uint32_t rt = (rt_control >> (4 + 3 * rt_index)) & 0x7;
        const uint32_t base = kRenderTarget0 + rt * 0x10;
        const uint32_t format = reg(base + kRtFormat);
        if (format == 0) {
            return;
        }

        float color[4];
        uint32_t raw[4];
        for (int i = 0; i < 4; i++) {
            color[i] = reg_float(kClearColor + i);
            raw[i] = reg(kClearColor + i);
        }
        if (channel_.core().uses_images()) {
            ImageClear c;
            c.color_mask = color_mask;
            std::copy_n(color, 4, c.color);
            std::copy_n(raw, 4, c.raw);
            clear_image(color_target_desc(base), layer, area, c);
            return;
        }
        auto packed = pack_color(format, color, raw);
        if (!packed) {
            channel_.log_unimp("3d: clear of render target format 0x%x", format);
            return;
        }

        uint8_t byte_mask[16] = {};
        for (uint32_t c = 0; c < 4; c++) {
            if (color_mask & (1u << c)) {
                for (uint32_t b = 0; b < packed->bytes_per_pixel; b++) {
                    byte_mask[b] |= packed->channel_mask[c][b];
                }
            }
        }

        const Surface surface = make_surface(reg64(base + kRtAddressHigh), reg(base + kRtWidth),
                                             reg(base + kRtHeight), reg(base + kRtTileMode),
                                             packed->bytes_per_pixel,
                                             channel_.turing_color(reg64(base + kRtAddressHigh)));
        channel_.trace("3d: clear rt%u at 0x%llx %ux%u format 0x%x tile 0x%x rect %u,%u-%u,%u",
                       rt, (unsigned long long)surface.address, surface.width, surface.height,
                       format, reg(base + kRtTileMode), area.x0, area.y0, area.x1, area.y1);
        if (clear_resident(surface, format, color_mask, area, color, raw)) {
            return;
        }
        if (!fill_surface(channel_.memory(), surface, area, packed->pixel.data(), byte_mask)) {
            channel_.log_unimp("3d: clear of render target at 0x%llx failed",
                               (unsigned long long)surface.address);
        }
    }

    /* Clear on the renderer, which then holds the target. */
    bool clear_resident(const Surface &surface, uint32_t format, uint32_t color_mask,
                        const Rect &area, const float color[4], const uint32_t raw[4])
    {
        Core &core = channel_.core();
        if (!core.has_renderer()) {
            return false;
        }
        TargetClear c;
        c.x0 = area.x0;
        c.y0 = area.y0;
        c.x1 = std::min(area.x1, surface.width);
        c.y1 = std::min(area.y1, surface.height);
        c.color_mask = color_mask;
        std::copy_n(color, 4, c.color);
        std::copy_n(raw, 4, c.raw);
        const bool whole = c.x0 == 0 && c.y0 == 0 && c.x1 == surface.width &&
                           c.y1 == surface.height && color_mask == 0xf;
        const uint64_t id = core.targets().acquire(channel_.memory(), surface, format, whole);
        if (!id) {
            return false;
        }
        if (c.x0 < c.x1 && c.y0 < c.y1) {
            core.clear_target(id, c);
            core.targets().mark_dirty(id);
        }
        return true;
    }

    void clear_depth(bool depth, bool stencil, uint32_t layer, const Rect &area)
    {
        if (!reg(kZetaEnable)) {
            return;
        }
        if (channel_.core().uses_images()) {
            ImageClear c;
            c.clear_depth = depth;
            c.clear_stencil = stencil;
            c.depth = reg_float(kClearDepth);
            c.stencil = uint8_t(reg(kClearStencil));
            c.stencil_mask = reg(kClearControl) & 1 ? uint8_t(reg(kStencilFrontMask)) : 0xff;
            clear_image(depth_target_desc(), layer, area, c);
            return;
        }
        const uint64_t zaddr = reg64(kZeta);
        const uint32_t format = reg(kZeta + 2);
        const uint32_t zw = reg(kZetaSize);
        const uint32_t zh = reg(kZetaSize + 1);
        if (channel_.core().has_renderer() && zaddr && format && zw && zh) {
            DepthClear dc{};
            dc.key = hash_bytes(&zaddr, sizeof(zaddr), channel_.memory().pdb()) | 1;
            dc.width = zw;
            dc.height = zh;
            dc.format = format;
            dc.clear_depth = depth;
            dc.clear_stencil = stencil;
            dc.depth = reg_float(kClearDepth);
            dc.stencil = uint8_t(reg(kClearStencil));
            dc.x0 = area.x0;
            dc.y0 = area.y0;
            dc.x1 = std::min(area.x1, zw);
            dc.y1 = std::min(area.y1, zh);
            if (channel_.core().clear_depth_target(dc)) {
                return;
            }
        }
        auto packed = pack_depth(format, reg_float(kClearDepth), uint8_t(reg(kClearStencil)));
        if (!packed) {
            channel_.log_unimp("3d: clear of zeta format 0x%x", format);
            return;
        }
        uint8_t byte_mask[8];
        for (uint32_t b = 0; b < 8; b++) {
            byte_mask[b] = (depth ? packed->depth_mask[b] : 0) |
                           (stencil ? packed->stencil_mask[b] : 0);
        }
        const Surface surface = make_surface(reg64(kZeta), reg(kZetaSize), reg(kZetaSize + 1),
                                             reg(kZeta + 3), packed->bytes_per_pixel);
        if (!fill_surface(channel_.memory(), surface, area, packed->pixel.data(), byte_mask)) {
            channel_.log_unimp("3d: clear of zeta buffer at 0x%llx failed",
                               (unsigned long long)surface.address);
        }
    }

    static Surface make_surface(uint64_t address, uint32_t width, uint32_t height,
                                uint32_t tile_mode, uint32_t bpp,
                                bool turing_color = false)
    {
        Surface s;
        s.address = address;
        s.bytes_per_pixel = bpp;
        s.height = height;
        s.pitch_linear = tile_mode & (1u << 12);
        if (s.pitch_linear) {
            /* For pitch linear targets the width register holds the pitch. */
            s.pitch = width;
            s.width = width / bpp;
        } else {
            s.width = width;
            s.block_height_log2 = (tile_mode >> 4) & 0xf;
            s.turing_color = turing_color;
        }
        return s;
    }

    void report_semaphore(uint32_t control)
    {
        const uint32_t operation = control & 0x3;
        const bool reduction = control & (1u << 3);
        const bool short_report = control & (1u << 28);
        const uint64_t va = reg64(kReportSemaphoreA);

        trace_report(va, control, reg(kReportSemaphoreC));
        if (operation == 2) {
            report_counter((control >> 23) & 0x1f, short_report);
            return;
        }
        if (operation != 0) {
            channel_.log_unimp("3d: report semaphore operation %u", operation);
            return;
        }
        if (reduction) {
            channel_.log_unimp("3d: report semaphore reduction");
            return;
        }
        uint32_t payload = reg(kReportSemaphoreC);
        if (short_report) {
            channel_.release_write(va, &payload, sizeof(payload));
        } else {
            /* Payload, then a 64-bit timestamp at +8. */
            uint64_t report[2] = { payload, channel_.timestamp() };
            channel_.release_write(va, report, sizeof(report));
        }
    }

    void report_counter(uint32_t type, bool short_report)
    {
        uint64_t counter = 0;
        if (type == 0) {
            counter = reg(kReportSemaphoreC);
        } else if (type == 0x2 || type == 0x15) {
            /*
             * Samples passed: without host queries, every draw since the
             * counter was reset is visible, so that nothing is culled for it.
             */
            counter = samples_passed_;
        } else {
            /* TODO: sample and primitive counts need host queries. */
            channel_.log_unimp("3d: report of counter 0x%x", type);
        }
        const uint64_t va = reg64(kReportSemaphoreA);
        if (short_report) {
            const uint32_t value = uint32_t(counter);
            channel_.release_write(va, &value, sizeof(value));
        } else {
            const uint64_t report[2] = { counter, channel_.timestamp() };
            channel_.release_write(va, report, sizeof(report));
        }
    }

    InlineToMemory i2m_;
    uint64_t samples_passed_ = 0;
    bool render_enabled_ = true;
    DrawMode draw_mode_ = DrawMode::General;
    Topology topology_ = Topology::Points;
    bool draw_indexed_ = false;
    uint32_t instance_count_ = 0;
    uint32_t array_instance_ = 0;
    bool draw_pending_ = false;
    DrawCall pending_;
    std::vector<uint32_t> inline_indices_;
    std::vector<uint64_t> texture_runs_; /* scratch */
    std::vector<uint64_t> check_runs_;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> checked_textures_; /* seq, hash */
    ConstBufferBindings const_buffers_;
    uint32_t root_tables_[kNumRootTables][kRootTableBytes / 4] = {};
    /* The draws log_draw() has seen: (topology and flags, format), programs. */
    std::set<std::pair<std::pair<uint64_t, uint32_t>, uint32_t>> logged_draws_;
};

} // namespace

std::unique_ptr<Engine> make_threed_engine(Channel &channel, uint32_t class_id)
{
    return std::make_unique<ThreedEngine>(channel, class_id);
}

} // namespace tegra_gpu
