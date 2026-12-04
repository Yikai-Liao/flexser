// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// xml/parser.hpp — Unified Highway SIMD XML Lexer, DOM Builder & `PullParser`
// ----------------------------------------------------------------------------
// Combines:
//   1. Single-load 64-byte Highway Bitmask Window (`classify_xml_window64`)
//      processing multiple `<tag>` / `</tag>` tokens per 64B cacheline in L1
//      registers without redundant vector reloads.
//   2. Single authoritative `lex_xml_construct` shared by BOTH `xml::parse`
//      (for cross-boundary / `<!` / `<?` / `'` constructs) and `PullParser`.
//   3. Parse-time unescaping into `StringArena` so `const Document` is 100%
//      immutable and thread-safe (`0` arena bytes on unescaped XML).
// ============================================================================

#include "../core/attribute.hpp"
#include "../core/document.hpp"
#include "../core/escape.hpp"
#include "../core/result.hpp"
#include "../core/simd_scan.hpp"
#include "../core/small_stack.hpp"
#include "../core/utf8_dfa.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <hwy/highway.h>

namespace velori::xml {

struct ParseOptions {
    bool validate_utf8 = true;
    bool preserve_comments = false;
    bool preserve_whitespace = false;
    bool strict_xml = true;
    bool check_tag_balance = true;
    uint32_t max_depth = 1024;
};

} // namespace velori::xml

#ifdef VELORI_WITH_EXPAT
#include "dtd_parser.hpp"
#endif

namespace velori::xml {

enum class EventKind : uint8_t {
    Eof = 0,
    StartElement,
    EmptyElement,
    EndElement,
    Text,
    CData,
    Comment,
    PI,
    Error,
};

struct PullEvent {
    EventKind kind = EventKind::Eof;
    std::string_view name{};
    std::string_view text{};
    AttributeRange attrs{};
    StringArena* scratch = nullptr;
    bool self_closing = false;
    bool may_have_escape = false;
    mutable bool unescape_cached = false;
    mutable std::string_view cached_unescaped{};

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return kind != EventKind::Eof && kind != EventKind::Error;
    }

    [[nodiscard]] std::string_view unescaped_text() const {
        if (!may_have_escape || !scratch) return text;
        if (unescape_cached) return cached_unescaped;
        unescape_cached = true;
        if (simd::find_amp_or_cr(text.data(), text.size()) >= text.size()) {
            cached_unescaped = text;
            return text;
        }
        uint32_t off = 0;
        char* dst = scratch->alloc_raw(text.size() + 4u, off);
        size_t ulen = 0;
        (void)escape::unescape_xml_into(text.data(), text.size(), dst, ulen, false);
        scratch->commit_used(off, ulen);
        cached_unescaped = scratch->view(off, static_cast<uint32_t>(ulen));
        return cached_unescaped;
    }

    [[nodiscard]] constexpr AttributeRange attributes() const noexcept { return attrs; }
    [[nodiscard]] Attribute attr(std::string_view key) const noexcept { return attrs.find(key); }
    template <typename T>
    [[nodiscard]] T attr(std::string_view key, T fallback = T{}) const noexcept {
        return attrs.find(key).as<T>(fallback);
    }
};

namespace detail {

inline constexpr std::array<uint8_t, 256> kXmlNameStopLut = []() consteval {
    std::array<uint8_t, 256> t{};
    for (size_t c = 0; c <= 0x20u; ++c) t[c] = 1u;
    t[static_cast<uint8_t>('>')] = 1u;
    t[static_cast<uint8_t>('/')] = 1u;
    t[static_cast<uint8_t>('=')] = 1u;
    t[static_cast<uint8_t>('?')] = 1u;
    return t;
}();

[[nodiscard]] VELORI_AINLINE constexpr bool is_xml_name_stop(uint8_t c) noexcept {
    return kXmlNameStopLut[c] != 0u;
}

[[nodiscard]] constexpr bool is_valid_xml_name_start(uint8_t c) noexcept {
    return (static_cast<uint8_t>((c | 0x20u) - 'a') <= 25u) || c == '_' || c == ':' || c >= 0x80u;
}

// ASCII NameChar shared by the lexer and the Unicode name validator.
inline constexpr auto kXmlAsciiNameChar = [] {
    std::array<bool, 256> valid{};
    for (uint8_t c = 0; c < 128; ++c)
        valid[c] = is_valid_xml_name_start(c) || (c >= '0' && c <= '9') || c == '.' || c == '-';
    return valid;
}();

[[nodiscard]] constexpr bool xml_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Caller has validated UTF-8, except for explicit lenient mode.
[[nodiscard]] inline uint32_t xml_codepoint(std::string_view text, size_t& i) noexcept {
    const uint8_t first = static_cast<uint8_t>(text[i++]);
    if (first < 0x80u) return first;
    unsigned width = first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4;
    uint32_t cp = first & (0x7Fu >> width);
    if (i + width - 1 > text.size()) { i = text.size(); return 0; }
    for (unsigned j = 1; j < width; ++j) cp = (cp << 6) | (static_cast<uint8_t>(text[i++]) & 0x3F);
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
        if (kXmlAsciiNameChar[ascii]) {
            ++i;
            continue;
        }
        if (ascii < 0x80) return false;
        const uint32_t c = xml_codepoint(name, i);
        if (!xml_name_start(c) && c != 0xB7 && !(c >= 0x300 && c <= 0x36F) &&
            !(c >= 0x203F && c <= 0x2040)) return false;
    }
    return true;
}

[[nodiscard]] inline size_t find_end2(const char* buf, size_t len, size_t pos, char c0, char c1) noexcept {
    while (pos + 1u < len) {
        const size_t hit = pos + simd::find_char(buf + pos, (len - 1u) - pos, c0);
        if (hit + 1u >= len) return std::string_view::npos;
        if (buf[hit + 1u] == c1) return hit + 2u;
        pos = hit + 1u;
    }
    return std::string_view::npos;
}

