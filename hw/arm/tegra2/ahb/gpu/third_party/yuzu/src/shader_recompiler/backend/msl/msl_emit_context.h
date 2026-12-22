// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "shader_recompiler/backend/msl/msl_var_alloc.h"
#include "shader_recompiler/stage.h"

namespace Shader {
struct Info;
struct Profile;
struct RuntimeInfo;
} // namespace Shader

namespace Shader::Backend {
struct Bindings;
}

namespace Shader::IR {
class Inst;
struct Program;
} // namespace Shader::IR

namespace Shader::Backend::MSL {

struct TextureImageDefinition {
    u32 binding;
    u32 count;
    bool is_depth{};
};

class EmitContext {
public:
    explicit EmitContext(IR::Program& program, Bindings& bindings, const Profile& profile_,
                         const RuntimeInfo& runtime_info_, bool emit_gs_capture_ = false);

    template <MslVarType type, typename... Args>
    void Add(const char* format_str, IR::Inst& inst, Args&&... args) {
        const auto var_def{var_alloc.AddDefine(inst, type)};
        if (var_def.empty()) {
            code += std::vformat(format_str + 3, std::make_format_args(args...));
        } else {
            code += std::vformat(format_str, std::make_format_args(var_def, args...));
        }
        code += '\n';
    }

    template <typename... Args>
    void AddU1(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::U1>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddF16x2(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::F16x2>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddU32(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::U32>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddF32(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::F32>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddU64(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::U64>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddF64(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::F64>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddU32x2(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::U32x2>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddF32x2(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::F32x2>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddU32x3(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::U32x3>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddF32x3(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::F32x3>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddU32x4(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::U32x4>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddF32x4(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::F32x4>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddPrecF32(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::PrecF32>(format_str, inst, args...);
    }

    template <typename... Args>
    void AddPrecF64(const char* format_str, IR::Inst& inst, Args&&... args) {
        Add<MslVarType::PrecF64>(format_str, inst, args...);
    }

    template <typename... Args>
    void Add(const char* format_str, Args&&... args) {
        code += std::vformat(format_str, std::make_format_args(args...));
        code += '\n';
    }

    std::string BuildEntrySignature(u32 shared_memory_size) const;
    std::string BuildReturnStatement() const;

    std::string header;
    std::string code;
    VarAlloc var_alloc;
    const Info& info;
    const Profile& profile;
    const RuntimeInfo& runtime_info;

    Stage stage{};
    std::string_view stage_name = "invalid";

    std::vector<TextureImageDefinition> texture_buffers;
    std::vector<TextureImageDefinition> image_buffers;
    std::vector<TextureImageDefinition> textures;
    std::vector<TextureImageDefinition> images;

    /* Per-stage parameter declarations collected for main0(...). */
    std::vector<std::string> entry_params;
    /* Mapping from Maxwell cbuf index -> local parameter name. */
    std::array<std::string, 32> cbuf_names{};
    /* Local SSBO parameter names. */
    std::vector<std::string> ssbo_names;

    u32 num_safety_loop_vars{};
    bool uses_cc_carry{};
    bool emit_gs_capture{};
    bool has_stage_in{};
    bool has_stage_out{};
    std::array<bool, 32> generic_inputs{};
    std::array<bool, 32> generic_outputs{};
    std::array<bool, 8> frag_colors{};
    bool stores_frag_depth{};
    bool stores_sample_mask{};
    bool stores_point_size{};
    bool stores_clip_distance{};
    u32 num_clip_distances{};

private:
    void DefineHelperFunctions();
    void SetupStageIO();
    void SetupConstantBuffers(Bindings& bindings);
    void SetupStorageBuffers(Bindings& bindings);
    void SetupTextures(Bindings& bindings);
    void SetupImages(Bindings& bindings);
};

} // namespace Shader::Backend::MSL
