// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <format>

#include "common/div_ceil.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/msl/emit_msl.h"
#include "shader_recompiler/backend/msl/msl_emit_context.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader::Backend::MSL {
namespace {

std::string_view StageName(Stage stage) {
    switch (stage) {
    case Stage::VertexA:
    case Stage::VertexB:
        return "vs";
    case Stage::TessellationControl:
        return "tcs";
    case Stage::TessellationEval:
        return "tes";
    case Stage::Geometry:
        return "gs";
    case Stage::Fragment:
        return "fs";
    case Stage::Compute:
        return "cs";
    }
    return "unk";
}

std::string_view MslInputType(AttributeType type) {
    switch (type) {
    case AttributeType::Float:
        return "float4";
    case AttributeType::SignedInt:
        return "int4";
    case AttributeType::UnsignedInt:
        return "uint4";
    case AttributeType::Disabled:
    default:
        return "float4";
    }
}

std::string_view MslInterpAttr(Interpolation interp) {
    switch (interp) {
    case Interpolation::Smooth:
        return "";
    case Interpolation::Flat:
        return " [[flat]]";
    case Interpolation::NoPerspective:
        return " [[center_no_perspective]]";
    }
    return "";
}

std::string_view MslTextureType(TextureType type, bool is_depth, bool is_ms) {
    if (is_depth) {
        switch (type) {
        case TextureType::Color2D:
        case TextureType::Color2DRect:
            return "depth2d<float>";
        case TextureType::ColorArray2D:
            return "depth2d_array<float>";
        case TextureType::ColorCube:
            return "depthcube<float>";
        case TextureType::ColorArrayCube:
            return "depthcube_array<float>";
        default:
            return "depth2d<float>";
        }
    }
    switch (type) {
    case TextureType::Color1D:
        return "texture1d<float>";
    case TextureType::ColorArray1D:
        return "texture1d_array<float>";
    case TextureType::Color2D:
    case TextureType::Color2DRect:
        return is_ms ? "texture2d_ms<float>" : "texture2d<float>";
    case TextureType::ColorArray2D:
        return is_ms ? "texture2d_ms_array<float>" : "texture2d_array<float>";
    case TextureType::Color3D:
        return "texture3d<float>";
    case TextureType::ColorCube:
        return "texturecube<float>";
    case TextureType::ColorArrayCube:
        return "texturecube_array<float>";
    case TextureType::Buffer:
        return "texture_buffer<float>";
    }
    return "texture2d<float>";
}

std::string_view MslImageType(TextureType type, bool is_written, bool is_read) {
    std::string_view access = (is_written && is_read) ? "access::read_write"
                              : is_written            ? "access::write"
                                                      : "access::read";
    (void)access;
    switch (type) {
    case TextureType::Color1D:
        return is_written && is_read ? "texture1d<uint, access::read_write>"
               : is_written          ? "texture1d<uint, access::write>"
                                     : "texture1d<uint, access::read>";
    case TextureType::ColorArray1D:
        return is_written && is_read ? "texture1d_array<uint, access::read_write>"
               : is_written          ? "texture1d_array<uint, access::write>"
                                     : "texture1d_array<uint, access::read>";
    case TextureType::Color2D:
    case TextureType::Color2DRect:
        return is_written && is_read ? "texture2d<uint, access::read_write>"
               : is_written          ? "texture2d<uint, access::write>"
                                     : "texture2d<uint, access::read>";
    case TextureType::ColorArray2D:
        return is_written && is_read ? "texture2d_array<uint, access::read_write>"
               : is_written          ? "texture2d_array<uint, access::write>"
                                     : "texture2d_array<uint, access::read>";
    case TextureType::Color3D:
        return is_written && is_read ? "texture3d<uint, access::read_write>"
               : is_written          ? "texture3d<uint, access::write>"
                                     : "texture3d<uint, access::read>";
    case TextureType::Buffer:
        return is_written && is_read ? "texture_buffer<uint, access::read_write>"
               : is_written          ? "texture_buffer<uint, access::write>"
                                     : "texture_buffer<uint, access::read>";
    default:
        return "texture2d<uint, access::read_write>";
    }
}

} // namespace