[[nodiscard]] inline size_t find_end3(const char* buf, size_t len, size_t pos, char c0, char c1, char c2) noexcept {
    while (pos + 2u < len) {
        const size_t gt = pos + 2u + simd::find_char(buf + pos + 2u, len - (pos + 2u), c2);
        if (gt >= len) return std::string_view::npos;
        if (buf[gt - 2u] == c0 && buf[gt - 1u] == c1) return gt + 1u;
        pos = gt - 1u;
    }
    return std::string_view::npos;
}

[[nodiscard]] inline size_t skip_doctype(const char* buf, size_t len, size_t pos) noexcept {
    int bracket_depth = 0;
    char quote = 0;
    for (size_t i = pos; i < len; ++i) {
        const char c = buf[i];
        if (quote != 0) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '[') {
            ++bracket_depth;
        } else if (c == ']' && bracket_depth > 0) {
            --bracket_depth;
        } else if (c == '>' && bracket_depth == 0) {
            return i + 1u;
        }
    }
    return std::string_view::npos;
}

HWY_BEFORE_NAMESPACE();

[[nodiscard]] HWY_ATTR inline size_t find_tag_gt(
    const char* buf, size_t len, size_t pos, bool& out_has_amp_or_cr) noexcept {
    using namespace simd::XmlQuoteState;
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const auto v_gt  = hn::Set(d, uint8_t('>'));
    const auto v_dq  = hn::Set(d, uint8_t('"'));
    const auto v_sq  = hn::Set(d, uint8_t('\''));
    const auto v_amp = hn::Set(d, uint8_t('&'));
    const auto v_cr  = hn::Set(d, uint8_t('\r'));
    const auto v_lf = hn::Set(d, uint8_t('\n'));
    const auto v_tab = hn::Set(d, uint8_t('\t'));

    out_has_amp_or_cr = false;
    uint32_t qstate = kOutside;
    const size_t N = hn::Lanes(d);

    while (pos < len) {
        alignas(64) uint8_t tail_buf[64]{};
        const size_t rem = len - pos;
        const size_t step_len = rem >= 64u ? 64u : rem;
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(buf + pos);
        if (rem < 64u) {
            std::memcpy(tail_buf, buf + pos, rem);
            ptr = tail_buf;
        }

        uint64_t gt_m = 0, dq_m = 0, sq_m = 0, esc_m = 0;
        for (size_t off = 0; off < 64u; off += N) {
            const auto v = hn::LoadU(d, ptr + off);
            gt_m  |= simd::mask_bits_u64(d, hn::Eq(v, v_gt)) << off;
            dq_m  |= simd::mask_bits_u64(d, hn::Eq(v, v_dq)) << off;
            const auto m_sq = hn::Eq(v, v_sq);
            if (!hn::AllFalse(d, m_sq)) sq_m |= simd::mask_bits_u64(d, m_sq) << off;
            const auto m_esc = hn::Or(hn::Or(hn::Eq(v, v_amp), hn::Eq(v, v_cr)),
                                      hn::Or(hn::Eq(v, v_lf), hn::Eq(v, v_tab)));
            if (!hn::AllFalse(d, m_esc)) esc_m |= simd::mask_bits_u64(d, m_esc) << off;
        }
        const uint64_t valid_m = (step_len == 64u) ? ~uint64_t{0} : ((uint64_t{1} << step_len) - 1u);
        gt_m &= valid_m; dq_m &= valid_m; sq_m &= valid_m; esc_m &= valid_m;

        if (sq_m == 0 && qstate != kSQuote) [[likely]] {
            uint64_t q_carry = (qstate == kDQuote) ? ~uint64_t{0} : 0ULL;
            const uint64_t in_dq = (dq_m | q_carry) ? simd::prefix_xor_64(dq_m, q_carry) : 0ULL;
            const uint64_t unq_gt = gt_m & ~in_dq;
            if (unq_gt != 0) {
                const auto hit = static_cast<uint32_t>(std::countr_zero(unq_gt));
                const uint64_t before_gt = (hit == 0u) ? 0ULL : ((uint64_t{1} << hit) - 1u);
                if ((esc_m & before_gt) != 0) out_has_amp_or_cr = true;
                return pos + hit;
            }
            if (esc_m != 0) out_has_amp_or_cr = true;
            qstate = q_carry ? kDQuote : kOutside;
            pos += step_len;
            continue;
        }

        for (size_t i = 0; i < step_len; ++i) {
            const uint8_t b = ptr[i];
            if (qstate == kOutside && b == '>') return pos + i;
            if (b == '&' || b == '\r' || b == '\n' || b == '\t') out_has_amp_or_cr = true;
            qstate = simd::kXmlQuoteDfa.step(qstate, b);
        }
        pos += step_len;
    }
    return std::string_view::npos;
}

HWY_AFTER_NAMESPACE();

// These XML special bytes have distinct low nibbles; unused entries never match.
[[nodiscard]] consteval std::array<uint8_t, 16> xml_special_bytes(
    bool attribute, bool reject_lt = false) {
    std::array<uint8_t, 16> table{};
    table[0] = 1;
    for (uint8_t byte = 1; byte < 128; ++byte) {
        if (escape::detail::is_xml_special(static_cast<char>(byte), attribute) || (reject_lt && byte == '<'))
            table[byte & 15u] = byte;
    }
    return table;
}

HWY_BEFORE_NAMESPACE();

#if HWY_TARGET != HWY_SCALAR
template <typename D, typename V>
[[nodiscard]] HWY_ATTR VELORI_AINLINE auto xml_special_mask(D d, V bytes, V table) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const auto nibbles = hn::And(bytes, hn::Set(d, uint8_t{15}));
    return hn::Eq(bytes, hn::TableLookupBytes(table, nibbles));
}
#endif

