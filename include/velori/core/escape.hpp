// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/escape.hpp — Validated UTF-8 Codepoint & String Unescaping Primitives
// ----------------------------------------------------------------------------
// Single authority for XML character/named entity unescaping and JSON/TOML/INI
// backslash unescaping. Strictly enforces Unicode scalar validity (rejecting
// lone UTF-16 surrogates `[0xD800, 0xDFFF]`, `> 0x10FFFF`, and XML `&#0;`).
// ============================================================================

#include "macros.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace velori::escape {

// Appends a validated Unicode scalar value as UTF-8. Returns `false` on surrogates or `> 0x10FFFF`.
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

// W3C XML 1.0 Section 2.2 valid Char production (`&#0;` and surrogates are forbidden).
[[nodiscard]] constexpr bool is_valid_xml_char_ref(uint32_t cp) noexcept {
    return cp == 0x9u || cp == 0xAu || cp == 0xDu ||
           (cp >= 0x20u && cp <= 0xD7FFu) ||
           (cp >= 0xE000u && cp <= 0xFFFDu) ||
           (cp >= 0x10000u && cp <= 0x10FFFFu);
}

// Decodes `&#...;` or `&#x...;` starting at `src + i` (`src[i] == '&'`, `src[i+1] == '#'`).
[[nodiscard]] inline bool decode_xml_numeric_ref(
    const char* src, size_t len, size_t& i, char*& out, bool strict_entities) noexcept {
    size_t j = i + 2u;
    uint32_t cp = 0;
    bool ok = false;
    if (j < len && (src[j] == 'x' || (!strict_entities && src[j] == 'X'))) {
        ++j;
        while (j < len && src[j] != ';') {
            const int8_t d = kHexNibbleLut[static_cast<uint8_t>(src[j])];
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
        if (strict_entities) return false;
        *out++ = '&';
        ++i;
        return true;
    }
    i = j + 1u;
    if (is_valid_xml_char_ref(cp) && append_u32_utf8_checked(out, cp)) {
        return true;
    }
    if (strict_entities) return false;
    // Safe U+FFFD replacement (`EF BF BD`) guarantees valid UTF-8 output in lenient mode.
    *out++ = '\xEF'; *out++ = '\xBF'; *out++ = '\xBD';
    return true;
}

// Decodes one XML `&...;` entity starting at `src + i`.
[[nodiscard]] VELORI_AINLINE bool decode_xml_amp(
    const char* src, size_t len, size_t& i, char*& out, bool strict_entities) noexcept {
    const size_t rest = len - i;
    if (rest >= 4u) {
        if (std::memcmp(src + i + 1u, "lt;", 3) == 0)  { *out++ = '<';  i += 4u; return true; }
        if (std::memcmp(src + i + 1u, "gt;", 3) == 0)  { *out++ = '>';  i += 4u; return true; }
        if (rest >= 5u && std::memcmp(src + i + 1u, "amp;", 4) == 0)  { *out++ = '&';  i += 5u; return true; }
        if (rest >= 6u && std::memcmp(src + i + 1u, "quot;", 5) == 0) { *out++ = '"';  i += 6u; return true; }
        if (rest >= 6u && std::memcmp(src + i + 1u, "apos;", 5) == 0) { *out++ = '\''; i += 6u; return true; }
        if (src[i + 1u] == '#') {
            return decode_xml_numeric_ref(src, len, i, out, strict_entities);
        }
    }
    if (strict_entities) return false;
    *out++ = '&';
    ++i;
    return true;
}

// Decodes `\uXXXX` (including UTF-16 surrogate pairs) starting after `\u` at `src + i`.
[[nodiscard]] inline bool decode_json_u16_escape(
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
        const uint32_t cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
        return append_u32_utf8_checked(out, cp);
    }
    return append_u32_utf8_checked(out, u1);
}

inline constexpr std::array<char, 256> kJsonSimpleEscLut = []() consteval {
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

} // namespace detail

[[nodiscard]] VELORI_AINLINE int hex_nibble(char c) noexcept {
    return detail::kHexNibbleLut[static_cast<uint8_t>(c)];
}