EmitContext::EmitContext(IR::Program& program, Bindings& bindings, const Profile& profile_,
                         const RuntimeInfo& runtime_info_, bool emit_gs_capture_)
    : info{program.info}, profile{profile_}, runtime_info{runtime_info_}, stage{program.stage},
      stage_name{StageName(program.stage)}, emit_gs_capture{emit_gs_capture_} {
    header += "#include <metal_stdlib>\nusing namespace metal;\n\n";
    DefineHelperFunctions();
    SetupStageIO();
    SetupConstantBuffers(bindings);
    SetupStorageBuffers(bindings);
    SetupTextures(bindings);
    SetupImages(bindings);
}

void EmitContext::DefineHelperFunctions() {
    header +=
        "inline int ftoi(float x) { return as_type<int>(x); }\n"
        "inline uint ftou(float x) { return as_type<uint>(x); }\n"
        "inline float itof(int x) { return as_type<float>(x); }\n"
        "inline float utof(uint x) { return as_type<float>(x); }\n"
        "inline uint packHalf2x16(float2 v) { return as_type<uint>(half2(v)); }\n"
        "inline float2 unpackHalf2x16(uint v) { return float2(as_type<half2>(v)); }\n"
        "inline uint packFloat2x16(half2 v) { return as_type<uint>(v); }\n"
        "inline half2 unpackFloat2x16(uint v) { return as_type<half2>(v); }\n"
        "inline ulong packUint2x32(uint2 v) { return ulong(v.x) | (ulong(v.y) << 32); }\n"
        "inline uint2 unpackUint2x32(ulong v) { return uint2(uint(v), uint(v >> 32)); }\n"
        "inline uint bitfieldInsert(uint base, uint insert, int offset, int bits) {\n"
        "  if (bits <= 0) return base;\n"
        "  if (bits >= 32) return insert;\n"
        "  uint mask = ((1u << uint(bits)) - 1u) << uint(offset);\n"
        "  return (base & ~mask) | ((insert << uint(offset)) & mask);\n"
        "}\n"
        "inline uint bitfieldUExtract(uint val, int offset, int bits) {\n"
        "  if (bits <= 0) return 0u;\n"
        "  if (bits >= 32) return val;\n"
        "  return (val >> uint(offset)) & ((1u << uint(bits)) - 1u);\n"
        "}\n"
        "inline uint bitfieldSExtract(uint val, int offset, int bits) {\n"
        "  if (bits <= 0) return 0u;\n"
        "  if (bits >= 32) return val;\n"
        "  int shift = 32 - bits;\n"
        "  return uint((int(val) << (shift - offset)) >> shift);\n"
        "}\n"
        "inline int findUMsb(uint v) { return v == 0u ? -1 : int(31u - clz(v)); }\n"
        "inline int findSMsb(int v) {\n"
        "  uint u = v < 0 ? ~uint(v) : uint(v);\n"
        "  return u == 0u ? -1 : int(31u - clz(u));\n"
        "}\n"
        "inline uint uaddCarry(uint a, uint b, thread uint& carry) {\n"
        "  uint r = a + b; carry = r < a ? 1u : 0u; return r;\n"
        "}\n"
        "inline uint usubBorrow(uint a, uint b, thread uint& borrow) {\n"
        "  borrow = a < b ? 1u : 0u; return a - b;\n"
        "}\n"
        "struct MslDrawState { float y_direction; float clip_y_scale; float z_scale; float z_bias; float4 render_area; };\n"
        "struct GsVertex { float4 gl_Position; float4 attr[16]; };\n"
        "struct GsIndirectArgs { atomic_uint vertex_count; uint instance_count; uint vertex_start; uint base_instance; };\n"
        "struct GsParams { uint prim_count; uint verts_per_prim; uint out_topo; uint max_out_verts; uint indexed; uint base_vertex; };\n";

    if (info.uses_fswzadd) {
        header += "constant float FSWZ_A[4] = {-1.f, 1.f, -1.f, 0.f};\n"
                  "constant float FSWZ_B[4] = {-1.f, -1.f, 1.f, -1.f};\n";
    }
    header += "\n";
}

