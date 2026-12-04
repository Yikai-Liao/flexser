// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/document.hpp"
#include "../core/escape.hpp"
#include "../core/numbers.hpp"
#include "../core/result.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace velori::detail::cfg {

[[nodiscard]] constexpr bool env_key_char(char c, bool first) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
           (!first && ((c >= '0' && c <= '9') || c == '.'));
}

struct ConfigKey {
    uint32_t offset, size;
    bool arena;
};

[[nodiscard]] inline NodeKind bare_config_kind(std::string_view value) noexcept {
    if (value == "true" || value == "false") return NodeKind::Bool;
    switch (num::classify_config_number(value)) {
        case num::NumLexKind::Int: return NodeKind::Int;
        case num::NumLexKind::Float: return NodeKind::Float;
        default: return NodeKind::String;
    }
}

// The caller has identified a quoted key and removed the delimiters.
[[nodiscard]] inline Result<ConfigKey> config_key(TapeBuilder& tape, const char* base,
                                                   std::string_view key, char quote) {
    if (quote == '"' && key.find('\\') != std::string_view::npos) {
        uint32_t offset = 0;
        char* dst = tape.arena().alloc_raw(key.size(), offset);
        size_t len = 0;
        if (!escape::unescape_backslash_into(key.data(), key.size(), dst, len, true))
            return Error{ErrorCode::InvalidEscape, static_cast<size_t>(key.data() - base), "invalid quoted key escape"};
        tape.arena().commit_used(offset, len);
        return ConfigKey{offset, static_cast<uint32_t>(len), true};
    }
    return ConfigKey{static_cast<uint32_t>(key.data() - base), static_cast<uint32_t>(key.size()), false};
}

// INI and dotenv supply raw slices after their lexer has located the assignment.
// Quoted values remain strings. Unquoted values retain the common scalar typing.
[[nodiscard]] inline Result<void> emit_config_scalar(
    TapeBuilder& tape, const char* base, uint32_t parent, ConfigKey key, std::string_view raw) {
    auto value = num::trim_ascii(raw);
    NodeKind kind = NodeKind::String;
    bool in_arena = false;
    uint32_t offset = static_cast<uint32_t>(value.data() - base);
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
        value.back() == value.front()) {
        const char quote = value.front();
        const auto inner = value.substr(1, value.size() - 2);
        value = inner;
        ++offset;
        if (quote == '"' && value.find('\\') != std::string_view::npos) {
            auto& arena = tape.arena();
            char* dst = arena.alloc_raw(value.size() + 4u, offset);
            size_t decoded = 0;
            if (!escape::unescape_backslash_into(value.data(), value.size(), dst, decoded, false))
                return Error{ErrorCode::InvalidEscape, static_cast<size_t>(value.data() - base) - 1u,
                             "invalid escape sequence in quoted config string"};
            arena.commit_used(offset, decoded);
            value = arena.view(offset, static_cast<uint32_t>(decoded));
            in_arena = true;
        }
    } else if (!value.empty()) {
        kind = bare_config_kind(value);
    } else {
        offset = 0;
    }
    tape.emit_leaf(kind, parent, key.offset, key.size, key.arena, offset,
                   static_cast<uint32_t>(value.size()), in_arena, kind == NodeKind::Bool && value.front() == 't');
    return {};
}

} // namespace velori::detail::cfg