[[nodiscard]] HWY_ATTR inline bool unescape_xml_span(
    const char* src, size_t len, char* dst, size_t& out_len,
    bool strict, bool attribute = false) noexcept {
#if HWY_TARGET == HWY_SCALAR
    return escape::unescape_xml_into(src, len, dst, out_len, strict, attribute);
#else
    if (len < 64)
        return escape::unescape_xml_into(src, len, dst, out_len, strict, attribute);
    auto prefix = [](const char* p, size_t size, char* dst, bool attr) HWY_ATTR {
        namespace hn = hwy::HWY_NAMESPACE;
        const hn::CappedTag<uint8_t, 64> d;
        const size_t width = hn::Lanes(d);
        alignas(16) static constexpr std::array tables{xml_special_bytes(false), xml_special_bytes(true)};
        const auto table = hn::LoadDup128(d, tables[attr].data());
        size_t i = 0;
        for (; size - i >= width; i += width) {
            const auto bytes = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p + i));
            const auto hit = xml_special_mask(d, bytes, table);
            if (!hn::AllFalse(d, hit)) {
                const auto count = static_cast<size_t>(hn::FindKnownFirstTrue(d, hit));
                if (count) std::memcpy(dst + i, p + i, count);
                return i + count;
            }
            hn::StoreU(bytes, d, reinterpret_cast<uint8_t*>(dst + i));
        }
        return i + escape::detail::copy_xml_literal_prefix(p + i, size - i, dst + i, attr);
    };
    return escape::detail::unescape_xml_with(src, len, dst, out_len, strict, attribute, prefix);
#endif
}

HWY_AFTER_NAMESPACE();

// The lexer has already checked strict attribute syntax and literal '<'.
[[nodiscard]] inline bool pack_escaped_attrs_to_arena(
    StringArena& arena, const char* raw_p, size_t raw_len,
    bool strict_xml, uint32_t& out_block_off) {
    const size_t block_start = arena.size();
    uint32_t count = 0;
    (void)arena.alloc_raw(sizeof(count));
    const char* cur = raw_p;
    const char* const end = raw_p + raw_len;
    std::string_view name, value;
    while (velori::detail::next_raw_xml_attr(cur, end, name, value)) {
        const size_t attr_off = arena.size();
        char* attr = arena.alloc_raw(8u + name.size() + value.size() + 4u);
        char* value_out = attr + 8u + name.size();
        size_t value_len = 0;
        if (!unescape_xml_span(value.data(), value.size(), value_out, value_len, strict_xml, strict_xml)) {
            arena.commit_used(block_start, 0);
            return false;
        }
        const auto nlen = static_cast<uint32_t>(name.size());
        const auto vlen = static_cast<uint32_t>(value_len);
        std::memcpy(attr, &nlen, sizeof(nlen));
        std::memcpy(attr + 4u, &vlen, sizeof(vlen));
        std::memcpy(attr + 8u, name.data(), name.size());
        arena.commit_used(attr_off, 8u + name.size() + value_len);
        ++count;
    }
    std::memcpy(arena.base() + block_start, &count, sizeof(count));
    out_block_off = static_cast<uint32_t>(block_start);
    return true;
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
};

[[nodiscard]] inline bool lex_bang_construct(
    const char* buf, size_t len, size_t lt, const ParseOptions& opts, LexedMarkup& out, Error& err) noexcept {
    if (lt + 4u <= len && buf[lt + 2u] == '-' && buf[lt + 3u] == '-') {
        const size_t end = find_end3(buf, len, lt + 4u, '-', '-', '>');
        if (end == std::string_view::npos) [[unlikely]] {
            err = Error{ErrorCode::UnclosedComment, lt, "unterminated XML comment"};
            return false;
        }
        const std::string_view comment(buf + lt + 4u, end - lt - 7u);
        if (opts.strict_xml && (comment.ends_with('-') || comment.find("--") != std::string_view::npos)) {
            err = Error{ErrorCode::InvalidSyntax, lt, "XML comments cannot contain '--'"};
            return false;
        }
        out = LexedMarkup{opts.preserve_comments ? EventKind::Comment : EventKind::Eof,
                          0, 0, lt + 4u, comment.size(), end, false, false};
        return true;
    }
    if (lt + 9u <= len && std::memcmp(buf + lt + 2u, "[CDATA[", 7) == 0) {
        const size_t end = find_end3(buf, len, lt + 9u, ']', ']', '>');
        if (end == std::string_view::npos) [[unlikely]] {
            err = Error{ErrorCode::UnclosedCData, lt, "unterminated CDATA section"};
            return false;
        }
        out = LexedMarkup{EventKind::CData, 0, 0, lt + 9u, (end - 3u) - (lt + 9u), end, false, false};
        return true;
    }
    if (lt + 9u <= len && (std::memcmp(buf + lt + 2u, "DOCTYPE", 7) == 0 ||
                           (!opts.strict_xml && std::memcmp(buf + lt + 2u, "doctype", 7) == 0))) {
        const size_t end = skip_doctype(buf, len, lt + 9u);
        if (end == std::string_view::npos) [[unlikely]] {
            err = Error{ErrorCode::UnexpectedEof, lt, "unterminated DOCTYPE declaration"};
            return false;
        }
        out = LexedMarkup{EventKind::Eof, 0, 0, 0, 0, end, false, false, true};
        return true;
    }
    err = Error{ErrorCode::InvalidSyntax, lt, "unsupported '<!' declaration"};
    return false;
}

[[nodiscard]] inline bool lex_pi_construct(
    const char* buf, size_t len, size_t lt, bool initial, const ParseOptions& opts,
    LexedMarkup& out, Error& err) noexcept {
    const size_t end = find_end2(buf, len, lt + 2u, '?', '>');
    if (end == std::string_view::npos) [[unlikely]] {
        err = Error{ErrorCode::UnexpectedEof, lt, "unterminated processing instruction"};
        return false;
    }
    const size_t ns = lt + 2u;
    size_t np = ns;
    while (np < end - 2u && !is_xml_name_stop(static_cast<uint8_t>(buf[np]))) ++np;
    const std::string_view name(buf + ns, np - ns);
    const bool reserved = name.size() == 3 && (name[0] | 32) == 'x'
                       && (name[1] | 32) == 'm' && (name[2] | 32) == 'l';
    if (opts.strict_xml && (!valid_xml_name(name) || (np < end - 2u && !xml_space(buf[np])) ||
                            (reserved && (!initial || name != "xml")))) {
        err = Error{ErrorCode::InvalidSyntax, lt, "invalid XML processing instruction"};
        return false;
    }
    if (!opts.preserve_comments || reserved) {
        out = LexedMarkup{EventKind::Eof, 0, 0, 0, 0, end, false, false};
        return true;
    }
    size_t vs = np;
    while (vs < end - 2u && static_cast<uint8_t>(buf[vs]) <= 0x20u) ++vs;
    out = LexedMarkup{EventKind::PI, ns, np - ns, vs, (end - 2u) - vs, end, false, false};
    return true;
}

