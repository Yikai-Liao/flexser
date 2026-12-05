// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json_scan.hpp — Highway-Free Public Stage-1 Declarations
// ============================================================================

#include "../core/arena.hpp"
#include "../core/escape.hpp"
#include "../core/numbers.hpp"
#include "../core/result.hpp"
#include "../core/simd_scan.hpp"
#include "../core/tape.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace velori::json {

struct ParseOptions {
    bool validate_utf8 = true;
    uint32_t max_depth = 512;
};

namespace detail {

[[nodiscard]] constexpr bool is_json_whitespace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

struct Stage1Result {
    size_t count = 0;
    bool has_backslash = false;
    bool unclosed_quote = false;
    bool control_in_string = false;
    bool has_non_ascii = false;
};

[[nodiscard]] Stage1Result extract_json_tokens(
    const char* buf, size_t len, uint32_t* __restrict out_start) noexcept;

struct JsonScratch {
    velori::PodBuffer<uint32_t> offsets;

    void release_if_oversized() noexcept {
        offsets.shrink_if_huge(1024u * 1024u);
    }
};

JsonScratch& tls_json_scratch() noexcept;

[[nodiscard]] VELORI_AINLINE NodeKind classify_json_scalar(std::string_view token) noexcept {
    if (token.empty()) [[unlikely]] return NodeKind::Text;
    const char c0 = token[0];
    if (static_cast<uint8_t>(c0 - '0') <= 9u || c0 == '-') [[likely]] {
        switch (num::classify_strict_decimal(token.data(), token.size())) {
            case num::NumLexKind::Int:   return NodeKind::Int;
            case num::NumLexKind::Float: return NodeKind::Float;
            default:                     return NodeKind::Text;
        }
    }
    if (c0 == 't') return (token.size() == 4u && velori::detail::load_u32_le(token.data()) == velori::detail::load_u32_le("true")) ? NodeKind::Bool : NodeKind::Text;
    if (c0 == 'f') return velori::detail::fast_eq(token, "false") ? NodeKind::Bool : NodeKind::Text;
    if (c0 == 'n') return (token.size() == 4u && velori::detail::load_u32_le(token.data()) == velori::detail::load_u32_le("null")) ? NodeKind::Null : NodeKind::Text;
    return NodeKind::Text;
}

} // namespace detail
} // namespace velori::json