void EmitContext::SetupStageIO() {
    if (stage == Stage::VertexA || stage == Stage::VertexB) {
        std::string in_struct;
        for (u32 i = 0; i < IR::NUM_GENERICS; ++i) {
            if (!info.loads.Generic(i)) {
                continue;
            }
            generic_inputs[i] = true;
            const auto ty = MslInputType(runtime_info.generic_input_types[i]);
            in_struct += std::format("  {} in_attr{} [[attribute({})]];\n", ty, i, i);
        }
        if (!in_struct.empty()) {
            has_stage_in = true;
            header += "struct StageIn {\n" + in_struct + "};\n\n";
            entry_params.push_back("StageIn stage_in [[stage_in]]");
        }
        if (info.loads[IR::Attribute::VertexId] || emit_gs_capture) {
            entry_params.push_back("uint gl_VertexID [[vertex_id]]");
        }
        if (emit_gs_capture) {
            entry_params.push_back(
                std::format("device GsVertex* gs_capture [[buffer({})]]", kGsCaptureBufferIndex));
        }
        if (info.loads[IR::Attribute::InstanceId]) {
            entry_params.push_back("uint gl_InstanceID [[instance_id]]");
        }

        has_stage_out = true;
        header += "struct StageOut {\n";
        header += "  float4 gl_Position [[position]];\n";
        if (info.stores[IR::Attribute::PointSize]) {
            stores_point_size = true;
            header += "  float gl_PointSize [[point_size]];\n";
        }
        if (info.stores.ClipDistances()) {
            stores_clip_distance = true;
            num_clip_distances = 8;
            header += "  float gl_ClipDistance[8] [[clip_distance]];\n";
        }
        for (u32 i = 0; i < IR::NUM_GENERICS; ++i) {
            if (!info.stores.Generic(i)) {
                continue;
            }
            generic_outputs[i] = true;
            header += std::format("  float4 out_attr{} [[user(locn{})]];\n", i, i);
        }
        header += "};\n\n";
    } else if (stage == Stage::Fragment) {
        std::string in_struct;
        for (u32 i = 0; i < IR::NUM_GENERICS; ++i) {
            if (!info.loads.Generic(i) || !runtime_info.previous_stage_stores.Generic(i)) {
                continue;
            }
            generic_inputs[i] = true;
            const auto interp = MslInterpAttr(info.interpolation[i]);
            in_struct += std::format("  float4 in_attr{} [[user(locn{})]]{};\n", i, i, interp);
        }
        if (!in_struct.empty()) {
            has_stage_in = true;
            header += "struct StageIn {\n" + in_struct + "};\n\n";
            entry_params.push_back("StageIn stage_in [[stage_in]]");
        }
        if (info.loads.AnyComponent(IR::Attribute::PositionX)) {
            entry_params.push_back("float4 gl_FragCoord [[position]]");
        }
        if (info.loads[IR::Attribute::FrontFace]) {
            entry_params.push_back("bool gl_FrontFacing [[front_facing]]");
        }
        if (info.loads[IR::Attribute::PointSpriteS] || info.loads[IR::Attribute::PointSpriteT]) {
            entry_params.push_back("float2 gl_PointCoord [[point_coord]]");
        }
        if (info.uses_sample_id) {
            entry_params.push_back("uint gl_SampleID [[sample_id]]");
        }

        has_stage_out = true;
        header += "struct StageOut {\n";
        bool any_out = false;
        for (u32 rt = 0; rt < 8; ++rt) {
            if (info.stores_frag_color[rt]) {
                frag_colors[rt] = true;
                header += std::format("  float4 frag_color{} [[color({})]];\n", rt, rt);
                any_out = true;
            }
        }
        if (info.stores_frag_depth) {
            stores_frag_depth = true;
            header += "  float gl_FragDepth [[depth(any)]];\n";
            any_out = true;
        }
        if (info.stores_sample_mask) {
            stores_sample_mask = true;
            header += "  uint gl_SampleMask [[sample_mask]];\n";
            any_out = true;
        }
        if (!any_out) {
            frag_colors[0] = true;
            header += "  float4 frag_color0 [[color(0)]];\n";
        }
        header += "};\n\n";
    } else if (stage == Stage::Geometry) {
        has_stage_out = true;
        for (u32 i = 0; i < IR::NUM_GENERICS; ++i) {
            if (info.stores.Generic(i)) {
                generic_outputs[i] = true;
            }
            if (info.loads.Generic(i)) {
                generic_inputs[i] = true;
            }
        }
        entry_params.push_back("device const GsVertex* gs_in [[buffer(20)]]");
        entry_params.push_back("device GsVertex* gs_out [[buffer(21)]]");
        entry_params.push_back("device GsIndirectArgs* gs_indirect [[buffer(22)]]");
        entry_params.push_back("constant GsParams& gs_params [[buffer(23)]]");
        entry_params.push_back("device const uint* gs_indices [[buffer(24)]]");
        entry_params.push_back("uint gs_gid [[thread_position_in_grid]]");
    } else if (stage == Stage::Compute) {
        entry_params.push_back("uint3 gl_WorkGroupID [[threadgroup_position_in_grid]]");
        entry_params.push_back("uint3 gl_LocalInvocationID [[thread_position_in_threadgroup]]");
        entry_params.push_back("uint3 gl_GlobalInvocationID [[thread_position_in_grid]]");
        entry_params.push_back("uint gl_LocalInvocationIndex [[thread_index_in_threadgroup]]");
        entry_params.push_back("uint3 gl_NumWorkGroups [[threadgroups_per_grid]]");
    }

    if (stage == Stage::VertexA || stage == Stage::VertexB || stage == Stage::Fragment) {
        entry_params.push_back(
            std::format("constant MslDrawState& msl_state [[buffer({})]]", kStateBufferIndex));
    }
    if (info.uses_subgroup_invocation_id || info.uses_subgroup_mask || info.uses_fswzadd) {
        entry_params.push_back("uint gl_SubGroupInvocationARB [[thread_index_in_simdgroup]]");
    }
}