// A non-ASCII byte ends the table scan and triggers Unicode name validation.
[[nodiscard]] VELORI_AINLINE const char* read_xml_name(const char* first, const char* end) noexcept {
    const auto start = static_cast<uint8_t>(*first);
    if (!is_valid_xml_name_start(start)) return first;
    const char* cur = first + (start < 0x80);
    while (cur < end && kXmlAsciiNameChar[static_cast<uint8_t>(*cur)]) ++cur;
    if (cur < end && static_cast<uint8_t>(*cur) >= 0x80) {
        do { ++cur; } while (cur < end && !is_xml_name_stop(static_cast<uint8_t>(*cur)));
        return valid_xml_name(std::string_view(first, cur - first)) ? cur : first;
    }
    return cur;
}

HWY_BEFORE_NAMESPACE();

// Once the attributes are delimited, a single mask detects literal '<'
// and the characters that require arena materialization.
[[nodiscard]] HWY_ATTR VELORI_AINLINE bool xml_attribute_flags(const char* first, const char* end, bool& normalize) {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t lanes = hn::Lanes(d);
    alignas(16) static constexpr auto special_bytes = xml_special_bytes(true, true);
    normalize = false;
#if HWY_TARGET != HWY_SCALAR
    const auto table = hn::LoadDup128(d, special_bytes.data());
#endif
    auto inspect = [&](const auto bytes) HWY_ATTR {
#if HWY_TARGET == HWY_SCALAR
        const auto byte = hn::GetLane(bytes);
        if (special_bytes[byte & 15] != byte) return true;
        if (byte == '<') return false;
#else
        const auto hits = xml_special_mask(d, bytes, table);
        if (hn::AllFalse(d, hits)) return true;
        if (!hn::AllFalse(d, hn::Eq(bytes, hn::Set(d, uint8_t('<'))))) return false;
#endif
        normalize = true;
        return true;
    };
    if (end == first) return true;
    if (static_cast<size_t>(end - first) < lanes)
        return inspect(hn::LoadN(d, reinterpret_cast<const uint8_t*>(first), end - first));
    const char* const last = end - lanes;
    while (first < last) {
        if (!inspect(hn::LoadU(d, reinterpret_cast<const uint8_t*>(first)))) return false;
        first += lanes;
    }
    // Both flags are idempotent, so the final full block can overlap.
    return inspect(hn::LoadU(d, reinterpret_cast<const uint8_t*>(last)));
}

HWY_AFTER_NAMESPACE();

// cur points to the whitespace after the element name.
[[nodiscard]] HWY_ATTR inline bool lex_strict_attributes(
    const char* buf, const char* end, const char*& cur, bool& has_attrs, Error& err) {
    struct Name { const char* data; size_t length; uint64_t fingerprint; };
    velori::detail::SmallStack<Name, 24> names;
    uint64_t seen = 0;
    do {
        do { ++cur; } while (cur < end && xml_space(*cur));
        if (cur == end || *cur == '>' || *cur == '/') break;

        const char* const key = cur;
        cur = read_xml_name(key, end);
        if (cur == key) break;
        const size_t size = cur - key;
        auto fingerprint = velori::detail::pack_first8_fast(key, size, end);
        if (size > 8) fingerprint ^= velori::detail::load_u64_le(cur - 8);
        // An unseen bucket rules out a duplicate. Long names still require byte equality.
        const auto bit = uint64_t{1} << ((static_cast<uint8_t>(cur[-1]) + size) & 63u);
        const size_t candidates = (seen & bit) != 0 ? names.size() : 0;
        for (size_t i = 0; i < candidates; ++i) {
            const auto& previous = names[i];
            if (previous.fingerprint == fingerprint && previous.length == size &&
                (size <= 8 || std::memcmp(previous.data, key, size) == 0)) {
                err = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(key - buf), "duplicate XML attribute"};
                return false;
            }
        }
        seen |= bit;
        names.push_unchecked_within_cap({key, size, fingerprint});
        while (cur < end && xml_space(*cur)) ++cur;
        if (cur == end || *cur != '=') {
            err = Error{cur == end ? ErrorCode::UnclosedTag : ErrorCode::InvalidSyntax,
                        static_cast<size_t>(cur - buf), "expected XML attribute assignment"};
            return false;
        }
        ++cur;
        while (cur < end && xml_space(*cur)) ++cur;
        if (cur == end || (*cur != '"' && *cur != '\'')) {
            err = Error{cur == end ? ErrorCode::UnclosedTag : ErrorCode::InvalidSyntax,
                        static_cast<size_t>(cur - buf), "expected quoted XML attribute"};
            return false;
        }
        const char quote = *cur++;
        const auto* close = simd::detail::find_nearby_char(cur, end, quote);
        if (!close) { cur = end; break; }
        cur = close + 1;
    } while (cur < end && xml_space(*cur));
    has_attrs = seen != 0;
    return true;
}

