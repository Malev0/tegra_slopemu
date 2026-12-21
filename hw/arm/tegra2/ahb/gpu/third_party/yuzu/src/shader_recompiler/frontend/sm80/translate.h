// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"

namespace Shader::Sm80 {

/// Translates the SM80 instructions in [location_begin, location_end) (Maxwell
/// locations, see instruction.h) into @block.
void Translate(Environment& env, IR::Block* block, u32 location_begin, u32 location_end);

/// Emits the disabled-source half of a split LDGSTS instruction.
void TranslateZeroCopy(Environment& env, IR::Block* block, u32 index);

} // namespace Shader::Sm80
