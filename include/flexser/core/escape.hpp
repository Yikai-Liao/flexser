// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/escape.hpp — Single Authority for Hex, UTF-8 Scalar & Escape Decoding
// ============================================================================

#include "macros.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace flexser::escape {

enum EscapeFlags : uint8_t {
    kEscapeStrict       = 0u,
    kEscapeSingleQuote  = 1u << 0, // allow \'
    kEscapeHex2         = 1u << 1, // allow \xHH -> U+00HH
    kEscapeVTabNul      = 1u << 2, // allow \v and \0 (when not followed by '0'..'9')
    kEscapeLineCont     = 1u << 3, // allow \<LF>, \<CR><LF>, \<U+2028>, \<U+2029>
    kEscapePassthrough  = 1u << 4, // non-digit unknown \c -> c (ECMA-51 JSON5)
    kAllowRawTab        = 1u << 5, // allow raw 0x09 inside quoted string (Hjson)
    kAllowRawCtrlNoCrLf = 1u << 6, // allow raw <0x20 except \n and \r (ECMA-51 JSON5)
};

enum class EscapeStep : uint8_t {
    Ok = 0,
    Unclosed = 1,
    Invalid = 2,
};

[[nodiscard]] constexpr bool is_allowed_raw_ctrl(uint8_t b, uint8_t flags) noexcept {
    if (flags == kEscapeStrict) return false;
    if ((flags & kAllowRawCtrlNoCrLf) != 0u) return b != uint8_t('\n') && b != uint8_t('\r');
    if ((flags & kAllowRawTab) != 0u) return b == uint8_t('\t');
    return false;
}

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

[[nodiscard]] FLEXSER_AINLINE bool append_utf8(std::string& out, uint32_t cp) noexcept {
    char buf[4];
    char* p = buf;
    if (!append_u32_utf8_checked(p, cp)) return false;
    out.append(buf, static_cast<size_t>(p - buf));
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

[[nodiscard]] FLEXSER_AINLINE bool parse_hex2(const char* p, uint32_t& out) noexcept {
    return detail::parse_fixed_hex(p, 2u, out);
}

[[nodiscard]] FLEXSER_AINLINE bool parse_hex4(const char* p, uint32_t& out) noexcept {
    return detail::parse_fixed_hex(p, 4u, out);
}

[[nodiscard]] inline bool decode_utf16_escape(
    const char* src, size_t len, size_t& i, std::string& out) noexcept {
    char buf[4];
    char* p = buf;
    if (!detail::decode_u16_escape(src, len, i, p)) return false;
    out.append(buf, static_cast<size_t>(p - buf));
    return true;
}

// Decodes one escape sequence starting right AFTER the leading '\\' (`p` points to escape char).
// Writes 0..4 UTF-8 bytes into `out` (caller guarantees >= 4 bytes available) and advances `p`.
[[nodiscard]] FLEXSER_AINLINE EscapeStep decode_backslash_step(
    const char*& p, const char* end, uint8_t flags, char*& out) noexcept {
    if (p >= end) [[unlikely]] return EscapeStep::Unclosed;
    const uint8_t esc = static_cast<uint8_t>(*p++);
    if (flags == kEscapeStrict) [[likely]] {
        const char simple = detail::kStandardBackslashLut[esc];
        if (simple != 0) [[likely]] {
            *out++ = simple;
            return EscapeStep::Ok;
        }
        if (esc == 'u') {
            size_t rel = 0;
            if (!detail::decode_u16_escape(p, static_cast<size_t>(end - p), rel, out)) [[unlikely]]
                return EscapeStep::Invalid;
            p += rel;
            return EscapeStep::Ok;
        }
        return EscapeStep::Invalid;
    }

    if ((flags & kEscapeLineCont) != 0u) {
        if (esc == '\n') return EscapeStep::Ok;
        if (esc == '\r') {
            if (p < end && *p == '\n') ++p;
            return EscapeStep::Ok;
        }
        if (esc == 0xE2u && static_cast<size_t>(end - p) >= 2u &&
            static_cast<uint8_t>(p[0]) == 0x80u &&
            (static_cast<uint8_t>(p[1]) == 0xA8u || static_cast<uint8_t>(p[1]) == 0xA9u)) {
            p += 2u;
            return EscapeStep::Ok;
        }
    }

    const char simple = detail::kStandardBackslashLut[esc];
    if (simple != 0) {
        *out++ = simple;
        return EscapeStep::Ok;
    }
    if (esc == '\'' && (flags & kEscapeSingleQuote) != 0u) {
        *out++ = '\'';
        return EscapeStep::Ok;
    }
    if (esc == 'u') {
        size_t rel = 0;
        if (!detail::decode_u16_escape(p, static_cast<size_t>(end - p), rel, out))
            return EscapeStep::Invalid;
        p += rel;
        return EscapeStep::Ok;
    }
    if ((flags & kEscapeVTabNul) != 0u) {
        if (esc == 'v') { *out++ = '\v'; return EscapeStep::Ok; }
        if (esc == '0') {
            if (p < end && static_cast<uint8_t>(*p - '0') <= 9u) return EscapeStep::Invalid;
            *out++ = '\0';
            return EscapeStep::Ok;
        }
    }
    if (esc == 'x' && (flags & kEscapeHex2) != 0u) {
        uint32_t cp = 0;
        if (static_cast<size_t>(end - p) < 2u || !detail::parse_fixed_hex(p, 2u, cp))
            return EscapeStep::Invalid;
        p += 2u;
        (void)append_u32_utf8_checked(out, cp);
        return EscapeStep::Ok;
    }
    if ((flags & kEscapePassthrough) != 0u) {
        if (esc >= '1' && esc <= '9') return EscapeStep::Invalid;
        *out++ = static_cast<char>(esc);
        return EscapeStep::Ok;
    }
    return EscapeStep::Invalid;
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