[[nodiscard]] HWY_ATTR inline bool lex_strict_start_tag(const char* buf, size_t len, size_t lt,
                                               LexedMarkup& tok, Error& err) {
    const char* const end = buf + len;
    const char* const name = buf + lt + 1;
    const char* const attrs = read_xml_name(name, end);
    const char* cur = attrs;
    if (attrs == name) {
        err = Error{ErrorCode::InvalidSyntax, lt, "invalid XML element name"};
        return false;
    }

    bool has_attrs = false;
    if (cur < end && xml_space(*cur) && !lex_strict_attributes(buf, end, cur, has_attrs, err))
        return false;
    const bool self_close = end - cur >= 2 && cur[0] == '/' && cur[1] == '>';
    if (cur == end || (!self_close && *cur != '>')) {
        err = Error{cur == end ? ErrorCode::UnclosedTag : ErrorCode::InvalidSyntax,
                    static_cast<size_t>(cur - buf), "malformed XML start tag"};
        return false;
    }
    bool normalize = false;
    if (has_attrs && !xml_attribute_flags(attrs, cur, normalize)) {
        err = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(attrs - buf), "literal '<' in XML attribute"};
        return false;
    }
    tok = {self_close ? EventKind::EmptyElement : EventKind::StartElement,
           lt + 1, static_cast<size_t>(attrs - name), static_cast<size_t>(attrs - buf),
           static_cast<size_t>(cur - attrs), static_cast<size_t>(cur - buf) + 1 + self_close,
           has_attrs, normalize};
    return true;
}

[[nodiscard]] VELORI_AINLINE bool lex_start_or_close_tag(
    const char* buf, size_t len, size_t lt, bool strict_xml, LexedMarkup& out, Error& err) {
    const char c1 = buf[lt + 1u];
    if (c1 == '/') {
        const size_t ns = lt + 2u;
        size_t p = ns;
        if (strict_xml && ns < len) {
            p = static_cast<size_t>(read_xml_name(buf + ns, buf + len) - buf);
        } else {
            while (p < len && !is_xml_name_stop(static_cast<uint8_t>(buf[p]))) ++p;
        }
        const size_t nlen = p - ns;
        while (p < len && static_cast<uint8_t>(buf[p]) <= 0x20u) ++p;
        if (p >= len || buf[p] != '>' || nlen == 0) [[unlikely]] {
            err = Error{ErrorCode::InvalidSyntax, lt, "malformed XML closing tag"};
            return false;
        }
        out = LexedMarkup{EventKind::EndElement, ns, nlen, 0, 0, p + 1u, false, false};
        return true;
    }
    if (strict_xml) return lex_strict_start_tag(buf, len, lt, out, err);
    const size_t name_off = lt + 1u;
    size_t np = name_off;
    while (np < len && !is_xml_name_stop(static_cast<uint8_t>(buf[np]))) ++np;

    if (np == name_off) {
        err = Error{ErrorCode::InvalidSyntax, lt, "missing XML element name"};
        return false;
    }

    bool has_amp_cr = false;
    size_t gt = np;
    if (np < len && buf[np] == '>') [[likely]] {
        gt = np;
    } else if (np + 1u < len && buf[np] == '/' && buf[np + 1u] == '>') {
        gt = np + 1u;
    } else {
        gt = find_tag_gt(buf, len, np, has_amp_cr);
        if (gt == std::string_view::npos) [[unlikely]] {
            err = Error{ErrorCode::UnclosedTag, lt, "unclosed XML start tag"};
            return false;
        }
    }
    const bool self_close = (gt > np && buf[gt - 1u] == '/');
    const size_t attr_end = self_close ? (gt - 1u) : gt;
    size_t attr_start = np;
    while (attr_start < attr_end && static_cast<uint8_t>(buf[attr_start]) <= 0x20u) ++attr_start;
    const bool has_attrs = (attr_start < attr_end);
    out = LexedMarkup{self_close ? EventKind::EmptyElement : EventKind::StartElement,
                      name_off, np - name_off, np, attr_end - np, gt + 1u, has_attrs, has_amp_cr};
    return true;
}

[[nodiscard]] VELORI_AINLINE bool lex_xml_construct(
    const char* buf, size_t len, size_t lt, const ParseOptions& opts,
    LexedMarkup& out, Error& err, bool begins_document = true) {
    if (lt + 1u >= len) [[unlikely]] {
        err = Error{ErrorCode::UnexpectedEof, lt, "truncated '<' at end of XML"};
        return false;
    }
    const char c1 = buf[lt + 1u];
    if (c1 == '!') [[unlikely]] return lex_bang_construct(buf, len, lt, opts, out, err);
    if (c1 == '?') [[unlikely]] return lex_pi_construct(buf, len, lt, begins_document && lt == 0, opts, out, err);
    return lex_start_or_close_tag(buf, len, lt, opts.strict_xml, out, err);
}

[[nodiscard]] VELORI_AINLINE bool check_xml_character_data(
    std::string_view text, size_t offset, const ParseOptions& opts, Error& err) {
    if (!opts.strict_xml || text.find("]]>") == std::string_view::npos) return true;
    err = Error{ErrorCode::InvalidSyntax, offset, "']]>' is forbidden in XML character data"};
    return false;
}

[[nodiscard]] VELORI_AINLINE bool emit_text_span(
    TapeBuilder& tb, const char* base, uint32_t parent,
    size_t ts, size_t te, const ParseOptions& opts, Error& out_err) {
    if (ts >= te) return true;
    const auto text = std::string_view(base + ts, te - ts);
    if (!check_xml_character_data(text, ts, opts, out_err)) return false;
    if (!opts.preserve_whitespace) {
        size_t p = ts;
        while (p < te && static_cast<uint8_t>(base[p]) <= 0x20u) ++p;
        if (p == te) return true;
    }
    const size_t tlen = te - ts;
    if (simd::find_amp_or_cr(base + ts, tlen) >= tlen) [[likely]] {
        tb.emit_leaf(NodeKind::Text, parent, 0, 0, false,
                     static_cast<uint32_t>(ts), static_cast<uint32_t>(tlen), false);
        return true;
    }
    uint32_t aoff = 0;
    char* dst = tb.arena().alloc_raw(tlen + 4u, aoff);
    size_t out_len = 0;
    if (!unescape_xml_span(base + ts, tlen, dst, out_len, opts.strict_xml)) [[unlikely]] {
        out_err = Error{ErrorCode::InvalidEscape, ts, "invalid XML entity or character reference"};
        return false;
    }
    tb.arena().commit_used(aoff, out_len);
    tb.emit_leaf(NodeKind::Text, parent, 0, 0, false, aoff, static_cast<uint32_t>(out_len), true);
    return true;
}

