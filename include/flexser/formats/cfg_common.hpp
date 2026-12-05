// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/document.hpp"
#include "../core/escape.hpp"
#include "../core/numbers.hpp"
#include "../core/result.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace flexser::detail::cfg {

[[nodiscard]] constexpr bool env_key_char(char c, bool first) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
           (!first && ((c >= '0' && c <= '9') || c == '.'));
}

[[nodiscard]] inline NodeKind bare_config_kind(std::string_view value) noexcept {
    if (value == "true" || value == "false") return NodeKind::Bool;
    switch (num::classify_relaxed_number(value)) {
        case num::NumLexKind::Int:   return NodeKind::Int;
        case num::NumLexKind::Float: return NodeKind::Float;
        default:                     return NodeKind::String;
    }
}

} // namespace flexser::detail::cfg
