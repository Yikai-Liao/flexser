// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/escape.hpp — Format-Agnostic UTF-8 Scalar & Escape Decoding Primitives
// ----------------------------------------------------------------------------
// Provides validated Unicode scalar encoding (`append_u32_utf8_checked`), hex
// parsing (`hex_nibble`, `parse_fixed_hex`), UTF-16 `\uXXXX` surrogate-pair
// decoding, and parameterized backslash / character-reference unescapers.
// Contains ZERO format-specific policy names; format grammars supply their own
// legality predicates or escape tables at the edge.
// ============================================================================

#include "macros.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace velori::escape {

[[nodiscard]] VELORI_AINLINE bool append_u32_utf8_checked(char*& out, uint32_t cp) noexcept {
    if ((cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) [[unlikely]] {
        return false;
    }
    if (cp <= 0x7Fu) {
        *out++ = static_cast<char>(cp);
    } else if (cp <= 0x7FFu) {
        *out++ = static_cast<char>(0xC0u | (cp >> 6));
        *out++ = static_cast<char>(0x80u | (cp & 0x3Fu));
    } else if (cp <= 0xFFFFu) {
        *out++ = static_cast<char>(0xE0u | (cp >> 12));
        *out++ = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        *out++ = static_cast<char>(0x80u | (cp & 0x3Fu));
    } else {
        *out++ = static_cast<char>(0xF0u | (cp >> 18));
        *out++ = static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
        *out++ = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        *out++ = static_cast<char>(0x80u | (cp & 0x3Fu));
    }
    return true;
}

namespace detail {

inline constexpr std::array<int8_t, 256> kHexNibbleLut = []() consteval {
    std::array<int8_t, 256> t{};
    for (auto& v : t) v = -1;
    for (int i = 0; i <= 9; ++i) t[static_cast<size_t>('0' + i)] = static_cast<int8_t>(i);
    for (int i = 0; i < 6; ++i) {
        t[static_cast<size_t>('a' + i)] = static_cast<int8_t>(10 + i);
        t[static_cast<size_t>('A' + i)] = static_cast<int8_t>(10 + i);
    }
    return t;
}();

[[nodiscard]] VELORI_AINLINE bool parse_fixed_hex(const char* p, size_t digits, uint32_t& out) noexcept {
    uint32_t acc = 0;
    for (size_t k = 0; k < digits; ++k) {
        const int8_t d = kHexNibbleLut[static_cast<uint8_t>(p[k])];
        if (d < 0) return false;
        acc = (acc << 4) | static_cast<uint32_t>(d);
    }
    out = acc;
    return true;
}

// Decodes `\uXXXX` (including UTF-16 surrogate pairs `\uD8xx\uDCxx`) starting after `\u` at `src + i`.
[[nodiscard]] inline bool decode_u16_escape(
    const char* src, size_t len, size_t& i, char*& out) noexcept {
    uint32_t u1 = 0;
    if (i + 4u > len || !parse_fixed_hex(src + i, 4u, u1)) return false;
    i += 4u;
    if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
        uint32_t u2 = 0;
        if (i + 6u > len || src[i] != '\\' || src[i + 1u] != 'u' ||
            !parse_fixed_hex(src + i + 2u, 4u, u2) || u2 < 0xDC00u || u2 > 0xDFFFu) {
            return false;
        }
        i += 6u;
        return append_u32_utf8_checked(out, 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u)));
    }
    return append_u32_utf8_checked(out, u1);
}

// Standard C/RFC-style 1-byte backslash escape table (`\" \\ \/ \b \f \n \r \t`).
inline constexpr std::array<char, 256> kStandardBackslashLut = []() consteval {
    std::array<char, 256> t{};
    t[static_cast<uint8_t>('"')]  = '"';
    t[static_cast<uint8_t>('\\')] = '\\';
    t[static_cast<uint8_t>('/')]  = '/';
    t[static_cast<uint8_t>('b')]  = '\b';
    t[static_cast<uint8_t>('f')]  = '\f';
    t[static_cast<uint8_t>('n')]  = '\n';
    t[static_cast<uint8_t>('r')]  = '\r';
    t[static_cast<uint8_t>('t')]  = '\t';
    return t;
}();