void EmitContext::SetupConstantBuffers(Bindings& bindings) {
    u32 local_slot = 0;
    for (const auto& desc : info.constant_buffer_descriptors) {
        const std::string name = std::format("{}_cbuf{}", stage_name, desc.index);
        if (desc.index < cbuf_names.size()) {
            cbuf_names[desc.index] = name;
        }
        entry_params.push_back(std::format("constant float4* {} [[buffer({})]]", name,
                                           kUniformBufferBase + local_slot));
        local_slot += desc.count;
        bindings.uniform_buffer += desc.count;
    }
}

void EmitContext::SetupStorageBuffers(Bindings& bindings) {
    u32 local_slot = 0;
    for (const auto& desc : info.storage_buffers_descriptors) {
        const std::string name = std::format("{}_ssbo{}", stage_name, local_slot);
        ssbo_names.push_back(name);
        entry_params.push_back(
            std::format("device uint* {} [[buffer({})]]", name, kStorageBufferBase + local_slot));
        local_slot += desc.count;
        bindings.storage_buffer += desc.count;
    }
}

void EmitContext::SetupTextures(Bindings& bindings) {
    u32 local_tex = 0;
    texture_buffers.reserve(info.texture_buffer_descriptors.size());
    for (const auto& desc : info.texture_buffer_descriptors) {
        texture_buffers.push_back({local_tex, desc.count, false});
        entry_params.push_back(
            std::format("texture_buffer<float> tex{} [[texture({})]]", local_tex, local_tex));
        local_tex += desc.count;
        bindings.texture += desc.count;
    }
    textures.reserve(info.texture_descriptors.size());
    for (const auto& desc : info.texture_descriptors) {
        textures.push_back({local_tex, desc.count, desc.is_depth});
        const auto ttype = MslTextureType(desc.type, desc.is_depth, desc.is_multisample);
        if (desc.count > 1) {
            entry_params.push_back(std::format("array<{}, {}> tex{} [[texture({})]]", ttype,
                                               desc.count, local_tex, local_tex));
            entry_params.push_back(std::format("array<sampler, {}> samp{} [[sampler({})]]",
                                               desc.count, local_tex, local_tex & 15u));
        } else {
            entry_params.push_back(
                std::format("{} tex{} [[texture({})]]", ttype, local_tex, local_tex));
            entry_params.push_back(
                std::format("sampler samp{} [[sampler({})]]", local_tex, local_tex & 15u));
        }
        local_tex += desc.count;
        bindings.texture += desc.count;
    }
}