[[nodiscard]] VELORI_AINLINE bool apply_markup_to_dom(
    TapeBuilder& tb, uint32_t& parent, uint32_t& depth,
    const char* buf, size_t lt, const LexedMarkup& tok,
    bool& saw_root_elem, const ParseOptions& opts, Error& out_err) {
    if (tok.kind == EventKind::Eof) return true;

    if (tok.kind == EventKind::StartElement || tok.kind == EventKind::EmptyElement) [[likely]] {
        if (opts.strict_xml && parent == 0 && saw_root_elem) [[unlikely]] {
            out_err = Error{ErrorCode::InvalidSyntax, lt, "multiple root elements in XML document"};
            return false;
        }
        uint32_t arena_attrs_off = 0;
        if (tok.has_attrs && tok.has_amp_cr) [[unlikely]] {
            if (!pack_escaped_attrs_to_arena(tb.arena(), buf + tok.span_off, tok.span_len,
                                             opts.strict_xml, arena_attrs_off)) {
                out_err = Error{ErrorCode::InvalidSyntax, tok.span_off, "malformed or invalidly escaped XML attribute"};
                return false;
            }
        }
        saw_root_elem = true;
        const uint32_t elem_idx = tb.open_container(
            NodeKind::Element, parent,
            static_cast<uint32_t>(tok.name_off), static_cast<uint32_t>(tok.name_len), false,
            tok.has_attrs, tok.has_attrs ? static_cast<uint32_t>(tok.span_len) : 0u,
            tok.has_attrs && tok.has_amp_cr, arena_attrs_off);
        if (depth >= opts.max_depth) {
            out_err = Error{ErrorCode::DepthLimitExceeded, lt, "XML element nesting exceeds max_depth"};
            return false;
        }
        if (tok.kind == EventKind::EmptyElement) return true;
        parent = elem_idx;
        ++depth;
        return true;
    }

    if (tok.kind == EventKind::EndElement) [[likely]] {
        if (parent == 0) [[unlikely]] {
            out_err = Error{ErrorCode::MismatchedTag, lt, "closing tag without matching open element"};
            return false;
        }
        const std::string_view closing_name(buf + tok.name_off, tok.name_len);
        if (!velori::detail::fast_eq(tb.key(parent), closing_name)) [[unlikely]] {
            out_err = Error{ErrorCode::MismatchedTag, lt, "closing tag name does not match open element"};
            return false;
        }
        tb.close_container(parent);
        parent = tb.nodes()[parent].parent;
        --depth;
        return true;
    }

    if (tok.kind == EventKind::CData && parent == 0 && opts.strict_xml) {
        out_err = Error{ErrorCode::InvalidSyntax, lt, "CDATA outside root element"};
        return false;
    }
    if (tok.kind == EventKind::CData || tok.kind == EventKind::Comment || tok.kind == EventKind::PI) {
        const NodeKind kind = tok.kind == EventKind::CData ? NodeKind::CData
                            : tok.kind == EventKind::Comment ? NodeKind::Comment : NodeKind::PI;
        auto value = static_cast<uint32_t>(tok.span_off);
        auto size = static_cast<uint32_t>(tok.span_len);
        const std::string_view raw(buf + tok.span_off, tok.span_len);
        const bool normalize = raw.find('\r') != std::string_view::npos;
        if (normalize) {
            char* out = tb.arena().alloc_raw(raw.size(), value);
            size = 0;
            for (size_t i = 0; i < raw.size(); ++i) {
                const char c = raw[i];
                out[size++] = c == '\r' ? '\n' : c;
                if (c == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
            }
            tb.arena().commit_used(value, size);
        }
        tb.emit_leaf(kind, parent, static_cast<uint32_t>(tok.name_off),
                     static_cast<uint32_t>(tok.name_len), false, value, size, normalize);
    }
    return true;
}

HWY_BEFORE_NAMESPACE();

// Turn off the UTF-8 start search only after validation succeeds.
template <bool ScanForUtf8Start = true>
[[nodiscard]] HWY_ATTR inline size_t first_xml_special(std::string_view text) noexcept {
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t lanes = hn::Lanes(d);
    const auto* bytes = reinterpret_cast<const uint8_t*>(text.data());
    constexpr size_t lookahead = ScanForUtf8Start ? 0 : 2;
    for (; text.size() - i >= lanes + lookahead; i += lanes) {
        const auto v = hn::LoadU(d, bytes + i);
        auto control = hn::Lt(v, hn::Set(d, 32u));
        const auto ws = hn::Or(hn::Eq(v, hn::Set(d, 9u)),
                        hn::Or(hn::Eq(v, hn::Set(d, 10u)), hn::Eq(v, hn::Set(d, 13u))));
        auto m = hn::AndNot(ws, control);
        if constexpr (ScanForUtf8Start) {
            m = hn::Or(m, hn::Ge(v, hn::Set(d, 128u)));
        } else {
            const auto ef = hn::Eq(v, hn::Set(d, 0xefu));
            if (!hn::AllFalse(d, ef)) {
                const auto second = hn::LoadU(d, bytes + i + 1);
                const auto third = hn::LoadU(d, bytes + i + 2);
                const auto bf = hn::Eq(second, hn::Set(d, 0xbfu));
                const auto be_or_bf = hn::Eq(hn::And(third, hn::Set(d, 0xfeu)), hn::Set(d, 0xbeu));
                m = hn::Or(m, hn::And(ef, hn::And(bf, be_or_bf)));
            }
        }
        if (!hn::AllFalse(d, m)) return i + std::countr_zero(simd::mask_bits_u64(d, m));
    }
#else
    if constexpr (ScanForUtf8Start) {
        i = utf8::detail::ascii_block_prefix<0x20u>(
            reinterpret_cast<const uint8_t*>(text.data()), text.size());
    } else {
        constexpr uint64_t bytes = 0x0101010101010101ULL;
        constexpr uint64_t high = 0x8080808080808080ULL;
        // A borrow can set an extra match bit. Only the scalar tail decides validity.
        auto equal = [=](uint64_t word, uint8_t byte) {
            const auto different = word ^ (bytes * byte);
            return (different - bytes) & ~different & high;
        };
        const char* input = text.data();
        for (; text.size() - i >= 10; i += 8) {
            const auto first = velori::detail::load_u64_le(input + i);
            if (((first - 0x2020202020202020ULL) & ~first & high) != 0) break;
            const auto ef = equal(first, 0xef);
            if (ef == 0) continue;
            const auto second = velori::detail::load_u64_le(input + i + 1);
            const auto third = velori::detail::load_u64_le(input + i + 2) & 0xfefefefefefefefeULL;
            if ((ef & equal(second, 0xbf) & equal(third, 0xbe)) != 0) break;
        }
    }
#endif
    if constexpr (!ScanForUtf8Start) {
        // The preceding block checked any code point that crosses into this tail.
        while (i < text.size() && (static_cast<uint8_t>(text[i]) & 0xc0u) == 0x80u) ++i;
    }
    while (i < text.size()) {
        const size_t offset = i;
        if constexpr (ScanForUtf8Start) {
            const auto c = static_cast<uint8_t>(text[i++]);
            if (c >= 128 || (c < 32 && !xml_space(static_cast<char>(c)))) return offset;
        } else if (!escape::detail::is_valid_xml_char_ref(xml_codepoint(text, i))) {
            return offset;
        }
    }
    return i;
}

[[nodiscard]] HWY_ATTR inline Result<void> check_xml_characters(
    std::string_view input, const ParseOptions& opts) {
    if (!opts.validate_utf8 && !opts.strict_xml) return {};
    size_t i = first_xml_special(input);
    if (i == input.size()) return {};
    size_t bad = 0;
    if (!utf8::validate(input.substr(i), &bad))
        return Error{ErrorCode::InvalidUtf8, i + bad, "invalid UTF-8 in XML"};
    if (opts.strict_xml) {
        // Valid UTF-8 leaves only the XML control bytes and U+FFFE/U+FFFF to reject.
        i += first_xml_special<false>(input.substr(i));
        if (i != input.size())
            return Error{ErrorCode::InvalidSyntax, i, "forbidden XML 1.0 character"};
    }
    return {};
}

[[nodiscard]] HWY_ATTR inline Result<void> parse_xml_dom_hwy(
    Document& doc, std::string_view raw_input, const ParseOptions& opts) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;

    std::string_view sv = raw_input;
    const size_t bom_off = velori::detail::strip_utf8_bom(sv);
#ifdef VELORI_WITH_EXPAT
    if (opts.strict_xml && ((sv.starts_with("<?xml") && sv.size() > 5 &&
                            (xml_space(sv[5]) || sv[5] == '?')) ||
                           sv.starts_with("\xFF\xFE") || sv.starts_with("\xFE\xFF") ||
                           sv.starts_with(std::string_view("<\0", 2)) ||
                           sv.starts_with(std::string_view("\0<", 2)))) {
        return parse_xml_dtd(doc, raw_input, opts);
    }
#endif
    if (auto result = check_xml_characters(sv, opts); !result) [[unlikely]] {
        auto err = result.error();
        err.offset += bom_off;
        return err;
    }

    const char* const buf = sv.data();
    const size_t len = sv.size();
    TapeBuilder tb(doc, Format::Xml, buf, len, (len / 16u) + 32u);
    uint32_t parent = 0;
    uint32_t depth = 0;

    size_t pos = 0;
    bool saw_root = false;
    Error err{};

    auto flush_text = [&](size_t text_start, size_t end) -> bool {
        if (parent != 0)
            return emit_text_span(tb, buf, parent, text_start, end, opts, err);
        if (opts.strict_xml) {
            while (text_start < end && xml_space(buf[text_start])) ++text_start;
            if (text_start < end) {
                err = Error{ErrorCode::InvalidSyntax, text_start, "text outside the XML root"};
                return false;
            }
        }
        return true;
    };

    while (pos < len) {
        size_t lt = pos;
        if (buf[lt] != '<') {
            ++lt;
            if (lt < len && buf[lt] != '<') lt += simd::find_char(buf + lt, len - lt, '<');
            if (!flush_text(pos, lt)) { err.offset += bom_off; return err; }
            if (lt == len) break;
        }
        if (lt + 1 < len && buf[lt + 1] == '!' && opts.strict_xml && sv.substr(lt).starts_with("<!DOCTYPE")) {
#ifdef VELORI_WITH_EXPAT
            return parse_xml_dtd(doc, raw_input, opts);
#else
            return Error{ErrorCode::InvalidSyntax, bom_off + lt, "DTD support requires Expat"};
#endif
        }
        LexedMarkup tok;
        if (!lex_xml_construct(buf, len, lt, opts, tok, err) ||
            !apply_markup_to_dom(tb, parent, depth, buf, lt, tok, saw_root, opts, err)) {
            err.offset += bom_off;
            return err;
        }
        pos = tok.next_pos;
    }

    if (parent != 0) [[unlikely]] {
        return Error{ErrorCode::UnclosedTag, bom_off + len, "unclosed XML element at EOF"};
    }
    if (opts.strict_xml && !saw_root) [[unlikely]] {
        return Error{ErrorCode::InvalidSyntax, bom_off, "empty XML document (no root element)"};
    }
    tb.finish();
    return Result<void>{};
}