namespace detail {

[[nodiscard]] constexpr bool is_xml_special(char byte, bool attribute) noexcept {
    return byte == '&' || byte == '\r' || (attribute && (byte == '\n' || byte == '\t'));
}

[[nodiscard]] inline size_t copy_xml_literal_prefix(
    const char* src, size_t len, char* dst, bool attribute) noexcept {
    if (len < 16) return 0;
    size_t run = 0;
    while (run < len && !is_xml_special(src[run], attribute)) ++run;
    if (run) std::memcpy(dst, src, run);
    return run;
}

// copy_prefix writes a literal run and returns its length. It may leave a short tail here.
template <typename CopyLiteralPrefix>
[[nodiscard]] inline bool unescape_xml_with(
    const char* src, size_t len, char* dst, size_t& out_len,
    bool strict_entities, bool attribute, CopyLiteralPrefix copy_prefix) noexcept {
    char* out = dst;
    for (size_t i = 0; i < len;) {
        const size_t run = copy_prefix(src + i, len - i, out, attribute);
        if (run != 0) {
            out += run;
            i += run;
            if (i == len) break;
        }
        const char byte = src[i];
        if (byte == '&') {
            if (!detail::decode_xml_amp(src, len, i, out, strict_entities)) return false;
            continue;
        }
        ++i;
        if (byte == '\r') {
            if (i < len && src[i] == '\n') ++i;
            *out++ = attribute ? ' ' : '\n';
        } else {
            *out++ = (attribute && (byte == '\n' || byte == '\t')) ? ' ' : byte;
        }
    }
    out_len = static_cast<size_t>(out - dst);
    return true;
}

} // namespace detail

// Unescapes XML entities and normalizes literal line endings.
[[nodiscard]] inline bool unescape_xml_into(
    const char* src, size_t len, char* dst, size_t& out_len, bool strict_entities = false, bool attribute = false) noexcept {
    return detail::unescape_xml_with(src, len, dst, out_len, strict_entities, attribute,
                                    [](const char* p, size_t n, char* dst, bool attr) {
                                        return detail::copy_xml_literal_prefix(p, n, dst, attr);
                                    });
}

// Unescapes JSON / TOML / YAML / INI backslash sequences.
[[nodiscard]] inline bool validate_json_escapes(const char* src, size_t len) noexcept {
    size_t i = 0;
    while (i < len) {
        const auto* bs = static_cast<const char*>(std::memchr(src + i, '\\', len - i));
        if (!bs) return true;
        i = static_cast<size_t>(bs - src) + 1;
        if (i == len) return false;
        const auto code = static_cast<uint8_t>(src[i++]);
        if (detail::kJsonSimpleEscLut[code] != 0) continue;
        char bytes[4];
        char* out = bytes;
        if (code != 'u' || !detail::decode_json_u16_escape(src, len, i, out)) return false;
    }
    return true;
}

namespace detail {

// first points to the first backslash in [src, src + len), or is null for a plain span.
[[nodiscard]] inline bool unescape_backslash_from(
    const char* src, size_t len, const char* first, char* dst,
    size_t& out_len, bool strict_json) noexcept {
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
        const char simple = detail::kJsonSimpleEscLut[esc];
        if (simple != 0) {
            *out++ = simple;
        } else if (esc == 'u') {
            if (!detail::decode_json_u16_escape(src, len, i, out)) return false;
        } else if (!strict_json && esc == 'U') {
            uint32_t cp = 0;
            if (i + 8u > len || !detail::parse_fixed_hex(src + i, 8u, cp)) return false;
            i += 8u;
            if (!append_u32_utf8_checked(out, cp)) return false;
        } else if (!strict_json && esc == '0') {
            *out++ = '\0';
        } else if (!strict_json) {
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

[[nodiscard]] inline bool unescape_backslash_into(
    const char* src, size_t len, char* dst, size_t& out_len, bool strict_json = true) noexcept {
    if (len == 0) {
        out_len = 0;
        return true;
    }
    const auto* first = static_cast<const char*>(std::memchr(src, '\\', len));
    return detail::unescape_backslash_from(src, len, first, dst, out_len, strict_json);
}

} // namespace velori::escape