void EmitContext::SetupImages(Bindings& bindings) {
    u32 local_img = static_cast<u32>(texture_buffers.size() + textures.size());
    image_buffers.reserve(info.image_buffer_descriptors.size());
    for (const auto& desc : info.image_buffer_descriptors) {
        image_buffers.push_back({local_img, desc.count, false});
        const auto itype = MslImageType(TextureType::Buffer, desc.is_written, desc.is_read);
        entry_params.push_back(std::format("{} img{} [[texture({})]]", itype, local_img, local_img));
        local_img += desc.count;
        bindings.image += desc.count;
    }
    images.reserve(info.image_descriptors.size());
    for (const auto& desc : info.image_descriptors) {
        images.push_back({local_img, desc.count, false});
        const auto itype = MslImageType(desc.type, desc.is_written, desc.is_read);
        entry_params.push_back(std::format("{} img{} [[texture({})]]", itype, local_img, local_img));
        local_img += desc.count;
        bindings.image += desc.count;
    }
}

std::string EmitContext::BuildEntrySignature(u32 shared_memory_size) const {
    const bool spill = stage == Stage::Compute && shared_memory_size > kNativeSharedBytes;
    std::string sig = spill ? "#define MSL_SHARED device\n#define MSL_SHARED_FENCE mem_flags::mem_device\n"
                            : "#define MSL_SHARED threadgroup\n#define MSL_SHARED_FENCE mem_flags::mem_threadgroup\n";
    if (stage == Stage::VertexA || stage == Stage::VertexB) {
        sig += emit_gs_capture ? "vertex void main0(\n" : "vertex StageOut main0(\n";
    } else if (stage == Stage::Fragment) {
        sig += "fragment StageOut main0(\n";
    } else if (stage == Stage::Compute || stage == Stage::Geometry) {
        sig += "kernel void main0(\n";
    } else {
        sig += "void main0(\n";
    }
    for (size_t i = 0; i < entry_params.size(); ++i) {
        sig += "  " + entry_params[i];
        if (i + 1 < entry_params.size()) {
            sig += ",";
        }
        sig += "\n";
    }
    if (spill) {
        sig += std::format(", device uint* scratch [[buffer({})]]\n", kScratchIndex);
    }
    sig += ") {\n";
    if (stage == Stage::Geometry) {
        sig += "if (gs_gid >= gs_params.prim_count) return;\n"
               "uint gs_base = gs_gid * gs_params.verts_per_prim;\n"
               "GsVertex stage_out{};\n"
               "GsVertex gs_strip0{}, gs_strip1{};\n"
               "uint gs_strip_n = 0u;\n";
    } else if (has_stage_out) {
        sig += "StageOut stage_out{};\n";
    }
    if (spill) {
        sig += "uint group_index = gl_WorkGroupID.x + gl_NumWorkGroups.x * "
               "(gl_WorkGroupID.y + gl_NumWorkGroups.y * gl_WorkGroupID.z);\n";
        sig += std::format("device uint* smem = scratch + group_index * {}u;\n",
                           Common::DivCeil(shared_memory_size, 4U));
    } else if (shared_memory_size > 0 && stage == Stage::Compute) {
        sig += std::format("threadgroup uint smem[{}];\n", Common::DivCeil(shared_memory_size, 4U));
    }
    return sig;
}

std::string EmitContext::BuildReturnStatement() const {
    if (stage == Stage::Geometry) {
        return "return;";
    }
    if (stage == Stage::VertexA || stage == Stage::VertexB) {
        if (emit_gs_capture) {
            std::string cap = "{ GsVertex _gv{}; _gv.gl_Position = stage_out.gl_Position;";
            for (u32 i = 0; i < kMaxGsGenerics; ++i) {
                if (generic_outputs[i]) {
                    cap += std::format(" _gv.attr[{}] = stage_out.out_attr{};", i, i);
                }
            }
            cap += " gs_capture[gl_VertexID] = _gv; } return;";
            return cap;
        }
        return "{ stage_out.gl_Position.y *= msl_state.clip_y_scale;"
               " stage_out.gl_Position.z = stage_out.gl_Position.z * msl_state.z_scale +"
               " stage_out.gl_Position.w * msl_state.z_bias; } return stage_out;";
    }
    if (has_stage_out) {
        return "return stage_out;";
    }
    return "return;";
}

} // namespace Shader::Backend::MSL
