// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../simd_hwy_internal.hpp"

#include <flexser/core/escape.hpp>
#include <flexser/core/markup_engine.hpp>
#include <flexser/core/utf8_dfa.hpp>

#include <array>
#include <bit>
#include <cstring>

namespace flexser::core::markup {
namespace detail {
[[nodiscard]] FLEXSER_AINLINE bool decode_xml_numeric_ref(
    const char* src, size_t len, size_t& i, char*& out, bool strict) noexcept {
    return escape::decode_numeric_char_ref<is_valid_xml_char_ref>(src, len, i, out, strict);
}

[[nodiscard]] bool validate_xml_decl(std::string_view decl_inner, bool& out_standalone_yes) noexcept;


[[nodiscard]] constexpr bool is_xml_special(char c, bool attribute) noexcept {
    return c == '&' || c == '\r' || (attribute && (c == '\n' || c == '\t'));
}

[[nodiscard]] inline bool unescape_xml_into(
    const char* src, size_t len, char* dst, size_t& out_len,
    bool strict, bool attribute = false) noexcept {
    char* out = dst;
    size_t i = 0;
    while (i < len) {
        const char c = src[i];
        if (!is_xml_special(c, attribute)) {
            *out++ = c;
            ++i;
            continue;
        }
        if (c == '\r') {
            if (i + 1u < len && src[i + 1u] == '\n') ++i;
            *out++ = attribute ? ' ' : '\n';
            ++i;
            continue;
        }
        if (c == '\n' || c == '\t') {
            *out++ = ' ';
            ++i;
            continue;
        }
        if (i + 1u < len && src[i + 1u] == '#') {
            if (!decode_xml_numeric_ref(src, len, i, out, strict)) return false;
            continue;
        }
        const auto* semi_p = static_cast<const char*>(std::memchr(src + i + 1u, ';', len - (i + 1u)));
        if (!semi_p) {
            if (strict) return false;
            *out++ = '&';
            ++i;
            continue;
        }
        const size_t semi = static_cast<size_t>(semi_p - src);
        const std::string_view en(src + i + 1u, semi - (i + 1u));
        if (en == "lt")   { *out++ = '<';  i = semi + 1u; continue; }
        if (en == "gt")   { *out++ = '>';  i = semi + 1u; continue; }
        if (en == "amp")  { *out++ = '&';  i = semi + 1u; continue; }
        if (en == "quot") { *out++ = '"';  i = semi + 1u; continue; }
        if (en == "apos") { *out++ = '\''; i = semi + 1u; continue; }
        if (strict) return false;
        *out++ = '&';
        ++i;
    }
    out_len = static_cast<size_t>(out - dst);
    return true;
}

} // namespace detail


namespace detail {
inline constexpr std::array<uint8_t, 256> kXmlNameStopLut = []() consteval {
    std::array<uint8_t, 256> t{};
    for (size_t c = 0; c <= 0x20u; ++c) t[c] = 1u;
    for (char c : {'>', '/', '=', '?'}) t[static_cast<uint8_t>(c)] = 1u;
    return t;
}();

[[nodiscard]] FLEXSER_AINLINE constexpr bool is_xml_name_stop(uint8_t c) noexcept {
    return kXmlNameStopLut[c] != 0u;
}

[[nodiscard]] constexpr bool is_valid_xml_name_start(uint8_t c) noexcept {
    return (static_cast<uint8_t>((c | 0x20u) - 'a') <= 25u) || c == '_' || c == ':' || c >= 0x80u;
}

inline constexpr auto kXmlAsciiNameChar = []() consteval {
    std::array<bool, 256> valid{};
    for (uint8_t c = 0; c < 128; ++c)
        valid[c] = is_valid_xml_name_start(c) || (c >= '0' && c <= '9') || c == '.' || c == '-';
    return valid;
}();

[[nodiscard]] constexpr bool is_valid_ascii_xml_char(uint8_t c) noexcept {
    return c >= 0x20u || c == '\n' || c == '\r' || c == '\t';
}

[[nodiscard]] inline uint32_t xml_codepoint(std::string_view text, size_t& i) noexcept {
    const uint8_t first = static_cast<uint8_t>(text[i++]);
    if (first < 0x80u) return first;
    const unsigned width = first < 0xE0u ? 2u : first < 0xF0u ? 3u : 4u;
    uint32_t cp = first & (0x7Fu >> width);
    if (i + width - 1u > text.size()) { i = text.size(); return 0; }
    for (unsigned j = 1; j < width; ++j) cp = (cp << 6) | (static_cast<uint8_t>(text[i++]) & 0x3Fu);
    return cp;
}

[[nodiscard]] constexpr bool xml_name_start(uint32_t c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == ':' || c == '_'
        || (c >= 0xC0 && c <= 0xD6) || (c >= 0xD8 && c <= 0xF6)
        || (c >= 0xF8 && c <= 0x2FF) || (c >= 0x370 && c <= 0x37D)
        || (c >= 0x37F && c <= 0x1FFF) || (c >= 0x200C && c <= 0x200D)
        || (c >= 0x2070 && c <= 0x218F) || (c >= 0x2C00 && c <= 0x2FEF)
        || (c >= 0x3001 && c <= 0xD7FF) || (c >= 0xF900 && c <= 0xFDCF)
        || (c >= 0xFDF0 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0xEFFFF);
}

[[nodiscard]] inline bool valid_xml_name(std::string_view name) noexcept {
    if (name.empty()) return false;
    size_t i = 0;
    if (!xml_name_start(xml_codepoint(name, i))) return false;
    while (i < name.size()) {
        const auto ascii = static_cast<uint8_t>(name[i]);
        if (kXmlAsciiNameChar[ascii]) { ++i; continue; }
        if (ascii < 0x80u) return false;
        const uint32_t c = xml_codepoint(name, i);
        if (!xml_name_start(c) && c != 0xB7 && !(c >= 0x300 && c <= 0x36F) && !(c >= 0x203F && c <= 0x2040))
            return false;
    }
    return true;
}

[[nodiscard]] inline size_t find_end2(const char* buf, size_t len, size_t pos, char c0, char c1) noexcept {
    while (pos + 1u < len) {
        const size_t hit = pos + simd::find_byte(buf + pos, (len - 1u) - pos, c0);
        if (hit + 1u >= len) return std::string_view::npos;
        if (buf[hit + 1u] == c1) return hit + 2u;
        pos = hit + 1u;
    }
    return std::string_view::npos;
}

[[nodiscard]] inline size_t find_end3(const char* buf, size_t len, size_t pos, char c0, char c1, char c2) noexcept {
    while (pos + 2u < len) {
        const size_t gt = pos + 2u + simd::find_byte(buf + pos + 2u, len - (pos + 2u), c2);
        if (gt >= len) return std::string_view::npos;
        if (buf[gt - 2u] == c0 && buf[gt - 1u] == c1) return gt + 1u;
        pos = gt - 1u;
    }
    return std::string_view::npos;
}

[[nodiscard]] inline size_t skip_doctype(const char* buf, size_t len, size_t pos) noexcept {
    int bdepth = 0;
    char quote = 0;
    for (size_t i = pos; i < len; ++i) {
        const char c = buf[i];
        if (quote != 0) { if (c == quote) quote = 0; }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '[') ++bdepth;
        else if (c == ']' && bdepth > 0) --bdepth;
        else if (c == '>' && bdepth == 0) return i + 1u;
    }
    return std::string_view::npos;
}

struct LexedMarkup {
    EventKind kind = EventKind::Eof;
    size_t name_off = 0;
    size_t name_len = 0;
    size_t span_off = 0;
    size_t span_len = 0;
    size_t next_pos = 0;
    bool has_attrs = false;
    bool has_amp_cr = false;
    bool doctype = false;
    bool has_non_ascii = false;
};

struct TextScanFlags {
    size_t lt_pos = 0;
    bool has_amp_or_cr = false;
    bool has_rbracket = false;
    bool has_non_ascii = false;
    bool has_bad_ctrl = false;
};


[[nodiscard]] size_t find_tag_gt_shared(const char* buf, size_t len, size_t pos, bool& out_has_amp_or_cr) noexcept;
[[nodiscard]] Result<void> check_xml_characters(std::string_view input, const ParseOptions& opts);
[[nodiscard]] bool pack_escaped_attrs_to_arena(
    StringArena& arena, const char* raw_p, size_t raw_len, bool strict_xml, uint32_t& out_block_off);
[[nodiscard]] bool lex_xml_construct_shared(
    const char* buf, size_t len, size_t lt, const ParseOptions& opts,
    LexedMarkup& out, Error& err, bool begins_document = true);

} // namespace detail
} // namespace flexser::core::markup