HWY_AFTER_NAMESPACE();

} // namespace detail

// ============================================================================
// Layer 1: Zero-Copy Streaming `PullParser`
// ============================================================================

class PullParser {
public:
    explicit PullParser(std::string_view input, bool skip_ws_text = true) noexcept
        : PullParser(input, ParseOptions{.validate_utf8 = false, .preserve_comments = true,
                                         .preserve_whitespace = !skip_ws_text, .strict_xml = false,
                                         .check_tag_balance = true, .max_depth = 1024}) {}

    explicit PullParser(std::string_view input, ParseOptions opts) noexcept
        : PullParser(input, opts, InputPart::Document) {}

    template <typename S>
        requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
    explicit PullParser(S&&, bool = true) = delete;

    template <typename S>
        requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
    explicit PullParser(S&&, ParseOptions) = delete;

    [[nodiscard]] PullEvent next() {
        if (has_err_) return PullEvent{EventKind::Error};
        scratch_.clear();

        while (pos_ < len_) {
            event_offset_ = pos_;
            if (buf_[pos_] != '<') {
                PullEvent tev{};
                if (try_next_text(tev)) return tev;
                continue;
            }
            const size_t lt = pos_;
            detail::LexedMarkup tok{};
            Error lex_err{};
            if (!detail::lex_xml_construct(buf_, len_, lt, opts_, tok, lex_err, begins_document_)) {
                return fail_ev(lex_err.code, lex_err.offset, lex_err.message());
            }
            pos_ = tok.next_pos;
            if (tok.kind == EventKind::Eof) continue;
            return materialize_markup_event(lt, tok);
        }

        if (opts_.check_tag_balance && !stack_.empty()) {
            return fail_ev(ErrorCode::UnclosedTag, len_, "unclosed XML tag at EOF");
        }
        return PullEvent{EventKind::Eof};
    }

