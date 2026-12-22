// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader::Backend::MSL {

inline constexpr u32 kUniformBufferBase = 0;
inline constexpr u32 kMaxUniformBuffers = 11;
inline constexpr u32 kStateBufferIndex = 11;
// Reserve the last Metal buffer for threadgroup storage above Apple's 32 KiB.
inline constexpr u32 kScratchIndex = 30;
inline constexpr u32 kNativeSharedBytes = 32768;
inline constexpr u32 kStorageBufferBase = 12;
inline constexpr u32 kMaxStorageBuffers = 7;
inline constexpr u32 kGsCaptureBufferIndex = 19;
inline constexpr u32 kVertexBufferBase = 20;
inline constexpr u32 kMaxVertexBuffers = 11;
inline constexpr u32 kMaxGsGenerics = 16;

[[nodiscard]] std::string EmitMSL(const Profile& profile, const RuntimeInfo& runtime_info,
                                  IR::Program& program, Bindings& bindings,
                                  bool emit_gs_capture = false);

[[nodiscard]] inline std::string EmitMSL(const Profile& profile, IR::Program& program) {
    Bindings binding;
    return EmitMSL(profile, {}, program, binding, false);
}

} // namespace Shader::Backend::MSL
