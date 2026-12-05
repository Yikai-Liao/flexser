// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/escape.hpp — Format-Agnostic UTF-8 Scalar & Escape Decoding Primitives
// ============================================================================

#include "macros.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace flexser::escape {

[[nodiscard]] FLEXSER_AINLINE bool append_u32_utf8_checked(char*& out, uint32_t cp) noexcept {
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

[[nodiscard]] FLEXSER_AINLINE bool parse_fixed_hex(const char* p, size_t digits, uint32_t& out) noexcept {
    uint32_t acc = 0;
    for (size_t k = 0; k < digits; ++k) {
        const int8_t d = kHexNibbleLut[static_cast<uint8_t>(p[k])];
        if (d < 0) return false;
        acc = (acc << 4) | static_cast<uint32_t>(d);
    }
    out = acc;
    return true;
}

[[nodiscard]] bool decode_u16_escape(const char* src, size_t len, size_t& i, char*& out) noexcept;
[[nodiscard]] bool unescape_backslash_from(
    const char* src, size_t len, const char* first, char* dst, size_t& out_len, bool strict_standard) noexcept;

} // namespace detail

[[nodiscard]] FLEXSER_AINLINE int hex_nibble(char c) noexcept {
    return detail::kHexNibbleLut[static_cast<uint8_t>(c)];
}

[[nodiscard]] bool validate_backslash_escapes(const char* src, size_t len) noexcept;

[[nodiscard]] inline bool unescape_backslash_into(
    const char* src, size_t len, char* dst, size_t& out_len, bool strict_standard = true) noexcept {
    if (len == 0) { out_len = 0; return true; }
    const auto* first = static_cast<const char*>(std::memchr(src, '\\', len));
    return detail::unescape_backslash_from(src, len, first, dst, out_len, strict_standard);
}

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

} // namespace flexser::escape