    [[nodiscard]] size_t position() const noexcept { return bom_off_ + pos_; }
    [[nodiscard]] bool has_error() const noexcept { return has_err_; }
    [[nodiscard]] const Error& error() const noexcept { return err_; }

private:
    enum class InputPart { Document, FirstFragment, LaterFragment };
    friend class StreamReader;

    PullParser(std::string_view input, ParseOptions opts, InputPart part) noexcept
        : opts_(opts), begins_document_(part != InputPart::LaterFragment) {
        if (part == InputPart::Document) bom_off_ = velori::detail::strip_utf8_bom(input);
        buf_ = input.data();
        len_ = input.size();
        if (auto result = detail::check_xml_characters(input, opts_); !result) {
            const auto& err = result.error();
            (void)fail_ev(err.code, err.offset, err.message());
        }
    }

    bool try_next_text(PullEvent& out) noexcept {
        const size_t ts = pos_;
        pos_ += simd::find_char(buf_ + pos_, len_ - pos_, '<');
        const auto text = std::string_view(buf_ + ts, pos_ - ts);
        Error err{};
        if (!detail::check_xml_character_data(text, ts, opts_, err)) {
            out = fail_ev(err.code, err.offset, err.message());
            return true;
        }
        size_t p = ts;
        if (!opts_.preserve_whitespace) {
            while (p < pos_ && static_cast<uint8_t>(buf_[p]) <= 0x20u) ++p;
        }
        if (p == pos_) return false;
        if (opts_.check_tag_balance && stack_.empty()) {
            out = fail_ev(ErrorCode::InvalidSyntax, ts, "text outside root element");
            return true;
        }
        out = PullEvent{EventKind::Text, {}, text,
                        AttributeRange{}, &scratch_, false, true, false, {}};
        return true;
    }

    PullEvent materialize_markup_event(size_t lt, const detail::LexedMarkup& tok) {
        const std::string_view nm(buf_ + tok.name_off, tok.name_len);
        if (tok.kind == EventKind::EndElement) {
            if (opts_.check_tag_balance) {
                if (stack_.empty()) return fail_ev(ErrorCode::MismatchedClosingTag, lt, "unexpected closing tag");
                if (!velori::detail::fast_eq(stack_.pop(), nm)) {
                    return fail_ev(ErrorCode::MismatchedClosingTag, lt, "mismatched closing tag");
                }
            }
            return PullEvent{EventKind::EndElement, nm, {}, AttributeRange{}, &scratch_, false, false, false, {}};
        }

        if (tok.kind == EventKind::StartElement || tok.kind == EventKind::EmptyElement) {
            AttributeRange ar{};
            if (tok.has_attrs) {
                if (tok.has_amp_cr) {
                    uint32_t boff = 0;
                    if (!detail::pack_escaped_attrs_to_arena(scratch_, buf_ + tok.span_off, tok.span_len,
                                                             opts_.strict_xml, boff)) {
                        return fail_ev(ErrorCode::InvalidSyntax, tok.span_off, "invalid attribute escape");
                    }
                    ar = AttributeRange(scratch_.base(), boff);
                } else {
                    ar = AttributeRange(std::string_view(buf_ + tok.span_off, tok.span_len));
                }
            }
            const bool self_close = (tok.kind == EventKind::EmptyElement);
            if (!self_close && opts_.check_tag_balance &&
                !stack_.push_checked(nm, opts_.max_depth)) {
                return fail_ev(ErrorCode::DepthLimitExceeded, lt, "max_depth exceeded");
            }
            return PullEvent{tok.kind, nm, {}, ar, &scratch_, self_close, false, false, {}};
        }

        return PullEvent{tok.kind, nm, std::string_view(buf_ + tok.span_off, tok.span_len),
                         AttributeRange{}, &scratch_, false, false, false, {}};
    }

    PullEvent fail_ev(ErrorCode c, size_t off, std::string_view msg) noexcept {
        err_ = Error{c, bom_off_ + off, msg};
        has_err_ = true;
        pos_ = len_;
        return PullEvent{EventKind::Error};
    }

    const char* buf_ = nullptr;
    size_t len_ = 0;
    size_t bom_off_ = 0;
    size_t pos_ = 0;
    size_t event_offset_ = 0;
    ParseOptions opts_{};
    bool begins_document_ = true;
    StringArena scratch_;
    velori::detail::SmallStack<std::string_view, 64> stack_;
    Error err_{ErrorCode::Ok, 0, {}};
    bool has_err_ = false;
};

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, ParseOptions opts = {}) {
        return detail::parse_xml_dom_hwy(doc, input, opts);
    }
};

[[nodiscard]] inline Result<Document> parse(std::string_view input, ParseOptions opts = {}) {
    Document doc;
    auto r = detail::parse_xml_dom_hwy(doc, input, opts);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, ParseOptions opts = {}) {
    return velori::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return detail::parse_xml_dom_hwy(d, sv, opts);
    });
}

[[nodiscard]] inline Result<Document> parse_inplace(char* buf, size_t len, ParseOptions opts = {}) {
    return parse(std::string_view(buf, len), opts);
}

} // namespace velori::xml
