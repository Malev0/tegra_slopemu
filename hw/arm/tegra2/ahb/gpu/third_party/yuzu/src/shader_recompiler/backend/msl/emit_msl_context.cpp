// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <format>
#include <string>
#include <string_view>

#include "shader_recompiler/backend/msl/emit_msl.h"
#include "shader_recompiler/backend/msl/emit_msl_instructions.h"
#include "shader_recompiler/backend/msl/msl_emit_context.h"
#include "shader_recompiler/frontend/ir/attribute.h"
#include "shader_recompiler/frontend/ir/value.h"
#include "shader_recompiler/runtime_info.h"
#include "shader_recompiler/shader_info.h"

namespace Shader::Backend::MSL {
namespace {

constexpr char kSwizzle[4] = {'x', 'y', 'z', 'w'};

std::string CbufReadF32(EmitContext& ctx, const IR::Value& binding, const IR::Value& offset,
                        std::string* out_off = nullptr) {
    const u32 bind_idx = binding.U32();
    const std::string& name = bind_idx < ctx.cbuf_names.size() ? ctx.cbuf_names[bind_idx] : "";
    if (offset.IsImmediate()) {
        const u32 off = offset.U32();
        if (name.empty()) {
            return "0.0f";
        }
        return std::format("{}[{}].{}", name, off / 16, kSwizzle[(off / 4) % 4]);
    }
    const auto off = ctx.var_alloc.Consume(offset);
    if (out_off) {
        *out_off = off;
    }
    if (name.empty()) {
        return "0.0f";
    }
    return std::format("{}[({})>>4][(({})>>2)&3u]", name, off, off);
}

std::string SsboWordExpr(EmitContext& ctx, const IR::Value& binding, const IR::Value& offset,
                         std::string* out_off = nullptr) {
    const u32 bind_idx = binding.U32();
    const std::string& name = bind_idx < ctx.ssbo_names.size() ? ctx.ssbo_names[bind_idx] : "";
    if (offset.IsImmediate()) {
        if (name.empty()) {
            return "0u";
        }
        return std::format("{}[{}u]", name, offset.U32() >> 2);
    }
    const auto off = ctx.var_alloc.Consume(offset);
    if (out_off) {
        *out_off = off;
    }
    if (name.empty()) {
        return "0u";
    }
    return std::format("{}[({})>>2]", name, off);
}

std::string SsboName(EmitContext& ctx, const IR::Value& binding) {
    const u32 bind_idx = binding.U32();
    return bind_idx < ctx.ssbo_names.size() ? ctx.ssbo_names[bind_idx] : "";
}

} // namespace

// Barriers
void EmitBarrier(EmitContext& ctx) {
    ctx.Add("threadgroup_barrier(MSL_SHARED_FENCE);");
}
void EmitWorkgroupMemoryBarrier(EmitContext& ctx) {
    ctx.Add("threadgroup_barrier(MSL_SHARED_FENCE);");
}
void EmitDeviceMemoryBarrier(EmitContext& ctx) {
    ctx.Add("threadgroup_barrier(mem_flags::mem_device);");
}

// Constant buffers
void EmitGetCbufU8(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    std::string off;
    const auto word = CbufReadF32(ctx, binding, offset, &off);
    if (offset.IsImmediate()) {
        ctx.AddU32("{}=(ftou({})>>{}u)&0xffu;", inst, word, (offset.U32() & 3u) * 8u);
    } else {
        ctx.AddU32("{}=(ftou({})>>((({})&3u)*8u))&0xffu;", inst, word, off);
    }
}
void EmitGetCbufS8(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    std::string off;
    const auto word = CbufReadF32(ctx, binding, offset, &off);
    if (offset.IsImmediate()) {
        ctx.AddU32("{}=uint(int(char((ftou({})>>{}u)&0xffu)));", inst, word, (offset.U32() & 3u) * 8u);
    } else {
        ctx.AddU32("{}=uint(int(char((ftou({})>>((({})&3u)*8u))&0xffu)));", inst, word, off);
    }
}
void EmitGetCbufU16(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    std::string off;
    const auto word = CbufReadF32(ctx, binding, offset, &off);
    if (offset.IsImmediate()) {
        ctx.AddU32("{}=(ftou({})>>{}u)&0xffffu;", inst, word, (offset.U32() & 2u) * 8u);
    } else {
        ctx.AddU32("{}=(ftou({})>>((({})&2u)*8u))&0xffffu;", inst, word, off);
    }
}
void EmitGetCbufS16(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    std::string off;
    const auto word = CbufReadF32(ctx, binding, offset, &off);
    if (offset.IsImmediate()) {
        ctx.AddU32("{}=uint(int(short((ftou({})>>{}u)&0xffffu)));", inst, word, (offset.U32() & 2u) * 8u);
    } else {
        ctx.AddU32("{}=uint(int(short((ftou({})>>((({})&2u)*8u))&0xffffu)));", inst, word, off);
    }
}
void EmitGetCbufU32(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    ctx.AddU32("{}=ftou({});", inst, CbufReadF32(ctx, binding, offset));
}
void EmitGetCbufF32(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    ctx.AddF32("{}={};", inst, CbufReadF32(ctx, binding, offset));
}
void EmitGetCbufU32x2(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    const u32 bind_idx = binding.U32();
    const std::string& name = bind_idx < ctx.cbuf_names.size() ? ctx.cbuf_names[bind_idx] : "";
    if (name.empty()) {
        ctx.AddU32x2("{}=uint2(0u);", inst);
        return;
    }
    if (offset.IsImmediate()) {
        const u32 off0 = offset.U32();
        const u32 off1 = off0 + 4;
        ctx.AddU32x2("{}=uint2(ftou({}[{}].{}),ftou({}[{}].{}));", inst, name, off0 / 16,
                     kSwizzle[(off0 / 4) % 4], name, off1 / 16, kSwizzle[(off1 / 4) % 4]);
    } else {
        const auto off = ctx.var_alloc.Consume(offset);
        ctx.AddU32x2("{}=uint2(ftou({}[({})>>4][(({})>>2)&3u]),ftou({}[(({})+4u)>>4][((({})+4u)>>2)&3u]));",
                     inst, name, off, off, name, off, off);
    }
}

// Attributes
void EmitGetAttribute(EmitContext& ctx, IR::Inst& inst, IR::Attribute attr, std::string_view vertex) {
    if (ctx.stage == Stage::Geometry) {
        const std::string v = vertex.empty() ? "0u" : std::format("uint({})", vertex);
        const std::string idx = std::format("(gs_params.indexed?(gs_indices[gs_base+{}]+gs_params.base_vertex):(gs_base+{}))", v, v);
        if (IR::IsGeneric(attr)) {
            const u32 index = IR::GenericAttributeIndex(attr);
            const u32 elem = IR::GenericAttributeElement(attr);
            if (index < kMaxGsGenerics) {
                ctx.AddF32("{}=gs_in[{}].attr[{}].{};", inst, idx, index, kSwizzle[elem]);
            } else {
                ctx.AddF32("{}=0.0f;", inst);
            }
            return;
        }
        if (attr >= IR::Attribute::PositionX && attr <= IR::Attribute::PositionW) {
            const u32 elem = static_cast<u32>(attr) - static_cast<u32>(IR::Attribute::PositionX);
            ctx.AddF32("{}=gs_in[{}].gl_Position.{};", inst, idx, kSwizzle[elem]);
            return;
        }
        ctx.AddF32("{}=0.0f;", inst);
        return;
    }
    if (IR::IsGeneric(attr)) {
        const u32 index = IR::GenericAttributeIndex(attr);
        const u32 elem = IR::GenericAttributeElement(attr);
        if (ctx.has_stage_in && index < 32 && ctx.generic_inputs[index]) {
            if (ctx.stage == Stage::VertexA || ctx.stage == Stage::VertexB) {
                const auto atype = ctx.runtime_info.generic_input_types[index];
                if (atype == AttributeType::SignedInt) {
                    ctx.AddF32("{}=itof(stage_in.in_attr{}.{});", inst, index, kSwizzle[elem]);
                } else if (atype == AttributeType::UnsignedInt) {
                    ctx.AddF32("{}=utof(stage_in.in_attr{}.{});", inst, index, kSwizzle[elem]);
                } else {
                    ctx.AddF32("{}=stage_in.in_attr{}.{};", inst, index, kSwizzle[elem]);
                }
            } else {
                ctx.AddF32("{}=stage_in.in_attr{}.{};", inst, index, kSwizzle[elem]);
            }
        } else {
            ctx.AddF32("{}=0.0f;", inst);
        }
        return;
    }
    switch (attr) {
    case IR::Attribute::PositionX:
    case IR::Attribute::PositionY:
    case IR::Attribute::PositionZ:
    case IR::Attribute::PositionW: {
        const u32 elem = static_cast<u32>(attr) - static_cast<u32>(IR::Attribute::PositionX);
        if (ctx.stage == Stage::Fragment) {
            ctx.AddF32("{}=gl_FragCoord.{};", inst, kSwizzle[elem]);
        } else {
            ctx.AddF32("{}=stage_out.gl_Position.{};", inst, kSwizzle[elem]);
        }
        break;
    }
    case IR::Attribute::PointSpriteS:
        ctx.AddF32("{}=gl_PointCoord.x;", inst);
        break;
    case IR::Attribute::PointSpriteT:
        ctx.AddF32("{}=gl_PointCoord.y;", inst);
        break;
    case IR::Attribute::FrontFace:
        ctx.AddF32("{}=gl_FrontFacing?1.0f:-1.0f;", inst);
        break;
    default:
        ctx.AddF32("{}=0.0f;", inst);
        break;
    }
}

void EmitGetAttributeU32(EmitContext& ctx, IR::Inst& inst, IR::Attribute attr, std::string_view) {
    switch (attr) {
    case IR::Attribute::VertexId:
        ctx.AddU32("{}=gl_VertexID;", inst);
        break;
    case IR::Attribute::InstanceId:
        ctx.AddU32("{}=gl_InstanceID;", inst);
        break;
    case IR::Attribute::FrontFace:
        ctx.AddU32("{}=gl_FrontFacing?0xffffffffu:0u;", inst);
        break;
    default:
        ctx.AddU32("{}=0u;", inst);
        break;
    }
}

void EmitSetAttribute(EmitContext& ctx, IR::Attribute attr, std::string_view value, std::string_view) {
    if (!ctx.has_stage_out) {
        return;
    }
    if (ctx.stage == Stage::Geometry) {
        if (IR::IsGeneric(attr)) {
            const u32 index = IR::GenericAttributeIndex(attr);
            const u32 elem = IR::GenericAttributeElement(attr);
            if (index < kMaxGsGenerics) {
                ctx.Add("stage_out.attr[{}].{}={};", index, kSwizzle[elem], value);
            }
            return;
        }
        if (attr >= IR::Attribute::PositionX && attr <= IR::Attribute::PositionW) {
            const u32 elem = static_cast<u32>(attr) - static_cast<u32>(IR::Attribute::PositionX);
            ctx.Add("stage_out.gl_Position.{}={};", kSwizzle[elem], value);
        }
        return;
    }
    if (IR::IsGeneric(attr)) {
        const u32 index = IR::GenericAttributeIndex(attr);
        const u32 elem = IR::GenericAttributeElement(attr);
        if (index < 32 && ctx.generic_outputs[index]) {
            ctx.Add("stage_out.out_attr{}.{}={};", index, kSwizzle[elem], value);
        }
        return;
    }
    switch (attr) {
    case IR::Attribute::PositionX:
    case IR::Attribute::PositionY:
    case IR::Attribute::PositionZ:
    case IR::Attribute::PositionW: {
        const u32 elem = static_cast<u32>(attr) - static_cast<u32>(IR::Attribute::PositionX);
        ctx.Add("stage_out.gl_Position.{}={};", kSwizzle[elem], value);
        break;
    }
    case IR::Attribute::PointSize:
        if (ctx.stores_point_size) {
            ctx.Add("stage_out.gl_PointSize={};", value);
        }
        break;
    case IR::Attribute::ClipDistance0:
    case IR::Attribute::ClipDistance1:
    case IR::Attribute::ClipDistance2:
    case IR::Attribute::ClipDistance3:
    case IR::Attribute::ClipDistance4:
    case IR::Attribute::ClipDistance5:
    case IR::Attribute::ClipDistance6:
    case IR::Attribute::ClipDistance7:
        if (ctx.stores_clip_distance) {
            const u32 idx = static_cast<u32>(attr) - static_cast<u32>(IR::Attribute::ClipDistance0);
            ctx.Add("stage_out.gl_ClipDistance[{}]={};", idx, value);
        }
        break;
    default:
        break;
    }
}

void EmitGetAttributeIndexed(EmitContext& ctx, IR::Inst& inst, std::string_view, std::string_view) {
    ctx.AddF32("{}=0.0f;", inst);
}
void EmitSetAttributeIndexed(EmitContext&, std::string_view, std::string_view, std::string_view) {}
void EmitGetPatch(EmitContext& ctx, IR::Inst& inst, IR::Patch) { ctx.AddF32("{}=0.0f;", inst); }
void EmitSetPatch(EmitContext&, IR::Patch, std::string_view) {}

void EmitSetFragColor(EmitContext& ctx, u32 index, u32 component, std::string_view value) {
    if (index < 8 && ctx.frag_colors[index]) {
        ctx.Add("stage_out.frag_color{}.{}={};", index, kSwizzle[component & 3], value);
    }
}
void EmitSetSampleMask(EmitContext& ctx, std::string_view value) {
    if (ctx.stores_sample_mask) {
        ctx.Add("stage_out.gl_SampleMask={};", value);
    }
}
void EmitSetFragDepth(EmitContext& ctx, std::string_view value) {
    if (ctx.stores_frag_depth) {
        ctx.Add("stage_out.gl_FragDepth={};", value);
    }
}

// Builtins
void EmitWorkgroupId(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32x3("{}=gl_WorkGroupID;", inst); }
void EmitLocalInvocationId(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32x3("{}=gl_LocalInvocationID;", inst); }
void EmitInvocationId(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32("{}=0u;", inst); }
void EmitInvocationInfo(EmitContext& ctx, IR::Inst& inst) {
    if (ctx.stage == Stage::Geometry) {
        ctx.AddU32("{}=(gs_params.verts_per_prim<<16);", inst);
    } else {
        ctx.AddU32("{}=0x00ff0000u;", inst);
    }
}
void EmitSampleId(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32("{}=gl_SampleID;", inst); }
void EmitIsHelperInvocation(EmitContext& ctx, IR::Inst& inst) { ctx.AddU1("{}=simd_is_helper_thread();", inst); }
void EmitYDirection(EmitContext& ctx, IR::Inst& inst) { ctx.AddF32("{}=msl_state.y_direction;", inst); }
void EmitResolutionDownFactor(EmitContext& ctx, IR::Inst& inst) { ctx.AddF32("{}=1.0f;", inst); }
void EmitRenderArea(EmitContext& ctx, IR::Inst& inst) { ctx.AddF32x4("{}=msl_state.render_area;", inst); }

// Local memory
void EmitLoadLocal(EmitContext& ctx, IR::Inst& inst, std::string_view word_offset) {
    ctx.AddU32("{}=lmem[{}];", inst, word_offset);
}
void EmitWriteLocal(EmitContext& ctx, std::string_view word_offset, std::string_view value) {
    ctx.Add("lmem[{}]={};", word_offset, value);
}

// Storage buffers
void EmitLoadStorageU8(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    std::string off;
    const auto w = SsboWordExpr(ctx, binding, offset, &off);
    const auto shift = offset.IsImmediate() ? std::format("{}u", (offset.U32() & 3u) * 8u)
                                            : std::format("((({})&3u)*8u)", off);
    ctx.AddU32("{}=(({})>>{})&0xffu;", inst, w, shift);
}
void EmitLoadStorageS8(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    std::string off;
    const auto w = SsboWordExpr(ctx, binding, offset, &off);
    const auto shift = offset.IsImmediate() ? std::format("{}u", (offset.U32() & 3u) * 8u)
                                            : std::format("((({})&3u)*8u)", off);
    ctx.AddU32("{}=uint(int(char((({})>>{})&0xffu)));", inst, w, shift);
}
void EmitLoadStorageU16(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    std::string off;
    const auto w = SsboWordExpr(ctx, binding, offset, &off);
    const auto shift = offset.IsImmediate() ? std::format("{}u", (offset.U32() & 2u) * 8u)
                                            : std::format("((({})&2u)*8u)", off);
    ctx.AddU32("{}=(({})>>{})&0xffffu;", inst, w, shift);
}
void EmitLoadStorageS16(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    std::string off;
    const auto w = SsboWordExpr(ctx, binding, offset, &off);
    const auto shift = offset.IsImmediate() ? std::format("{}u", (offset.U32() & 2u) * 8u)
                                            : std::format("((({})&2u)*8u)", off);
    ctx.AddU32("{}=uint(int(short((({})>>{})&0xffffu)));", inst, w, shift);
}
void EmitLoadStorage32(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    ctx.AddU32("{}={};", inst, SsboWordExpr(ctx, binding, offset));
}
void EmitLoadStorage64(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    const auto name = SsboName(ctx, binding);
    if (name.empty()) {
        ctx.AddU32x2("{}=uint2(0u);", inst);
        return;
    }
    const auto idx = offset.IsImmediate() ? std::format("{}u", offset.U32() >> 2)
                                          : std::format("(({})>>2)", ctx.var_alloc.Consume(offset));
    ctx.AddU32x2("{}=uint2({}[{}],{}[({})+1u]);", inst, name, idx, name, idx);
}
void EmitLoadStorage128(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset) {
    const auto name = SsboName(ctx, binding);
    if (name.empty()) {
        ctx.AddU32x4("{}=uint4(0u);", inst);
        return;
    }
    const auto idx = offset.IsImmediate() ? std::format("{}u", offset.U32() >> 2)
                                          : std::format("(({})>>2)", ctx.var_alloc.Consume(offset));
    ctx.AddU32x4("{}=uint4({}[{}],{}[({})+1u],{}[({})+2u],{}[({})+3u]);",
                 inst, name, idx, name, idx, name, idx, name, idx);
}
void EmitWriteStorageU8(EmitContext& ctx, const IR::Value& binding, const IR::Value& offset, std::string_view value) {
    const auto name = SsboName(ctx, binding);
    if (name.empty()) return;
    const auto off = ctx.var_alloc.Consume(offset);
    ctx.Add("((device uchar*){})[{}]=uchar({});", name, off, value);
}
void EmitWriteStorageS8(EmitContext& ctx, const IR::Value& binding, const IR::Value& offset, std::string_view value) {
    EmitWriteStorageU8(ctx, binding, offset, value);
}
void EmitWriteStorageU16(EmitContext& ctx, const IR::Value& binding, const IR::Value& offset, std::string_view value) {
    const auto name = SsboName(ctx, binding);
    if (name.empty()) return;
    const auto off = ctx.var_alloc.Consume(offset);
    ctx.Add("((device ushort*){})[({})>>1]=ushort({});", name, off, value);
}
void EmitWriteStorageS16(EmitContext& ctx, const IR::Value& binding, const IR::Value& offset, std::string_view value) {
    EmitWriteStorageU16(ctx, binding, offset, value);
}
void EmitWriteStorage32(EmitContext& ctx, const IR::Value& binding, const IR::Value& offset, std::string_view value) {
    const auto name = SsboName(ctx, binding);
    if (name.empty()) return;
    const auto idx = offset.IsImmediate() ? std::format("{}u", offset.U32() >> 2)
                                          : std::format("(({})>>2)", ctx.var_alloc.Consume(offset));
    ctx.Add("{}[{}]={};", name, idx, value);
}
void EmitWriteStorage64(EmitContext& ctx, const IR::Value& binding, const IR::Value& offset, std::string_view value) {
    const auto name = SsboName(ctx, binding);
    if (name.empty()) return;
    const auto idx = offset.IsImmediate() ? std::format("{}u", offset.U32() >> 2)
                                          : std::format("(({})>>2)", ctx.var_alloc.Consume(offset));
    ctx.Add("{}[{}]=({}).x;{}[({})+1u]=({}).y;", name, idx, value, name, idx, value);
}
void EmitWriteStorage128(EmitContext& ctx, const IR::Value& binding, const IR::Value& offset, std::string_view value) {
    const auto name = SsboName(ctx, binding);
    if (name.empty()) return;
    const auto idx = offset.IsImmediate() ? std::format("{}u", offset.U32() >> 2)
                                          : std::format("(({})>>2)", ctx.var_alloc.Consume(offset));
    ctx.Add("{}[{}]=({}).x;{}[({})+1u]=({}).y;{}[({})+2u]=({}).z;{}[({})+3u]=({}).w;",
            name, idx, value, name, idx, value, name, idx, value, name, idx, value);
}

// Global memory (lowered to storage buffers in typical draws; fallback no-op/0)
void EmitLoadGlobalU8(EmitContext&) { MslNotImplemented(); }
void EmitLoadGlobalS8(EmitContext&) { MslNotImplemented(); }
void EmitLoadGlobalU16(EmitContext&) { MslNotImplemented(); }
void EmitLoadGlobalS16(EmitContext&) { MslNotImplemented(); }
void EmitLoadGlobal32(EmitContext& ctx, IR::Inst& inst, std::string_view) { ctx.AddU32("{}=0u;", inst); }
void EmitLoadGlobal64(EmitContext& ctx, IR::Inst& inst, std::string_view) { ctx.AddU32x2("{}=uint2(0u);", inst); }
void EmitLoadGlobal128(EmitContext& ctx, IR::Inst& inst, std::string_view) { ctx.AddU32x4("{}=uint4(0u);", inst); }
void EmitWriteGlobalU8(EmitContext&) { MslNotImplemented(); }
void EmitWriteGlobalS8(EmitContext&) { MslNotImplemented(); }
void EmitWriteGlobalU16(EmitContext&) { MslNotImplemented(); }
void EmitWriteGlobalS16(EmitContext&) { MslNotImplemented(); }
void EmitWriteGlobal32(EmitContext&, std::string_view, std::string_view) {}
void EmitWriteGlobal64(EmitContext&, std::string_view, std::string_view) {}
void EmitWriteGlobal128(EmitContext&, std::string_view, std::string_view) {}

// Shared memory
void EmitLoadSharedU8(EmitContext& ctx, IR::Inst& inst, std::string_view off) {
    ctx.AddU32("{}=uint(((MSL_SHARED uchar*)smem)[{}]);", inst, off);
}
void EmitLoadSharedS8(EmitContext& ctx, IR::Inst& inst, std::string_view off) {
    ctx.AddU32("{}=uint(int(((MSL_SHARED char*)smem)[{}]));", inst, off);
}
void EmitLoadSharedU16(EmitContext& ctx, IR::Inst& inst, std::string_view off) {
    ctx.AddU32("{}=uint(((MSL_SHARED ushort*)smem)[({})>>1]);", inst, off);
}
void EmitLoadSharedS16(EmitContext& ctx, IR::Inst& inst, std::string_view off) {
    ctx.AddU32("{}=uint(int(((MSL_SHARED short*)smem)[({})>>1]));", inst, off);
}
void EmitLoadSharedU32(EmitContext& ctx, IR::Inst& inst, std::string_view off) {
    ctx.AddU32("{}=smem[({})>>2];", inst, off);
}
void EmitLoadSharedU64(EmitContext& ctx, IR::Inst& inst, std::string_view off) {
    ctx.AddU32x2("{}=uint2(smem[({})>>2],smem[(({})>>2)+1u]);", inst, off, off);
}
void EmitLoadSharedU128(EmitContext& ctx, IR::Inst& inst, std::string_view off) {
    ctx.AddU32x4("{}=uint4(smem[({})>>2],smem[(({})>>2)+1u],smem[(({})>>2)+2u],smem[(({})>>2)+3u]);",
                 inst, off, off, off, off);
}
void EmitWriteSharedU8(EmitContext& ctx, std::string_view off, std::string_view v) {
    ctx.Add("((MSL_SHARED uchar*)smem)[{}]=uchar({});", off, v);
}
void EmitWriteSharedU16(EmitContext& ctx, std::string_view off, std::string_view v) {
    ctx.Add("((MSL_SHARED ushort*)smem)[({})>>1]=ushort({});", off, v);
}
void EmitWriteSharedU32(EmitContext& ctx, std::string_view off, std::string_view v) {
    ctx.Add("smem[({})>>2]={};", off, v);
}
void EmitWriteSharedU64(EmitContext& ctx, std::string_view off, std::string_view v) {
    ctx.Add("smem[({})>>2]=({}).x;smem[(({})>>2)+1u]=({}).y;", off, v, off, v);
}
void EmitWriteSharedU128(EmitContext& ctx, std::string_view off, std::string_view v) {
    ctx.Add("smem[({})>>2]=({}).x;smem[(({})>>2)+1u]=({}).y;smem[(({})>>2)+2u]=({}).z;smem[(({})>>2)+3u]=({}).w;",
            off, v, off, v, off, v, off, v);
}

// Atomics (shared & storage)
#define DEFINE_SHARED_ATOMIC(Name, Fn) \
void EmitSharedAtomic##Name(EmitContext& ctx, IR::Inst& inst, std::string_view off, std::string_view v) { \
    ctx.AddU32("{}=atomic_" #Fn "_explicit((MSL_SHARED atomic_uint*)&smem[({})>>2],{},memory_order_relaxed);", inst, off, v); \
}
DEFINE_SHARED_ATOMIC(IAdd32, fetch_add)
DEFINE_SHARED_ATOMIC(UMin32, fetch_min)
DEFINE_SHARED_ATOMIC(UMax32, fetch_max)
DEFINE_SHARED_ATOMIC(And32, fetch_and)
DEFINE_SHARED_ATOMIC(Or32, fetch_or)
DEFINE_SHARED_ATOMIC(Xor32, fetch_xor)
DEFINE_SHARED_ATOMIC(Exchange32, exchange)
#undef DEFINE_SHARED_ATOMIC

void EmitSharedAtomicSMin32(EmitContext& ctx, IR::Inst& inst, std::string_view off, std::string_view v) {
    ctx.AddU32("{}=uint(atomic_fetch_min_explicit((MSL_SHARED atomic_int*)&smem[({})>>2],int({}),memory_order_relaxed));", inst, off, v);
}
void EmitSharedAtomicSMax32(EmitContext& ctx, IR::Inst& inst, std::string_view off, std::string_view v) {
    ctx.AddU32("{}=uint(atomic_fetch_max_explicit((MSL_SHARED atomic_int*)&smem[({})>>2],int({}),memory_order_relaxed));", inst, off, v);
}
void EmitSharedAtomicInc32(EmitContext& ctx, IR::Inst& inst, std::string_view off, std::string_view) {
    ctx.AddU32("{}=atomic_fetch_add_explicit((MSL_SHARED atomic_uint*)&smem[({})>>2],1u,memory_order_relaxed);", inst, off);
}
void EmitSharedAtomicDec32(EmitContext& ctx, IR::Inst& inst, std::string_view off, std::string_view) {
    ctx.AddU32("{}=atomic_fetch_sub_explicit((MSL_SHARED atomic_uint*)&smem[({})>>2],1u,memory_order_relaxed);", inst, off);
}
void EmitSharedAtomicExchange64(EmitContext&, IR::Inst&, std::string_view, std::string_view) { MslNotImplemented(); }
void EmitSharedAtomicExchange32x2(EmitContext&, IR::Inst&, std::string_view, std::string_view) { MslNotImplemented(); }

#define DEFINE_STORAGE_ATOMIC(Name, Fn) \
void EmitStorageAtomic##Name(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset, std::string_view v) { \
    const auto name = SsboName(ctx, binding); \
    if (name.empty()) { ctx.AddU32("{}=0u;", inst); return; } \
    const auto idx = offset.IsImmediate() ? std::format("{}u", offset.U32() >> 2) : std::format("(({})>>2)", ctx.var_alloc.Consume(offset)); \
    ctx.AddU32("{}=atomic_" #Fn "_explicit((device atomic_uint*)&{}[{}],{},memory_order_relaxed);", inst, name, idx, v); \
}
DEFINE_STORAGE_ATOMIC(IAdd32, fetch_add)
DEFINE_STORAGE_ATOMIC(UMin32, fetch_min)
DEFINE_STORAGE_ATOMIC(UMax32, fetch_max)
DEFINE_STORAGE_ATOMIC(And32, fetch_and)
DEFINE_STORAGE_ATOMIC(Or32, fetch_or)
DEFINE_STORAGE_ATOMIC(Xor32, fetch_xor)
DEFINE_STORAGE_ATOMIC(Exchange32, exchange)
#undef DEFINE_STORAGE_ATOMIC

void EmitStorageAtomicSMin32(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset, std::string_view v) {
    const auto name = SsboName(ctx, binding);
    if (name.empty()) { ctx.AddU32("{}=0u;", inst); return; }
    const auto idx = offset.IsImmediate() ? std::format("{}u", offset.U32() >> 2) : std::format("(({})>>2)", ctx.var_alloc.Consume(offset));
    ctx.AddU32("{}=uint(atomic_fetch_min_explicit((device atomic_int*)&{}[{}],int({}),memory_order_relaxed));", inst, name, idx, v);
}
void EmitStorageAtomicSMax32(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset, std::string_view v) {
    const auto name = SsboName(ctx, binding);
    if (name.empty()) { ctx.AddU32("{}=0u;", inst); return; }
    const auto idx = offset.IsImmediate() ? std::format("{}u", offset.U32() >> 2) : std::format("(({})>>2)", ctx.var_alloc.Consume(offset));
    ctx.AddU32("{}=uint(atomic_fetch_max_explicit((device atomic_int*)&{}[{}],int({}),memory_order_relaxed));", inst, name, idx, v);
}
void EmitStorageAtomicInc32(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset, std::string_view v) {
    EmitStorageAtomicIAdd32(ctx, inst, binding, offset, "1u");
    (void)v;
}
void EmitStorageAtomicDec32(EmitContext& ctx, IR::Inst& inst, const IR::Value& binding, const IR::Value& offset, std::string_view v) {
    EmitStorageAtomicIAdd32(ctx, inst, binding, offset, "0xffffffffu");
    (void)v;
}
void EmitStorageAtomicIAdd64(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicSMin64(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicUMin64(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicSMax64(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicUMax64(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicAnd64(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicOr64(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicXor64(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicExchange64(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicIAdd32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicSMin32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicUMin32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicSMax32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicUMax32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicAnd32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicOr32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicXor32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicExchange32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicAddF32(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicAddF16x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicAddF32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicMinF16x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicMinF32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicMaxF16x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }
void EmitStorageAtomicMaxF32x2(EmitContext&, IR::Inst&, const IR::Value&, const IR::Value&, std::string_view) { MslNotImplemented(); }

void EmitGlobalAtomicIAdd32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicSMin32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicUMin32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicSMax32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicUMax32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicInc32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicDec32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicAnd32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicOr32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicXor32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicExchange32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicIAdd64(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicSMin64(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicUMin64(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicSMax64(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicUMax64(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicAnd64(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicOr64(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicXor64(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicExchange64(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicIAdd32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicSMin32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicUMin32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicSMax32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicUMax32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicAnd32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicOr32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicXor32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicExchange32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicAddF32(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicAddF16x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicAddF32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicMinF16x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicMinF32x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicMaxF16x2(EmitContext&) { MslNotImplemented(); }
void EmitGlobalAtomicMaxF32x2(EmitContext&) { MslNotImplemented(); }

// Warp / SIMD / Derivatives
void EmitLaneId(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32("{}=gl_SubGroupInvocationARB;", inst); }
void EmitVoteAll(EmitContext& ctx, IR::Inst& inst, std::string_view p) { ctx.AddU1("{}=simd_all({});", inst, p); }
void EmitVoteAny(EmitContext& ctx, IR::Inst& inst, std::string_view p) { ctx.AddU1("{}=simd_any({});", inst, p); }
void EmitVoteEqual(EmitContext& ctx, IR::Inst& inst, std::string_view p) { ctx.AddU1("{}=simd_all({})||!simd_any({});", inst, p, p); }
void EmitSubgroupBallot(EmitContext& ctx, IR::Inst& inst, std::string_view p) { ctx.AddU32("{}=uint(ulong(simd_ballot({})));", inst, p); }
void EmitSubgroupEqMask(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32("{}=1u<<gl_SubGroupInvocationARB;", inst); }
void EmitSubgroupLtMask(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32("{}=(1u<<gl_SubGroupInvocationARB)-1u;", inst); }
void EmitSubgroupLeMask(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32("{}=((1u<<gl_SubGroupInvocationARB)-1u)|(1u<<gl_SubGroupInvocationARB);", inst); }
void EmitSubgroupGtMask(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32("{}=~(((1u<<gl_SubGroupInvocationARB)-1u)|(1u<<gl_SubGroupInvocationARB));", inst); }
void EmitSubgroupGeMask(EmitContext& ctx, IR::Inst& inst) { ctx.AddU32("{}=~((1u<<gl_SubGroupInvocationARB)-1u);", inst); }
static void SetInBounds(EmitContext& ctx, IR::Inst& inst) {
    if (IR::Inst* ib = inst.GetAssociatedPseudoOperation(IR::Opcode::GetInBoundsFromOp)) {
        ctx.AddU1("{}=true;", *ib);
        ib->Invalidate();
    }
}
void EmitShuffleIndex(EmitContext& ctx, IR::Inst& inst, std::string_view v, std::string_view idx, std::string_view, std::string_view) {
    ctx.AddU32("{}=simd_shuffle({},{});", inst, v, idx);
    SetInBounds(ctx, inst);
}
void EmitShuffleUp(EmitContext& ctx, IR::Inst& inst, std::string_view v, std::string_view delta, std::string_view, std::string_view) {
    ctx.AddU32("{}=simd_shuffle_up({},{});", inst, v, delta);
    SetInBounds(ctx, inst);
}
void EmitShuffleDown(EmitContext& ctx, IR::Inst& inst, std::string_view v, std::string_view delta, std::string_view, std::string_view) {
    ctx.AddU32("{}=simd_shuffle_down({},{});", inst, v, delta);
    SetInBounds(ctx, inst);
}
void EmitShuffleButterfly(EmitContext& ctx, IR::Inst& inst, std::string_view v, std::string_view mask, std::string_view, std::string_view) {
    ctx.AddU32("{}=simd_shuffle_xor({},{});", inst, v, mask);
    SetInBounds(ctx, inst);
}
void EmitFSwizzleAdd(EmitContext& ctx, IR::Inst& inst, std::string_view a, std::string_view b, std::string_view swizzle) {
    ctx.AddF32("{}=quad_shuffle_xor({},1u)*FSWZ_A[(({})>>((gl_SubGroupInvocationARB&3u)*2u))&3u]+({})*FSWZ_B[(({})>>((gl_SubGroupInvocationARB&3u)*2u))&3u];",
               inst, a, swizzle, b, swizzle);
}
void EmitDPdxFine(EmitContext& ctx, IR::Inst& inst, std::string_view a) { ctx.AddF32("{}=dfdx({});", inst, a); }
void EmitDPdyFine(EmitContext& ctx, IR::Inst& inst, std::string_view a) { ctx.AddF32("{}=dfdy({});", inst, a); }
void EmitDPdxCoarse(EmitContext& ctx, IR::Inst& inst, std::string_view a) { ctx.AddF32("{}=dfdx({});", inst, a); }
void EmitDPdyCoarse(EmitContext& ctx, IR::Inst& inst, std::string_view a) { ctx.AddF32("{}=dfdy({});", inst, a); }

} // namespace Shader::Backend::MSL
