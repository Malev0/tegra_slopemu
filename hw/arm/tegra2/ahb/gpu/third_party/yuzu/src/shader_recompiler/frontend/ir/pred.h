// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <format>

namespace Shader::IR {

enum class Pred : u64 {
    P0,
    P1,
    P2,
    P3,
    P4,
    P5,
    P6,
    PT,
    // SM 7.0+ uniform predicates UP0-UP6, after PT. UPT has no IR predicate: the SM80
    // frontend reads it as true and drops writes to it.
    UP0,
    UP1,
    UP2,
    UP3,
    UP4,
    UP5,
    UP6,
};

constexpr size_t NUM_USER_PREDS = 7;
constexpr size_t NUM_PREDS = 15;

[[nodiscard]] constexpr size_t PredIndex(Pred pred) noexcept {
    return static_cast<size_t>(pred);
}

} // namespace Shader::IR

template <>
struct std::formatter<Shader::IR::Pred> {
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.begin();
    }
    template <typename FormatContext>
    auto format(const Shader::IR::Pred& pred, FormatContext& ctx) const {
        if (pred == Shader::IR::Pred::PT) {
            return std::format_to(ctx.out(), "PT");
        } else if (static_cast<int>(pred) > 7) {
            return std::format_to(ctx.out(), "UP{}", static_cast<int>(pred) - 8);
        } else {
            return std::format_to(ctx.out(), "P{}", static_cast<int>(pred));
        }
    }
};