[[nodiscard]] inline bool unescape_backslash_from(
    const char* src, size_t len, const char* first, char* dst,
    size_t& out_len, bool strict_standard) noexcept {
    char* out = dst;
    size_t i = 0;
    for (const char* found = first; found != nullptr;
         found = i == len ? nullptr : static_cast<const char*>(std::memchr(src + i, '\\', len - i))) {
        const size_t bs_pos = static_cast<size_t>(found - src);
        if (bs_pos > i) {
            std::memcpy(out, src + i, bs_pos - i);
            out += (bs_pos - i);
        }
        i = bs_pos + 1u;
        if (i >= len) return false;
        const auto esc = static_cast<uint8_t>(src[i++]);
        const char simple = kStandardBackslashLut[esc];
        if (simple != 0) {
            *out++ = simple;
        } else if (esc == 'u') {
            if (!decode_u16_escape(src, len, i, out)) return false;
        } else if (!strict_standard && esc == 'U') {
            uint32_t cp = 0;
            if (i + 8u > len || !parse_fixed_hex(src + i, 8u, cp) || !append_u32_utf8_checked(out, cp)) return false;
            i += 8u;
        } else if (!strict_standard && esc == '0') {
            *out++ = '\0';
        } else if (!strict_standard) {
            *out++ = static_cast<char>(esc);
        } else {
            return false;
        }
    }
    if (i < len) {
        std::memcpy(out, src + i, len - i);
        out += len - i;
    }
    out_len = static_cast<size_t>(out - dst);
    return true;
}

} // namespace detail

[[nodiscard]] VELORI_AINLINE int hex_nibble(char c) noexcept {
    return detail::kHexNibbleLut[static_cast<uint8_t>(c)];
}

[[nodiscard]] inline bool validate_backslash_escapes(const char* src, size_t len) noexcept {
    size_t i = 0;
    while (i < len) {
        const auto* bs = static_cast<const char*>(std::memchr(src + i, '\\', len - i));
        if (!bs) return true;
        i = static_cast<size_t>(bs - src) + 1u;
        if (i == len) return false;
        const auto code = static_cast<uint8_t>(src[i++]);
        if (detail::kStandardBackslashLut[code] != 0) continue;
        char bytes[4];
        char* out = bytes;
        if (code != 'u' || !detail::decode_u16_escape(src, len, i, out)) return false;
    }
    return true;
}

[[nodiscard]] inline bool unescape_backslash_into(
    const char* src, size_t len, char* dst, size_t& out_len, bool strict_standard = true) noexcept {
    if (len == 0) { out_len = 0; return true; }
    const auto* first = static_cast<const char*>(std::memchr(src, '\\', len));
    return detail::unescape_backslash_from(src, len, first, dst, out_len, strict_standard);
}

// Generic `&#...;` / `&#x...;` numeric character reference decoder parameterized by `ValidCpPred`.
template <auto ValidCpPred>
[[nodiscard]] inline bool decode_numeric_char_ref(
    const char* src, size_t len, size_t& i, char*& out, bool strict) noexcept {
    size_t j = i + 2u;
    uint32_t cp = 0;
    bool ok = false;
    if (j < len && (src[j] == 'x' || (!strict && src[j] == 'X'))) {
        ++j;
        while (j < len && src[j] != ';') {
            const int8_t d = detail::kHexNibbleLut[static_cast<uint8_t>(src[j])];
            if (d < 0 || cp > 0x10FFFFu) { ok = false; break; }
            cp = (cp << 4) | static_cast<uint32_t>(d);
            ok = true;
            ++j;
        }
    } else {
        while (j < len && src[j] != ';') {
            const uint8_t d = static_cast<uint8_t>(src[j] - '0');
            if (d > 9u || cp > 0x10FFFFu) { ok = false; break; }
            cp = cp * 10u + d;
            ok = true;
            ++j;
        }
    }
    if (!ok || j >= len || src[j] != ';') {
        if (strict) return false;
        *out++ = '&';
        ++i;
        return true;
    }
    i = j + 1u;
    if (ValidCpPred(cp) && append_u32_utf8_checked(out, cp)) return true;
    if (strict) return false;
    *out++ = '\xEF'; *out++ = '\xBF'; *out++ = '\xBD';
    return true;
}

} // namespace velori::escape
