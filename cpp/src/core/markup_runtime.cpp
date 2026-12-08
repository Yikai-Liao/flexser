// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"

#include <flexser/core/markup_engine.hpp>
#include <flexser/core/escape.hpp>
#include <flexser/core/utf8_dfa.hpp>
#include <stria/stria.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace flexser::core::markup {
namespace detail {
[[nodiscard]] FLEXSER_AINLINE bool decode_xml_numeric_ref(
    const char* src, size_t len, size_t& i, char*& out, bool strict) noexcept {
    return escape::decode_numeric_char_ref<is_valid_xml_char_ref>(src, len, i, out, strict);
}

bool validate_xml_decl(std::string_view decl_inner, bool& out_standalone_yes) noexcept {
    out_standalone_yes = false;
    size_t p = 0;
    const size_t n = decl_inner.size();
    auto skip_s = [&]() noexcept -> size_t {
        const size_t s = p;
        while (p < n && xml_space(decl_inner[p])) ++p;
        return p - s;
    };
    auto read_eq_q = [&](std::string_view& val_out) noexcept -> bool {
        while (p < n && xml_space(decl_inner[p])) ++p;
        if (p >= n || decl_inner[p] != '=') return false;
        ++p;
        while (p < n && xml_space(decl_inner[p])) ++p;
        if (p >= n || (decl_inner[p] != '"' && decl_inner[p] != '\'')) return false;
        const char q = decl_inner[p++];
        const size_t close = decl_inner.find(q, p);
        if (close == std::string_view::npos) return false;
        val_out = decl_inner.substr(p, close - p);
        p = close + 1u;
        return true;
    };

    if (skip_s() == 0 || !decl_inner.substr(p).starts_with("version")) return false;
    p += 7u;
    std::string_view ver;
    if (!read_eq_q(ver) || ver.size() < 3u || ver[0] != '1' || ver[1] != '.') return false;
    for (size_t i = 2u; i < ver.size(); ++i) if (ver[i] < '0' || ver[i] > '9') return false;

    size_t ws = skip_s();
    if (p == n) return true;
    if (ws == 0) return false;

    if (decl_inner.substr(p).starts_with("encoding")) {
        p += 8u;
        std::string_view enc;
        if (!read_eq_q(enc) || !valid_enc_name(enc)) return false;
        ws = skip_s();
        if (p == n) return true;
        if (ws == 0) return false;
    }
    if (decl_inner.substr(p).starts_with("standalone")) {
        p += 10u;
        std::string_view sd;
        if (!read_eq_q(sd) || (sd != "yes" && sd != "no")) return false;
        out_standalone_yes = (sd == "yes");
        (void)skip_s();
    }
    return p == n;
}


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

HWY_BEFORE_NAMESPACE();

[[nodiscard]] HWY_ATTR inline size_t find_tag_gt(
    const char* buf, size_t len, size_t pos, bool& out_has_amp_or_cr) noexcept {
    out_has_amp_or_cr = false;
    char q = 0;
    for (; pos < len; ++pos) {
        const char c = buf[pos];
        if (q == 0) {
            if (c == '>') return pos;
            if (c == '"' || c == '\'') q = c;
        } else if (c == q) {
            q = 0;
        }
        if (c == '&' || c == '\r' || c == '\n' || c == '\t') out_has_amp_or_cr = true;
    }
    return std::string_view::npos;
}

[[nodiscard]] HWY_ATTR inline bool unescape_xml_span(
    const char* src, size_t len, char* dst, size_t& out_len,
    bool strict, bool attribute = false) noexcept {
    if (!attribute) {
        const size_t pfx = simd::scan_escaped_prefix<true, 0x00u, '&', '\r'>(src, len, dst);
        if (pfx == len) { out_len = len; return true; }
        size_t tail_len = 0;
        if (!unescape_xml_into(src + pfx, len - pfx, dst + pfx, tail_len, strict, false)) return false;
        out_len = pfx + tail_len;
        return true;
    }
    return unescape_xml_into(src, len, dst, out_len, strict, true);
}

// ============================================================================
// Breakthrough Algebraic 64B Bitmask Start/Empty-Tag Lexer (`try_lex_fast_start_tag`)
// ============================================================================

[[nodiscard]] HWY_ATTR FLEXSER_AINLINE bool try_lex_fast_start_tag(
    const char* buf, size_t len, size_t lt, LexedMarkup& tok) noexcept {
#if HWY_TARGET == HWY_SCALAR
    (void)buf; (void)len; (void)lt; (void)tok;
    return false;
#else
    if (lt + 2u >= len) return false;
    const auto b1 = static_cast<uint8_t>(buf[lt + 1u]);
    if (b1 < 58u || b1 >= 128u || !kXmlAsciiNameChar[b1]) return false;

    const char* const s = buf + lt + 1u;
    const char* const end = buf + len;
    const char* ne = s + 1;
    while (ne < end && kXmlAsciiNameChar[static_cast<uint8_t>(*ne)]) ++ne;
    if (ne >= end) return false;

    if (*ne == '>') [[likely]] {
        tok = LexedMarkup{EventKind::StartElement, lt + 1u, static_cast<size_t>(ne - s),
                          static_cast<size_t>(ne - buf), 0u, static_cast<size_t>(ne - buf) + 1u,
                          false, false, false, false};
        return true;
    }
    if (*ne == '/' && ne + 1 < end && ne[1] == '>') {
        tok = LexedMarkup{EventKind::EmptyElement, lt + 1u, static_cast<size_t>(ne - s),
                          static_cast<size_t>(ne - buf), 0u, static_cast<size_t>(ne - buf) + 2u,
                          false, false, false, false};
        return true;
    }
    if (*ne != ' ') return false;

    namespace hn = hwy::HWY_NAMESPACE;
    const hn::FixedTag<uint8_t, 16> d16;
    const hn::RebindToSigned<decltype(d16)> di8;

    alignas(16) static constexpr auto kNameLowBits = []() consteval {
        std::array<uint8_t, 16> tab{};
        for (unsigned lo = 0; lo < 16u; ++lo) {
            for (unsigned hi = 0; hi < 8u; ++hi) {
                if (kXmlAsciiNameChar[(hi << 4) | lo]) tab[lo] |= static_cast<uint8_t>(1u << hi);
            }
        }
        return tab;
    }();

    const auto nm_lo    = hn::LoadDup128(d16, kNameLowBits.data());
    const auto nm_hi    = hn::Dup128VecFromValues(d16, 1,2,4,8,16,32,64,128, 0,0,0,0,0,0,0,0);
    const auto v_0f     = hn::Set(d16, 0x0Fu);
    const auto v_zero   = hn::Zero(d16);
    const auto v_dq     = hn::Set(d16, uint8_t('"'));
    const auto v_gt     = hn::Set(d16, uint8_t('>'));
    const auto v_eq     = hn::Set(d16, uint8_t('='));
    const auto v_sp     = hn::Set(d16, uint8_t(' '));
    const auto v_amp    = hn::Set(d16, uint8_t('&'));
    const auto v_lt     = hn::Set(d16, uint8_t('<'));
    const auto v_58     = hn::Set(d16, uint8_t(58));
    const auto v_i8_32  = hn::Set(di8, int8_t{32});

    const char* const attr_base = ne;
    const size_t avail = static_cast<size_t>(end - attr_base);
    const size_t attr_off = static_cast<size_t>(attr_base - buf);

    uint64_t q_carry = 0;
    uint64_t prev_nm = 0, prev_eq = 0, prev_close_q = 0;
    uint64_t seen_bloom = 0;
    size_t pending_attr_start = SIZE_MAX;
    size_t total_nm_starts = 0, total_eqs = 0;
    auto check_bloom_pairs = [&](size_t chunk_off, uint64_t& starts, uint64_t& eqs) __attribute__((always_inline)) -> bool {
        if (pending_attr_start != SIZE_MAX && eqs != 0) {
            const size_t a_end = chunk_off + static_cast<size_t>(std::countr_zero(eqs));
            const uint64_t bit = uint64_t{1} << ((static_cast<uint8_t>(attr_base[pending_attr_start]) * 7u +
                                                  static_cast<uint8_t>(attr_base[a_end - 1u]) * 31u + (a_end - pending_attr_start)) & 63u);
            if ((seen_bloom & bit) != 0) return false;
            seen_bloom |= bit;
            pending_attr_start = SIZE_MAX;
            eqs &= eqs - 1ULL;
        }
        while (eqs != 0) {
            const size_t a_start = chunk_off + static_cast<size_t>(std::countr_zero(starts));
            const size_t a_end   = chunk_off + static_cast<size_t>(std::countr_zero(eqs));
            const uint64_t bit = uint64_t{1} << ((static_cast<uint8_t>(attr_base[a_start]) * 7u +
                                                  static_cast<uint8_t>(attr_base[a_end - 1u]) * 31u + (a_end - a_start)) & 63u);
            if ((seen_bloom & bit) != 0) return false;
            seen_bloom |= bit;
            starts &= starts - 1ULL;
            eqs &= eqs - 1ULL;
        }
        return true;
    };

    alignas(64) uint8_t tail_buf[64];
    for (size_t chunk_off = 0; chunk_off < avail;) {
        const size_t rem = avail - chunk_off;
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(attr_base + chunk_off);
        if (rem < 64u) {
            std::memset(tail_buf, ' ', 64u);
            std::memcpy(tail_buf, attr_base + chunk_off, rem);
            ptr = tail_buf;
        }

        const auto v0 = hn::LoadU(d16, ptr + 0);
        const auto v1 = hn::LoadU(d16, ptr + 16);
        const auto v2 = hn::LoadU(d16, ptr + 32);
        const auto v3 = hn::LoadU(d16, ptr + 48);
        auto hmask = [&](auto v) __attribute__((always_inline)) {
            const auto lt32_hi = hn::RebindMask(d16, hn::Lt(hn::BitCast(di8, v), v_i8_32));
            return hn::Or(lt32_hi, hn::Or(hn::Eq(v, v_amp), hn::Eq(v, v_lt)));
        };
        const auto h0 = hmask(v0), h1 = hmask(v1), h2 = hmask(v2), h3 = hmask(v3);
        const auto any_haz = hn::Or(hn::Or(h0, h1), hn::Or(h2, h3));
        const auto dq0 = hn::Eq(v0, v_dq), dq1 = hn::Eq(v1, v_dq);
        const auto dq2 = hn::Eq(v2, v_dq), dq3 = hn::Eq(v3, v_dq);

        uint64_t dq = 0;
        if (q_carry != 0) {
            if (rem >= 64u && hn::AllFalse(d16, hn::Or(hn::Or(dq0, dq1), hn::Or(dq2, dq3)))) {
                if (!hn::AllFalse(d16, any_haz)) return false;
                chunk_off += 64u;
                continue;
            }
            dq = simd::mask_bits_4x16(d16, dq0, dq1, dq2, dq3);
            if (dq != 0ULL) [[likely]] {
                const auto cq = static_cast<size_t>(std::countr_zero(dq));
                const size_t after_q = chunk_off + cq + 1u;
                if (after_q < avail) [[likely]] {
                    const char c_next = attr_base[after_q];
                    const bool imm_gt = (c_next == '>');
                    const bool imm_self = (!imm_gt && c_next == '/' && after_q + 1u < avail && attr_base[after_q + 1u] == '>');
                    if ((imm_gt || imm_self) && total_nm_starts == total_eqs) [[likely]] {
                        if (cq > 0u && !hn::AllFalse(d16, any_haz)) {
                            const uint64_t haz = simd::mask_bits_4x16(d16, h0, h1, h2, h3);
                            if ((haz & ((uint64_t{1} << cq) - 1ULL)) != 0ULL) return false;
                        }
                        tok = LexedMarkup{
                            imm_self ? EventKind::EmptyElement : EventKind::StartElement,
                            lt + 1u, static_cast<size_t>(ne - s),
                            attr_off, after_q, attr_off + after_q + 1u + static_cast<size_t>(imm_self),
                            true, false, false, false};
                        return true;
                    }
                }
            }
        } else {
            dq = simd::mask_bits_4x16(d16, dq0, dq1, dq2, dq3);
        }

        const uint64_t gt = simd::mask_bits_4x16(d16, hn::Eq(v0, v_gt), hn::Eq(v1, v_gt), hn::Eq(v2, v_gt), hn::Eq(v3, v_gt));
        uint64_t qc_probe = q_carry;
        const uint64_t in_dq_probe = simd::prefix_xor_64(dq, qc_probe);
        const uint64_t unq_probe = ~(in_dq_probe | dq);
        const uint64_t rem_mask = (rem >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << rem) - 1ULL);
        const uint64_t unq_gt = gt & unq_probe & rem_mask;
        const bool has_gt = (unq_gt != 0ULL);
        size_t gt_rel = 0, body_hit = 64u;
        bool self_close = false;
        if (!has_gt) {
            if (rem < 64u || !hn::AllFalse(d16, any_haz)) return false;
        } else {
            const auto hit = static_cast<size_t>(std::countr_zero(unq_gt));
            if (hit > 0u && !hn::AllFalse(d16, any_haz) &&
                (simd::mask_bits_4x16(d16, h0, h1, h2, h3) & ((uint64_t{1} << hit) - 1ULL)) != 0ULL) return false;
            gt_rel = chunk_off + hit;
            self_close = (gt_rel > 0u && attr_base[gt_rel - 1u] == '/');
            if (self_close && hit == 0u) return false;
            body_hit = self_close ? (hit - 1u) : hit;
            if (((body_hit == 0u) ? (q_carry & 1ULL) : ((in_dq_probe >> (body_hit - 1u)) & 1ULL)) != 0ULL) return false;
        }
        const uint64_t vmask = (body_hit == 64u) ? ~uint64_t{0} : ((body_hit == 0u) ? 0ULL : ((uint64_t{1} << body_hit) - 1ULL));

        const uint64_t eq = simd::mask_bits_4x16(d16, hn::Eq(v0, v_eq), hn::Eq(v1, v_eq), hn::Eq(v2, v_eq), hn::Eq(v3, v_eq));
        const uint64_t sp = simd::mask_bits_4x16(d16, hn::Eq(v0, v_sp), hn::Eq(v1, v_sp), hn::Eq(v2, v_sp), hn::Eq(v3, v_sp));
        auto nm_m = [&](auto v) __attribute__((always_inline)) {
            const auto nv = hn::And(hn::TableLookupBytes(nm_lo, hn::And(v, v_0f)),
                                    hn::TableLookupBytes(nm_hi, hn::ShiftRight<4>(v)));
            return hn::Ne(nv, v_zero);
        };
        const uint64_t nm = simd::mask_bits_4x16(d16, nm_m(v0), nm_m(v1), nm_m(v2), nm_m(v3));
        const uint64_t nm_nonstart = simd::mask_bits_4x16(d16, hn::Lt(v0, v_58), hn::Lt(v1, v_58), hn::Lt(v2, v_58), hn::Lt(v3, v_58));

        const uint64_t in_dq = in_dq_probe & vmask;
        const uint64_t open_q = dq & in_dq;
        const uint64_t close_q = (dq & ~in_dq) & vmask;
        const uint64_t unq = unq_probe & vmask;
        const uint64_t unq_nm = nm & unq;
        const uint64_t unq_eq = eq & unq;
        const uint64_t unq_sp = sp & unq;

        const uint64_t nm_sh = (unq_nm << 1) | prev_nm;
        const uint64_t eq_sh = ((unq_eq << 1) | prev_eq) & vmask;
        const uint64_t cq_sh = ((close_q << 1) | prev_close_q) & vmask;
        const uint64_t nm_starts = unq_nm & ~nm_sh;
        const uint64_t dangling_eq = !has_gt ? 0ULL : ((body_hit == 0u) ? prev_eq : ((unq_eq >> (body_hit - 1u)) & 1ULL));

        if (((unq & ~(unq_nm | unq_sp | unq_eq)) |
             (open_q ^ eq_sh) | (unq_eq & ~nm_sh) |
             (nm_starts & nm_nonstart) | (cq_sh & ~unq_sp) | dangling_eq) != 0) {
            return false;
        }

        uint64_t starts = nm_starts, eqs = unq_eq;
        total_nm_starts += static_cast<size_t>(std::popcount(starts));
        total_eqs += static_cast<size_t>(std::popcount(eqs));

        if (!has_gt) {
            q_carry = qc_probe;
            if (!check_bloom_pairs(chunk_off, starts, eqs)) return false;
            if (starts != 0) pending_attr_start = chunk_off + static_cast<size_t>(std::countr_zero(starts));
            prev_nm = unq_nm >> 63;
            prev_eq = unq_eq >> 63;
            prev_close_q = close_q >> 63;
            chunk_off += 64u;
            continue;
        }

        if (total_nm_starts != total_eqs || (total_eqs >= 2u && !check_bloom_pairs(chunk_off, starts, eqs))) return false;

        tok = LexedMarkup{
            self_close ? EventKind::EmptyElement : EventKind::StartElement,
            lt + 1u, static_cast<size_t>(ne - s),
            attr_off, chunk_off + body_hit, attr_off + gt_rel + 1u,
            total_eqs > 0u, false, false, false};
        return true;
    }
    return false;
#endif
}

[[nodiscard]] HWY_ATTR FLEXSER_AINLINE TextScanFlags scan_xml_text_fused(
    const char* buf, size_t start, size_t len, bool strict_xml) noexcept {
    TextScanFlags res{start, false, false, false, false};
    size_t p = start;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    if (len - p >= N) {
        const auto v_lt  = hn::Set(d, uint8_t('<'));
        const auto v_amp = hn::Set(d, uint8_t('&'));
        const auto v_cr  = hn::Set(d, uint8_t('\r'));
        const auto v_rb  = hn::Set(d, uint8_t(']'));
        const auto v_20  = hn::Set(d, 0x20u);
        const auto v_09  = hn::Set(d, uint8_t('\t'));
        const auto v_0a  = hn::Set(d, uint8_t('\n'));
        const auto v_80  = hn::Set(d, 0x80u);

        for (; len - p >= N; p += N) {
            const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + p));
            const auto m_lt = hn::Eq(v, v_lt);
            const auto m_ac = hn::Or(hn::Eq(v, v_amp), hn::Eq(v, v_cr));
            const auto m_rb = hn::Eq(v, v_rb);
            const auto m_hi = hn::Ge(v, v_80);
            const auto m_ws = hn::Or(hn::Eq(v, v_09), hn::Or(hn::Eq(v, v_0a), hn::Eq(v, v_cr)));
            const auto m_bad = hn::AndNot(m_ws, hn::Lt(v, v_20));

            if (!hn::AllFalse(d, m_lt)) {
                const auto hit = static_cast<size_t>(hn::FindKnownFirstTrue(d, m_lt));
                const uint64_t pmask = (hit == 0u) ? 0ULL : ((hit >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << hit) - 1u));
                if (strict_xml && !hn::AllFalse(d, m_bad) && (simd::mask_bits_u64(d, m_bad) & pmask) != 0) res.has_bad_ctrl = true;
                if (!hn::AllFalse(d, m_ac) && (simd::mask_bits_u64(d, m_ac) & pmask) != 0) res.has_amp_or_cr = true;
                if (strict_xml && !hn::AllFalse(d, m_rb) && (simd::mask_bits_u64(d, m_rb) & pmask) != 0) res.has_rbracket = true;
                if (!hn::AllFalse(d, m_hi) && (simd::mask_bits_u64(d, m_hi) & pmask) != 0) res.has_non_ascii = true;
                res.lt_pos = p + hit;
                return res;
            }
            if (strict_xml && !hn::AllFalse(d, m_bad)) res.has_bad_ctrl = true;
            if (!hn::AllFalse(d, m_ac)) res.has_amp_or_cr = true;
            if (strict_xml && !hn::AllFalse(d, m_rb)) res.has_rbracket = true;
            if (!hn::AllFalse(d, m_hi)) res.has_non_ascii = true;
        }
    }
#endif
    for (; p < len; ++p) {
        const auto b = static_cast<uint8_t>(buf[p]);
        if (b == uint8_t('<')) break;
        if (b == uint8_t('&') || b == uint8_t('\r')) res.has_amp_or_cr = true;
        else if (b == uint8_t(']')) res.has_rbracket = true;
        else if (b >= 0x80u) res.has_non_ascii = true;
        else if (strict_xml && !is_valid_ascii_xml_char(b)) res.has_bad_ctrl = true;
    }
    res.lt_pos = p;
    return res;
}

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
        const auto ws = hn::Or(hn::Eq(v, hn::Set(d, 9u)), hn::Or(hn::Eq(v, hn::Set(d, 10u)), hn::Eq(v, hn::Set(d, 13u))));
        auto m = hn::AndNot(ws, hn::Lt(v, hn::Set(d, 32u)));
        if constexpr (ScanForUtf8Start) {
            m = hn::Or(m, hn::Ge(v, hn::Set(d, 128u)));
        } else {
            const auto ef = hn::Eq(v, hn::Set(d, 0xefu));
            if (!hn::AllFalse(d, ef)) {
                const auto bf = hn::Eq(hn::LoadU(d, bytes + i + 1), hn::Set(d, 0xbfu));
                const auto be = hn::Eq(hn::And(hn::LoadU(d, bytes + i + 2), hn::Set(d, 0xfeu)), hn::Set(d, 0xbeu));
                m = hn::Or(m, hn::And(ef, hn::And(bf, be)));
            }
        }
        if (!hn::AllFalse(d, m)) return i + static_cast<size_t>(std::countr_zero(simd::mask_bits_u64(d, m)));
    }
#endif
    if constexpr (!ScanForUtf8Start) {
        while (i < text.size() && (static_cast<uint8_t>(text[i]) & 0xc0u) == 0x80u) ++i;
    }
    while (i < text.size()) {
        const size_t offset = i;
        if constexpr (ScanForUtf8Start) {
            const auto c = static_cast<uint8_t>(text[i++]);
            if (c >= 128 || (c < 32 && !xml_space(static_cast<char>(c)))) return offset;
        } else if (!is_valid_xml_char_ref(xml_codepoint(text, i))) {
            return offset;
        }
    }
    return i;
}

HWY_AFTER_NAMESPACE();

[[nodiscard]] inline Result<void> check_xml_characters(std::string_view input, const ParseOptions& opts) {
    if (!opts.validate_utf8 && !opts.strict_xml) return {};
    size_t i = first_xml_special(input);
    if (i == input.size()) return {};
    if (opts.validate_utf8) {
        size_t bad = 0;
        if (!utf8::validate(input.substr(i), &bad))
            return Error{ErrorCode::InvalidUtf8, i + bad, "invalid UTF-8 in XML"};
    }
    if (opts.strict_xml) {
        i += first_xml_special<false>(input.substr(i));
        if (i != input.size())
            return Error{ErrorCode::InvalidSyntax, i, "forbidden XML 1.0 character"};
    }
    return {};
}

[[nodiscard]] FLEXSER_AINLINE bool validate_non_ascii_span(
    std::string_view span, size_t span_off, const ParseOptions& opts, Error& out_err) noexcept {
    if (!opts.validate_utf8 && !opts.strict_xml) return true;
    size_t bad = 0;
    if (!utf8::validate(span, &bad)) {
        out_err = Error{ErrorCode::InvalidUtf8, span_off + bad, "invalid UTF-8 in XML"};
        return false;
    }
    if (opts.strict_xml) {
        const size_t bad_cp = first_xml_special<false>(span);
        if (bad_cp != span.size()) {
            out_err = Error{ErrorCode::InvalidSyntax, span_off + bad_cp, "forbidden XML 1.0 character"};
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool pack_escaped_attrs_to_arena(
    StringArena& arena, const char* raw_p, size_t raw_len, bool strict_xml, uint32_t& out_block_off) {
    const size_t block_start = arena.size();
    uint32_t count = 0;
    (void)arena.alloc_raw(sizeof(count));
    const char* cur = raw_p;
    const char* const end = raw_p + raw_len;
    std::string_view name, value;
    while (flexser::detail::next_raw_quoted_attr(cur, end, name, value)) {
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
        std::memcpy(attr, &nlen, 4u);
        std::memcpy(attr + 4u, &vlen, 4u);
        std::memcpy(attr + 8u, name.data(), name.size());
        arena.commit_used(attr_off, 8u + name.size() + value_len);
        ++count;
    }
    std::memcpy(arena.base() + block_start, &count, sizeof(count));
    out_block_off = static_cast<uint32_t>(block_start);
    return true;
}

[[nodiscard]] FLEXSER_AINLINE const char* read_xml_name(
    const char* first, const char* end, bool& io_non_ascii) noexcept {
    const auto start = static_cast<uint8_t>(*first);
    if (!is_valid_xml_name_start(start)) return first;
    const char* cur = first + (start < 0x80u);
    while (cur < end && kXmlAsciiNameChar[static_cast<uint8_t>(*cur)]) ++cur;
    if (cur < end && static_cast<uint8_t>(*cur) >= 0x80u) {
        io_non_ascii = true;
        do { ++cur; } while (cur < end && !is_xml_name_stop(static_cast<uint8_t>(*cur)));
        return valid_xml_name(std::string_view(first, static_cast<size_t>(cur - first))) ? cur : first;
    }
    return cur;
}

[[nodiscard]] inline bool lex_strict_start_tag_general(
    const char* buf, size_t len, size_t lt, LexedMarkup& tok, Error& err) {
    const char* const end = buf + len;
    const char* const name = buf + lt + 1u;
    bool non_ascii = false;
    const char* const attrs = read_xml_name(name, end, non_ascii);
    const char* cur = attrs;
    if (attrs == name) {
        err = Error{ErrorCode::InvalidSyntax, lt, "invalid XML element name"};
        return false;
    }

    struct Name { const char* data; size_t length; uint64_t fp; };
    flexser::detail::SmallStack<Name, 24> names;
    uint64_t seen = 0;
    bool has_attrs = false, normalize = false;

    if (cur < end && xml_space(*cur)) {
        do {
            do { ++cur; } while (cur < end && xml_space(*cur));
            if (cur == end || *cur == '>' || *cur == '/') break;
            const char* const key = cur;
            cur = read_xml_name(key, end, non_ascii);
            if (cur == key) break;
            const size_t ksz = static_cast<size_t>(cur - key);
            uint64_t fp = flexser::detail::pack_first8_fast(key, ksz, end);
            if (ksz > 8u) fp ^= flexser::detail::load_u64_le(cur - 8);
            const uint64_t bit = uint64_t{1} << ((static_cast<uint8_t>(cur[-1]) + ksz) & 63u);
            const size_t cands = (seen & bit) != 0 ? names.size() : 0;
            for (size_t i = 0; i < cands; ++i) {
                if (names[i].fp == fp && names[i].length == ksz &&
                    (ksz <= 8u || std::memcmp(names[i].data, key, ksz) == 0)) {
                    err = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(key - buf), "duplicate XML attribute"};
                    return false;
                }
            }
            seen |= bit;
            (void)names.push_checked({key, ksz, fp}, 4096u);
            while (cur < end && xml_space(*cur)) ++cur;
            if (cur == end || *cur != '=') {
                err = Error{cur == end ? ErrorCode::UnclosedTag : ErrorCode::InvalidSyntax,
                            static_cast<size_t>(cur - buf), "expected XML attribute '='"};
                return false;
            }
            ++cur;
            while (cur < end && xml_space(*cur)) ++cur;
            if (cur == end || (*cur != '"' && *cur != '\'')) {
                err = Error{cur == end ? ErrorCode::UnclosedTag : ErrorCode::InvalidSyntax,
                            static_cast<size_t>(cur - buf), "expected quoted XML attribute"};
                return false;
            }
            const char q = *cur++;
            for (; cur < end && *cur != q; ++cur) {
                const auto b = static_cast<uint8_t>(*cur);
                if (b == uint8_t('<') || !is_valid_ascii_xml_char(b)) {
                    err = Error{ErrorCode::InvalidSyntax, static_cast<size_t>(cur - buf), "forbidden byte in XML attribute"};
                    return false;
                }
                if (b == uint8_t('&') || b == uint8_t('\r') || b == uint8_t('\n') || b == uint8_t('\t')) normalize = true;
                else if (b >= 0x80u) non_ascii = true;
            }
            if (cur == end) break;
            ++cur;
        } while (cur < end && xml_space(*cur));
        has_attrs = (seen != 0);
    }

    const bool self_close = (end - cur >= 2 && cur[0] == '/' && cur[1] == '>');
    if (cur == end || (!self_close && *cur != '>')) {
        err = Error{cur == end ? ErrorCode::UnclosedTag : ErrorCode::InvalidSyntax,
                    static_cast<size_t>(cur - buf), "malformed XML start tag"};
        return false;
    }
    tok = LexedMarkup{self_close ? EventKind::EmptyElement : EventKind::StartElement,
                      lt + 1u, static_cast<size_t>(attrs - name), static_cast<size_t>(attrs - buf),
                      static_cast<size_t>(cur - attrs), static_cast<size_t>(cur - buf) + 1u + self_close,
                      has_attrs, normalize, false, non_ascii};
    return true;
}

[[nodiscard]] inline bool lex_bang_construct(
    const char* buf, size_t len, size_t lt, const ParseOptions& opts, LexedMarkup& out, Error& err) noexcept {
    if (lt + 4u <= len && buf[lt + 2u] == '-' && buf[lt + 3u] == '-') {
        const size_t end = find_end3(buf, len, lt + 4u, '-', '-', '>');
        if (end == std::string_view::npos) {
            err = Error{ErrorCode::UnclosedComment, lt, "unterminated XML comment"};
            return false;
        }
        const std::string_view comment(buf + lt + 4u, end - lt - 7u);
        bool non_ascii = false;
        if (opts.strict_xml && (comment.ends_with('-') || comment.find("--") != std::string_view::npos)) {
            err = Error{ErrorCode::InvalidSyntax, lt, "XML comments cannot contain '--'"};
            return false;
        }
        for (char c : comment) {
            const auto b = static_cast<uint8_t>(c);
            if (opts.strict_xml && !is_valid_ascii_xml_char(b)) {
                err = Error{ErrorCode::InvalidSyntax, lt, "forbidden control byte in XML comment"};
                return false;
            }
            if (b >= 0x80u) non_ascii = true;
        }
        out = LexedMarkup{opts.preserve_comments ? EventKind::Comment : EventKind::Eof,
                          0, 0, lt + 4u, comment.size(), end, false, false, false, non_ascii};
        return true;
    }
    if (lt + 9u <= len && std::memcmp(buf + lt + 2u, "[CDATA[", 7) == 0) {
        const size_t end = find_end3(buf, len, lt + 9u, ']', ']', '>');
        if (end == std::string_view::npos) {
            err = Error{ErrorCode::UnclosedCData, lt, "unterminated CDATA section"};
            return false;
        }
        const std::string_view cdata(buf + lt + 9u, (end - 3u) - (lt + 9u));
        bool non_ascii = false;
        for (char c : cdata) {
            const auto b = static_cast<uint8_t>(c);
            if (opts.strict_xml && !is_valid_ascii_xml_char(b)) {
                err = Error{ErrorCode::InvalidSyntax, lt, "forbidden control byte in CDATA"};
                return false;
            }
            if (b >= 0x80u) non_ascii = true;
        }
        out = LexedMarkup{EventKind::CData, 0, 0, lt + 9u, cdata.size(), end, false, false, false, non_ascii};
        return true;
    }
    if (lt + 9u <= len && (std::memcmp(buf + lt + 2u, "DOCTYPE", 7) == 0 ||
                           (!opts.strict_xml && std::memcmp(buf + lt + 2u, "doctype", 7) == 0))) {
        const size_t end = skip_doctype(buf, len, lt + 9u);
        if (end == std::string_view::npos) {
            err = Error{ErrorCode::UnexpectedEof, lt, "unterminated DOCTYPE declaration"};
            return false;
        }
        out = LexedMarkup{EventKind::Eof, 0, 0, 0, 0, end, false, false, true, false};
        return true;
    }
    err = Error{ErrorCode::InvalidSyntax, lt, "unsupported '<!' declaration"};
    return false;
}

[[nodiscard]] inline bool lex_pi_construct(
    const char* buf, size_t len, size_t lt, bool initial, const ParseOptions& opts, LexedMarkup& out, Error& err) noexcept {
    const size_t end = find_end2(buf, len, lt + 2u, '?', '>');
    if (end == std::string_view::npos) {
        err = Error{ErrorCode::UnexpectedEof, lt, "unterminated processing instruction"};
        return false;
    }
    const size_t ns = lt + 2u;
    size_t np = ns;
    while (np < end - 2u && !is_xml_name_stop(static_cast<uint8_t>(buf[np]))) ++np;
    const std::string_view name(buf + ns, np - ns);
    const bool reserved = name.size() == 3 && (name[0] | 32) == 'x' && (name[1] | 32) == 'm' && (name[2] | 32) == 'l';
    if (opts.strict_xml) {
        if (!valid_xml_name(name) || (np < end - 2u && !xml_space(buf[np])) || (reserved && (!initial || name != "xml"))) {
            err = Error{ErrorCode::InvalidSyntax, lt, "invalid XML processing instruction"};
            return false;
        }
        bool dummy = false;
        if (reserved && !validate_xml_decl(std::string_view(buf + np, (end - 2u) - np), dummy)) {
            err = Error{ErrorCode::InvalidSyntax, lt, "malformed XML declaration"};
            return false;
        }
    }
    bool non_ascii = false;
    for (size_t i = lt + 2u; i < end - 2u; ++i) {
        const auto b = static_cast<uint8_t>(buf[i]);
        if (opts.strict_xml && !is_valid_ascii_xml_char(b)) {
            err = Error{ErrorCode::InvalidSyntax, i, "forbidden control byte in XML PI"};
            return false;
        }
        if (b >= 0x80u) non_ascii = true;
    }
    if (!opts.preserve_comments || reserved) {
        out = LexedMarkup{EventKind::Eof, 0, 0, 0, 0, end, false, false, false, non_ascii};
        return true;
    }
    size_t vs = np;
    while (vs < end - 2u && static_cast<uint8_t>(buf[vs]) <= 0x20u) ++vs;
    out = LexedMarkup{EventKind::PI, ns, np - ns, vs, (end - 2u) - vs, end, false, false, false, non_ascii};
    return true;
}

[[nodiscard]] FLEXSER_AINLINE bool lex_xml_construct(
    const char* buf, size_t len, size_t lt, const ParseOptions& opts,
    LexedMarkup& out, Error& err, bool begins_document = true) {
    if (lt + 1u >= len) [[unlikely]] {
        err = Error{ErrorCode::UnexpectedEof, lt, "truncated '<' at end of XML"};
        return false;
    }
    const char c1 = buf[lt + 1u];
    if (c1 == '/') {
        const size_t ns = lt + 2u;
        size_t p = ns;
        bool non_ascii = false;
        if (opts.strict_xml && ns < len) {
            p = static_cast<size_t>(read_xml_name(buf + ns, buf + len, non_ascii) - buf);
        } else {
            while (p < len && !is_xml_name_stop(static_cast<uint8_t>(buf[p]))) {
                if (static_cast<uint8_t>(buf[p]) >= 0x80u) non_ascii = true;
                ++p;
            }
        }
        const size_t nlen = p - ns;
        while (p < len && (opts.strict_xml ? xml_space(buf[p]) : static_cast<uint8_t>(buf[p]) <= 0x20u)) ++p;
        if (p >= len || buf[p] != '>' || nlen == 0) [[unlikely]] {
            err = Error{ErrorCode::InvalidSyntax, lt, "malformed XML closing tag"};
            return false;
        }
        out = LexedMarkup{EventKind::EndElement, ns, nlen, 0, 0, p + 1u, false, false, false, non_ascii};
        return true;
    }
    if (c1 == '!') [[unlikely]] return lex_bang_construct(buf, len, lt, opts, out, err);
    if (c1 == '?') [[unlikely]] return lex_pi_construct(buf, len, lt, begins_document && lt == 0, opts, out, err);

    if (opts.strict_xml) {
        if (try_lex_fast_start_tag(buf, len, lt, out)) [[likely]] return true;
        return lex_strict_start_tag_general(buf, len, lt, out, err);
    }

    const size_t name_off = lt + 1u;
    size_t np = name_off;
    while (np < len && !is_xml_name_stop(static_cast<uint8_t>(buf[np]))) ++np;
    if (np == name_off) {
        err = Error{ErrorCode::InvalidSyntax, lt, "missing XML element name"};
        return false;
    }
    bool has_amp_cr = false;
    size_t gt = np;
    if (np < len && buf[np] == '>') [[likely]] gt = np;
    else if (np + 1u < len && buf[np] == '/' && buf[np + 1u] == '>') gt = np + 1u;
    else {
        gt = find_tag_gt(buf, len, np, has_amp_cr);
        if (gt == std::string_view::npos) {
            err = Error{ErrorCode::UnclosedTag, lt, "unclosed XML start tag"};
            return false;
        }
    }
    bool non_ascii = false;
    for (size_t i = lt + 1u; i < gt; ++i) if (static_cast<uint8_t>(buf[i]) >= 0x80u) { non_ascii = true; break; }
    const bool self_close = (gt > np && buf[gt - 1u] == '/');
    const size_t attr_end = self_close ? (gt - 1u) : gt;
    size_t attr_start = np;
    while (attr_start < attr_end && static_cast<uint8_t>(buf[attr_start]) <= 0x20u) ++attr_start;
    out = LexedMarkup{self_close ? EventKind::EmptyElement : EventKind::StartElement,
                      name_off, np - name_off, np, attr_end - np, gt + 1u,
                      attr_start < attr_end, has_amp_cr, false, non_ascii};
    return true;
}

struct OpenElemFrame {
    uint32_t node_idx = 0;
    uint32_t name_off = 0;
    uint32_t name_len = 0;
    uint64_t name_w0  = 0;
};

[[nodiscard]] Result<void> parse_xml_dtd_integrated(
    Document& doc, std::string_view raw_input, const ParseOptions& opts);

[[nodiscard]] HWY_ATTR Result<void> parse_markup_dom_hwy_impl(
    Document& doc, std::string_view raw_input, const ParseOptions& opts, Format fmt) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;

    if (raw_input.size() >= 2u) {
        const auto b0 = static_cast<uint8_t>(raw_input[0]);
        const auto b1 = static_cast<uint8_t>(raw_input[1]);
        if ((b0 == 0xFFu && b1 == 0xFEu) || (b0 == 0xFEu && b1 == 0xFFu) ||
            (b0 == 0x3Cu && b1 == 0x00u) || (b0 == 0x00u && b1 == 0x3Cu) ||
            (b0 == 0x00u && b1 == 0x00u)) [[unlikely]] {
            if (fmt == Format::Xml) return parse_xml_dtd_integrated(doc, raw_input, opts);
            return Error{ErrorCode::InvalidSyntax, 0, "unsupported markup prologue or DTD"};
        }
    }

    std::string_view sv = raw_input;
    const size_t bom_off = flexser::detail::strip_utf8_bom(sv);

    if (opts.strict_xml && sv.starts_with("<?xml") && sv.size() > 5u && (xml_space(sv[5]) || sv[5] == '?')) {
        const std::string_view enc = sniff_xml_decl_encoding(sv);
        if (!enc.empty()) {
            if (!valid_enc_name(enc)) return Error{ErrorCode::InvalidSyntax, bom_off, "invalid XML encoding name"};
            if (bom_off > 0 && !ascii_ieq(enc, "utf-8"))
                return Error{ErrorCode::InvalidSyntax, bom_off, "XML encoding conflicts with UTF-8 BOM"};
            if (!ascii_ieq(enc, "utf-8")) [[unlikely]] {
                if (fmt == Format::Xml) return parse_xml_dtd_integrated(doc, raw_input, opts);
                return Error{ErrorCode::InvalidSyntax, 0, "unsupported markup prologue or DTD"};
            }
        }
    }

    const char* const buf = sv.data();
    const size_t len = sv.size();
    const char* const buf_end = buf + len;

    const size_t est_nodes = max_markup_tape_nodes(len);
    TapeBuilder tb(doc, fmt, buf, len, est_nodes);
    TapeNode* __restrict out = tb.reserve_raw_batch(est_nodes);
    TapeNode* const tape_base = tb.nodes().data();

    flexser::detail::SmallStack<OpenElemFrame, 128> stack;
    uint32_t parent = 0;
    size_t pos = 0;
    bool saw_root = false;
    Error err{};

    auto emit_leaf_raw = [&](NodeKind k, uint32_t koff, uint32_t klen, bool karena,
                             uint32_t voff, uint32_t vlen, bool varena) {
        const auto idx = static_cast<uint32_t>(out - tape_base);
        uint32_t kp = klen, vp = vlen;
        if (kp > TapeNode::kMaxFastKey || vp > TapeNode::kMaxFastVal) [[unlikely]] {
            if (kp > TapeNode::kMaxFastKey) kp = TapeNode::kKeySentinel;
            if (vp > TapeNode::kMaxFastVal) vp = TapeNode::kValSentinel;
            tb.overflows().push_back(OverflowSpan{idx, klen, vlen});
        }
        *out++ = TapeNode::make_fast_leaf(k, parent, koff, kp, voff, vp, false, karena, varena);
    };

    while (pos < len) {
        size_t lt = pos;
        if (buf[lt] != '<') {
            bool fast_skipped = false;
            if ((!opts.preserve_whitespace || parent == 0) &&
                (buf[lt] == ' ' || buf[lt] == '\n' || buf[lt] == '\t')) [[likely]] {
                size_t p_ws = lt + 1u;
                while (p_ws + 8u <= len && flexser::detail::load_u64_le(buf + p_ws) == 0x2020202020202020ULL) p_ws += 8u;
                while (p_ws < len && (buf[p_ws] == ' ' || buf[p_ws] == '\n' || buf[p_ws] == '\t')) ++p_ws;
                if (p_ws == len) break;
                if (buf[p_ws] == '<') [[likely]] {
                    lt = p_ws;
                    fast_skipped = true;
                }
            }
            if (!fast_skipped) {
                const TextScanFlags tf = scan_xml_text_fused(buf, pos, len, opts.strict_xml);
                lt = tf.lt_pos;
                if (parent != 0) {
                    if (tf.has_bad_ctrl) [[unlikely]]
                        return Error{ErrorCode::InvalidSyntax, bom_off + pos, "forbidden control character in XML text"};
                    const std::string_view text(buf + pos, lt - pos);
                    if (tf.has_rbracket && opts.strict_xml && text.find("]]>") != std::string_view::npos) [[unlikely]]
                        return Error{ErrorCode::InvalidSyntax, bom_off + pos, "']]>' is forbidden in XML character data"};
                    if (tf.has_non_ascii && !validate_non_ascii_span(text, pos, opts, err)) [[unlikely]] {
                        err.offset += bom_off; return err;
                    }
                    size_t ws = pos;
                    if (!opts.preserve_whitespace) {
                        while (ws < lt && static_cast<uint8_t>(buf[ws]) <= 0x20u) ++ws;
                    }
                    if (ws < lt) {
                        const size_t tlen = lt - pos;
                        if (!tf.has_amp_or_cr) [[likely]] {
                            emit_leaf_raw(NodeKind::Text, 0u, 0u, false,
                                          static_cast<uint32_t>(pos), static_cast<uint32_t>(tlen), false);
                        } else {
                            uint32_t aoff = 0;
                            char* dst = tb.arena().alloc_raw(tlen + 4u, aoff);
                            size_t ulen = 0;
                            if (!unescape_xml_span(buf + pos, tlen, dst, ulen, opts.strict_xml)) [[unlikely]]
                                return Error{ErrorCode::InvalidEscape, bom_off + pos, "invalid XML entity or character reference"};
                            tb.arena().commit_used(aoff, ulen);
                            emit_leaf_raw(NodeKind::Text, 0u, 0u, false, aoff, static_cast<uint32_t>(ulen), true);
                        }
                    }
                } else if (opts.strict_xml) {
                    if (tf.has_bad_ctrl) return Error{ErrorCode::InvalidSyntax, bom_off + pos, "forbidden control byte outside root"};
                    size_t ws = pos;
                    while (ws < lt && xml_space(buf[ws])) ++ws;
                    if (ws < lt) return Error{ErrorCode::InvalidSyntax, bom_off + ws, "text outside the XML root"};
                }
                if (lt == len) break;
            }
        }

        if (lt + 1u < len && buf[lt + 1u] == '!' && opts.strict_xml && sv.substr(lt).starts_with("<!DOCTYPE")) [[unlikely]] {
            if (saw_root) return Error{ErrorCode::InvalidSyntax, bom_off + lt, "DOCTYPE after root element"};
            if (fmt == Format::Xml) return parse_xml_dtd_integrated(doc, raw_input, opts);
            return Error{ErrorCode::InvalidSyntax, 0, "unsupported markup prologue or DTD"};
        }

        LexedMarkup tok;
        if (!lex_xml_construct(buf, len, lt, opts, tok, err) || (opts.strict_xml && tok.doctype && saw_root)) [[unlikely]] {
            if (opts.strict_xml && tok.doctype && saw_root)
                return Error{ErrorCode::InvalidSyntax, bom_off + lt, "DOCTYPE after root element"};
            err.offset += bom_off;
            return err;
        }
        if (tok.has_non_ascii && !validate_non_ascii_span(std::string_view(buf + lt, tok.next_pos - lt), lt, opts, err)) [[unlikely]] {
            err.offset += bom_off;
            return err;
        }

        if (tok.kind == EventKind::EmptyElement || tok.kind == EventKind::StartElement) [[likely]] {
            if (opts.strict_xml && parent == 0 && saw_root) [[unlikely]]
                return Error{ErrorCode::InvalidSyntax, bom_off + lt, "multiple root elements in XML document"};
            if (stack.size() >= opts.max_depth) [[unlikely]]
                return Error{ErrorCode::DepthLimitExceeded, bom_off + lt, "XML element nesting exceeds max_depth"};

            const auto idx = static_cast<uint32_t>(out - tape_base);
            const auto klen = static_cast<uint32_t>(tok.name_len);
            const auto alen = tok.has_attrs ? static_cast<uint32_t>(tok.span_len) : 0u;
            uint32_t k_pack = klen, a_pack = alen;
            const bool arena_attrs = tok.has_attrs && tok.has_amp_cr;
            if (arena_attrs) [[unlikely]] {
                uint32_t a_off = 0;
                if (!pack_escaped_attrs_to_arena(tb.arena(), buf + tok.span_off, tok.span_len, opts.strict_xml, a_off))
                    return Error{ErrorCode::InvalidSyntax, bom_off + tok.span_off, "invalidly escaped XML attribute"};
                if (klen > TapeNode::kMaxFastKey) k_pack = TapeNode::kKeySentinel;
                tb.overflows().push_back(OverflowSpan{idx, klen, a_off});
                a_pack = 0u;
            } else if (klen > TapeNode::kMaxFastKey || alen > TapeNode::kMaxFastVal) [[unlikely]] {
                if (klen > TapeNode::kMaxFastKey) k_pack = TapeNode::kKeySentinel;
                if (alen > TapeNode::kMaxFastVal) a_pack = TapeNode::kValSentinel;
                tb.overflows().push_back(OverflowSpan{idx, klen, alen});
            }

            saw_root = true;
            *out++ = TapeNode::make_container(
                NodeKind::Element, parent, static_cast<uint32_t>(tok.name_off),
                k_pack, idx + 1u, false, tok.has_attrs, a_pack, arena_attrs);

            if (tok.kind == EventKind::StartElement) {
                const uint64_t w0 = flexser::detail::pack_first8_fast(buf + tok.name_off, tok.name_len, buf_end);
                (void)stack.push_checked(OpenElemFrame{idx, static_cast<uint32_t>(tok.name_off), klen, w0},
                                         opts.max_depth + 1u);
                parent = idx;
            }
        } else if (tok.kind == EventKind::EndElement) [[likely]] {
            if (stack.empty()) [[unlikely]]
                return Error{ErrorCode::MismatchedTag, bom_off + lt, "closing tag without matching open element"};
            const OpenElemFrame top = stack.pop();
            const uint64_t cw0 = flexser::detail::pack_first8_fast(buf + tok.name_off, tok.name_len, buf_end);
            if (tok.name_len != top.name_len || cw0 != top.name_w0 ||
                (tok.name_len > 8u && std::memcmp(buf + tok.name_off + 8u, buf + top.name_off + 8u, tok.name_len - 8u) != 0)) [[unlikely]] {
                return Error{ErrorCode::MismatchedTag, bom_off + lt, "closing tag name does not match open element"};
            }
            tape_base[top.node_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
            parent = tape_base[top.node_idx].parent;
        } else if (tok.kind != EventKind::Eof) {
            if (tok.kind == EventKind::CData && parent == 0 && opts.strict_xml)
                return Error{ErrorCode::InvalidSyntax, bom_off + lt, "CDATA outside root element"};
            const NodeKind nk = tok.kind == EventKind::CData ? NodeKind::CData
                              : tok.kind == EventKind::Comment ? NodeKind::Comment : NodeKind::PI;
            auto voff = static_cast<uint32_t>(tok.span_off);
            auto vsz  = static_cast<uint32_t>(tok.span_len);
            const std::string_view raw(buf + tok.span_off, tok.span_len);
            const bool norm = raw.find('\r') != std::string_view::npos;
            if (norm) {
                char* dst = tb.arena().alloc_raw(raw.size(), voff);
                vsz = 0;
                for (size_t i = 0; i < raw.size(); ++i) {
                    dst[vsz++] = raw[i] == '\r' ? '\n' : raw[i];
                    if (raw[i] == '\r' && i + 1u < raw.size() && raw[i + 1u] == '\n') ++i;
                }
                tb.arena().commit_used(voff, vsz);
            }
            emit_leaf_raw(nk, static_cast<uint32_t>(tok.name_off), static_cast<uint32_t>(tok.name_len), false, voff, vsz, norm);
        }
        pos = tok.next_pos;
    }

    if (!stack.empty()) [[unlikely]]
        return Error{ErrorCode::UnclosedTag, bom_off + len, "unclosed XML element at EOF"};
    if (opts.strict_xml && !saw_root) [[unlikely]]
        return Error{ErrorCode::InvalidSyntax, bom_off, "empty XML document (no root element)"};

    tb.commit_raw_batch(out);
    tb.finish();
    return {};
}


Result<void> parse_markup_dom_hwy(
    Document& doc, std::string_view raw_input, const ParseOptions& opts, Format fmt) {
    return parse_markup_dom_hwy_impl(doc, raw_input, opts, fmt);
}

size_t find_complete_markup_prefix(std::string_view sv) noexcept {
    const char* const p = sv.data();
    const size_t n = sv.size();
    size_t pos = 0;
    size_t last_safe = 0;

    while (pos < n) {
        if (p[pos] != '<') {
            const size_t rel = simd::find_byte(p + pos, n - pos, '<');
            const size_t text_end = pos + rel;
            if (text_end < n) {
                last_safe = text_end;
                pos = text_end;
            } else {
                break;
            }
        }
        if (pos + 1u >= n) break;
        const char c1 = p[pos + 1u];
        size_t next = std::string_view::npos;
        if (c1 == '!') {
            if (pos + 4u <= n && p[pos + 2u] == '-' && p[pos + 3u] == '-') {
                next = find_end3(p, n, pos + 4u, '-', '-', '>');
            } else if (pos + 9u <= n && std::memcmp(p + pos + 2u, "[CDATA[", 7) == 0) {
                next = find_end3(p, n, pos + 9u, ']', ']', '>');
            } else if (pos + 9u <= n && (std::memcmp(p + pos + 2u, "DOCTYPE", 7) == 0 ||
                                         std::memcmp(p + pos + 2u, "doctype", 7) == 0)) {
                next = skip_doctype(p, n, pos + 9u);
            } else if (n - pos < 9u) {
                break;
            } else {
                return pos + 2u;
            }
        } else if (c1 == '?') {
            next = find_end2(p, n, pos + 2u, '?', '>');
        } else {
            bool dummy = false;
            next = find_tag_gt(p, n, pos + 1u, dummy);
            if (next != std::string_view::npos) ++next;
        }
        if (next == std::string_view::npos) break;
        pos = next;
        last_safe = pos;
    }
    return last_safe;
}

void put_markup_escaped(flexser::detail::ByteSink& sink, std::string_view s, bool escape_quotes) {
    const char* p = s.data();
    size_t rem = s.size();
    while (rem > 0) {
        const size_t safe = escape_quotes
                                ? simd::find_byte4(p, rem, '&', '<', '>', '"')
                                : simd::find_byte4(p, rem, '&', '<', '>', '&');
        if (safe > 0) {
            sink.put_raw(p, safe);
            p += safe;
            rem -= safe;
            if (rem == 0) return;
        }
        switch (*p++) {
            case '&': sink.put_raw("&amp;", 5);  break;
            case '<': sink.put_raw("&lt;", 4);   break;
            case '>': sink.put_raw("&gt;", 4);   break;
            case '"': sink.put_raw("&quot;", 6); break;
            default: break;
        }
        --rem;
    }
}

namespace {
void write_node_impl(flexser::detail::ByteSink& sink, Node n, const WriteOptions& opts, size_t depth) {
        if (!n) return;
        const NodeKind k = n.kind();
        if (opts.pretty && depth > 0 && (k == NodeKind::Element || k == NodeKind::Comment || k == NodeKind::PI)) {
            sink.put_spaces(depth * opts.indent_spaces);
        }

        switch (k) {
            case NodeKind::Element: {
                const std::string_view tag = n.name();
                sink.put_char('<');
                sink.put_sv(tag);
                if (n.has_attrs()) {
                    for (Attribute a : n.attributes()) {
                        sink.put_char(' ');
                        sink.put_sv(a.name());
                        sink.put_2chars('=', '"');
                        put_markup_escaped(sink, a.value(), true);
                        sink.put_char('"');
                    }
                }
                Node fc = n.first_child();
                if (!fc) {
                    sink.put_2chars('/', '>');
                    if (opts.pretty) sink.put_char('\n');
                    return;
                }
                sink.put_char('>');
                const bool single_inline_text =
                    !fc.next_sibling() && (fc.kind() == NodeKind::Text || fc.kind() == NodeKind::CData);
                if (opts.pretty && !single_inline_text) sink.put_char('\n');

                for (Node c = fc; c; c = c.next_sibling()) {
                    write_node_impl(sink, c, opts, single_inline_text ? 0 : (depth + 1));
                }

                if (opts.pretty && !single_inline_text) sink.put_spaces(depth * opts.indent_spaces);
                sink.put_2chars('<', '/');
                sink.put_sv(tag);
                sink.put_char('>');
                if (opts.pretty) sink.put_char('\n');
                break;
            }
            case NodeKind::Text:
                put_markup_escaped(sink, n.text(), false);
                break;
            case NodeKind::CData:
                sink.put_raw("<![CDATA[", 9);
                sink.put_sv(n.text());
                sink.put_raw("]]>", 3);
                break;
            case NodeKind::Comment:
                sink.put_raw("<!--", 4);
                sink.put_sv(n.text());
                sink.put_raw("-->", 3);
                if (opts.pretty) sink.put_char('\n');
                break;
            case NodeKind::PI:
                sink.put_2chars('<', '?');
                sink.put_sv(n.name());
                if (!n.text().empty()) {
                    sink.put_char(' ');
                    sink.put_sv(n.text());
                }
                sink.put_2chars('?', '>');
                if (opts.pretty) sink.put_char('\n');
                break;
            default: {
                const std::string_view key = n.name().empty() ? std::string_view("item") : n.name();
                sink.put_char('<');
                sink.put_sv(key);
                if (n.is_null()) {
                    sink.put_2chars('/', '>');
                } else if (n.is_container()) {
                    sink.put_char('>');
                    for (Node c = n.first_child(); c; c = c.next_sibling()) {
                        write_node_impl(sink, c, opts, depth + 1);
                    }
                    sink.put_2chars('<', '/');
                    sink.put_sv(key);
                    sink.put_char('>');
                } else {
                    sink.put_char('>');
                    put_markup_escaped(sink, n.text(), false);
                    sink.put_2chars('<', '/');
                    sink.put_sv(key);
                    sink.put_char('>');
                }
                if (opts.pretty) sink.put_char('\n');
                break;
            }
        }
    }
} // namespace

} // namespace detail

std::string_view PullEvent::unescaped_text() const {
        if (!may_have_escape || !scratch) return text;
        if (unescape_cached) return cached_unescaped;
        unescape_cached = true;
        if (simd::find_byte2(text.data(), text.size(), '&', '\r') >= text.size()) {
            cached_unescaped = text;
            return text;
        }
        uint32_t off = 0;
        char* dst = scratch->alloc_raw(text.size() + 4u, off);
        size_t ulen = 0;
        (void)detail::unescape_xml_into(text.data(), text.size(), dst, ulen, false, false);
        scratch->commit_used(off, ulen);
        cached_unescaped = scratch->view(off, static_cast<uint32_t>(ulen));
        return cached_unescaped;
    }

PullParser::PullParser(std::string_view input, bool skip_ws_text) noexcept
    : PullParser(input, ParseOptions{.validate_utf8 = false, .preserve_comments = true,
                                     .preserve_whitespace = !skip_ws_text, .strict_xml = false,
                                     .check_tag_balance = true, .max_depth = 1024}) {}

PullParser::PullParser(std::string_view input, ParseOptions opts) noexcept
    : PullParser(input, opts, InputPart::Document) {}

PullParser::PullParser(std::string_view input, ParseOptions opts, InputPart part) noexcept
    : opts_(opts), begins_document_(part != InputPart::LaterFragment) {
    if (part == InputPart::Document) bom_off_ = flexser::detail::strip_utf8_bom(input);
    buf_ = input.data();
    len_ = input.size();
    if (auto result = detail::check_xml_characters(input, opts_); !result) {
        const auto& e = result.error();
        (void)fail_ev(e.code, e.offset, e.message());
    }
}

PullEvent PullParser::next() {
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
            if (!detail::lex_xml_construct(buf_, len_, lt, opts_, tok, lex_err, begins_document_))
                return fail_ev(lex_err.code, lex_err.offset, lex_err.message());
            pos_ = tok.next_pos;
            if (tok.kind == EventKind::Eof) continue;
            return materialize_markup_event(lt, tok);
        }
        if (opts_.check_tag_balance && !stack_.empty())
            return fail_ev(ErrorCode::UnclosedTag, len_, "unclosed XML tag at EOF");
        return PullEvent{EventKind::Eof};
    }

bool PullParser::try_next_text(PullEvent& out) noexcept {
        const size_t ts = pos_;
        pos_ += simd::find_byte(buf_ + pos_, len_ - pos_, '<');
        const std::string_view text(buf_ + ts, pos_ - ts);
        if (opts_.strict_xml && text.find("]]>") != std::string_view::npos) {
            out = fail_ev(ErrorCode::InvalidSyntax, ts, "']]>' is forbidden in XML character data");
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
        out = PullEvent{EventKind::Text, {}, text, AttributeRange{}, &scratch_, false, true, false, {}};
        return true;
    }

PullEvent PullParser::materialize_markup_event(size_t lt, const detail::LexedMarkup& tok) {
        const std::string_view nm(buf_ + tok.name_off, tok.name_len);
        if (tok.kind == EventKind::EndElement) {
            if (opts_.check_tag_balance) {
                if (stack_.empty() || !flexser::detail::fast_eq(stack_.pop(), nm))
                    return fail_ev(ErrorCode::MismatchedClosingTag, lt, "mismatched closing tag");
            }
            return PullEvent{EventKind::EndElement, nm, {}, AttributeRange{}, &scratch_, false, false, false, {}};
        }
        if (tok.kind == EventKind::StartElement || tok.kind == EventKind::EmptyElement) {
            AttributeRange ar{};
            if (tok.has_attrs) {
                if (tok.has_amp_cr) {
                    uint32_t boff = 0;
                    if (!detail::pack_escaped_attrs_to_arena(scratch_, buf_ + tok.span_off, tok.span_len, opts_.strict_xml, boff))
                        return fail_ev(ErrorCode::InvalidSyntax, tok.span_off, "invalid attribute escape");
                    ar = AttributeRange(scratch_.base(), boff);
                } else {
                    ar = AttributeRange(std::string_view(buf_ + tok.span_off, tok.span_len));
                }
            }
            const bool sc = (tok.kind == EventKind::EmptyElement);
            if (!sc && opts_.check_tag_balance && !stack_.push_checked(nm, opts_.max_depth))
                return fail_ev(ErrorCode::DepthLimitExceeded, lt, "max_depth exceeded");
            return PullEvent{tok.kind, nm, {}, ar, &scratch_, sc, false, false, {}};
        }
        return PullEvent{tok.kind, nm, std::string_view(buf_ + tok.span_off, tok.span_len),
                         AttributeRange{}, &scratch_, false, false, false, {}};
    }

PullEvent PullParser::fail_ev(ErrorCode c, size_t off, std::string_view msg) noexcept {
        err_ = Error{c, bom_off_ + off, msg};
        has_err_ = true;
        pos_ = len_;
        return PullEvent{EventKind::Error};
    }

namespace detail {

std::string write_markup_dom_string(const Document& doc, WriteOptions opts) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 128u);
    if (opts.xml_declaration) sink.put_sv("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    for (Node c = doc.virtual_root().first_child(); c; c = c.next_sibling()) {
        write_node_impl(sink, c, opts, 0);
    }
    return sink.to_string();
}

void write_markup_dom_into(const Document& doc, std::string& out, WriteOptions opts) {
    out = write_markup_dom_string(doc, opts);
}

namespace {

template <typename V>
using DtdStrMap = stria::flat_map<std::string, V, stria::Hash<std::string_view>, std::equal_to<>>;
using DtdStrSet = stria::flat_set<std::string, stria::Hash<std::string_view>, std::equal_to<>>;

constexpr void dtd_skip_ws(std::string_view s, size_t& p) noexcept {
    while (p < s.size() && xml_space(s[p])) ++p;
}
[[nodiscard]] constexpr bool dtd_req_ws(std::string_view s, size_t& p) noexcept {
    if (p >= s.size() || !xml_space(s[p])) return false;
    dtd_skip_ws(s, p);
    return true;
}

[[nodiscard]] Result<void> normalize_xml_encoding(
    std::string_view raw_input, std::string& out_transcoded, std::string_view& out_view) {
    const size_t n = raw_input.size();
    const auto* b = reinterpret_cast<const uint8_t*>(raw_input.data());
    if (n >= 4u && ((b[0] == 0x00 && b[1] == 0x00 && b[2] == 0xFE && b[3] == 0xFF) ||
                    (b[0] == 0xFF && b[1] == 0xFE && b[2] == 0x00 && b[3] == 0x00) ||
                    (b[0] == 0x00 && b[1] == 0x00 && b[2] == 0x00 && b[3] == 0x3C) ||
                    (b[0] == 0x3C && b[1] == 0x00 && b[2] == 0x00 && b[3] == 0x00))) {
        return Error{ErrorCode::InvalidSyntax, 0, "unsupported UCS-4 XML encoding"};
    }
    bool is_u16 = false, le = true, has_u16_bom = false;
    size_t start = 0;
    if (n >= 2u && ((b[0] == 0xFFu && b[1] == 0xFEu) || (b[0] == 0xFEu && b[1] == 0xFFu))) {
        is_u16 = has_u16_bom = true; le = (b[0] == 0xFFu); start = 2u;
    } else if (n >= 4u && ((b[0] == 0x3Cu && b[1] == 0x00u && b[2] != 0x00u && b[3] == 0x00u) ||
                           (b[0] == 0x00u && b[1] == 0x3Cu && b[2] == 0x00u && b[3] != 0x00u))) {
        is_u16 = true; le = (b[0] == 0x3Cu);
    }
    if (is_u16) {
        if (((n - start) & 1u) != 0u) return Error{ErrorCode::InvalidUtf8, n - 1u, "odd byte length in UTF-16 XML"};
        out_transcoded.clear(); out_transcoded.reserve(n);
        auto rd16 = [&](size_t o) noexcept -> uint16_t {
            return static_cast<uint16_t>(le ? (b[o] | (b[o + 1u] << 8)) : ((b[o] << 8) | b[o + 1u]));
        };
        for (size_t i = start; i < n; i += 2u) {
            uint32_t cp = rd16(i);
            if (cp >= 0xD800u && cp <= 0xDBFFu) {
                if (i + 2u >= n) return Error{ErrorCode::InvalidUtf8, i, "truncated UTF-16 surrogate"};
                const uint32_t lo = rd16(i + 2u);
                if (lo < 0xDC00u || lo > 0xDFFFu) return Error{ErrorCode::InvalidUtf8, i, "unpaired high surrogate"};
                i += 2u; cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
            } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                return Error{ErrorCode::InvalidUtf8, i, "unpaired low surrogate"};
            }
            char tmp[4]; char* p = tmp;
            if (!is_valid_xml_char_ref(cp) || !escape::append_u32_utf8_checked(p, cp))
                return Error{is_valid_xml_char_ref(cp) ? ErrorCode::InvalidUtf8 : ErrorCode::InvalidSyntax, i, "invalid UTF-16 XML char"};
            out_transcoded.append(tmp, static_cast<size_t>(p - tmp));
        }
        const std::string_view enc = sniff_xml_decl_encoding(out_transcoded);
        if (!has_u16_bom && enc.empty()) return Error{ErrorCode::InvalidSyntax, 0, "UTF-16 XML lacks BOM"};
        if (!enc.empty() && (!valid_enc_name(enc) ||
            !(ascii_ieq(enc, "utf-16") || (le && ascii_ieq(enc, "utf-16le")) || (!le && ascii_ieq(enc, "utf-16be"))))) {
            return Error{ErrorCode::InvalidSyntax, 0, "encoding conflicts with UTF-16 stream"};
        }
        out_view = out_transcoded;
        return {};
    }
    std::string_view sv = raw_input;
    const bool has_utf8_bom = flexser::detail::strip_utf8_bom(sv) > 0;
    const std::string_view enc = sniff_xml_decl_encoding(sv);
    if (!enc.empty()) {
        if (!valid_enc_name(enc)) return Error{ErrorCode::InvalidSyntax, 0, "invalid XML encoding name"};
        if (has_utf8_bom && !ascii_ieq(enc, "utf-8"))
            return Error{ErrorCode::InvalidSyntax, 3, "encoding conflicts with UTF-8 BOM"};
        const bool is_lat1 = ascii_ieq(enc, "iso-8859-1") || ascii_ieq(enc, "latin1");
        if (!has_utf8_bom && is_lat1 &&
            std::any_of(sv.begin(), sv.end(), [](char ch) { return static_cast<uint8_t>(ch) >= 0x80u; })) {
            out_transcoded.clear(); out_transcoded.reserve(sv.size() + 64u);
            for (char ch : sv) {
                const auto uc = static_cast<uint8_t>(ch);
                if (uc < 0x80u) out_transcoded.push_back(ch);
                else {
                    out_transcoded.push_back(static_cast<char>(0xC0u | (uc >> 6)));
                    out_transcoded.push_back(static_cast<char>(0x80u | (uc & 0x3Fu)));
                }
            }
            out_view = out_transcoded;
            return {};
        }
        if (ascii_ieq(enc, "us-ascii") || ascii_ieq(enc, "ascii")) {
            for (size_t i = 0; i < sv.size(); ++i)
                if (static_cast<uint8_t>(sv[i]) >= 0x80u)
                    return Error{ErrorCode::InvalidUtf8, i, "non-ASCII byte in US-ASCII XML"};
        } else if (!ascii_ieq(enc, "utf-8") && !is_lat1) {
            return Error{ErrorCode::InvalidSyntax, 0, "unsupported XML encoding"};
        }
    }
    out_view = raw_input;
    return {};
}

struct EntityDef { std::string value; bool external = false, unparsed = false; };
struct AttrDefInfo { bool non_cdata = false, has_default = false; std::string default_val; };

class IntegratedDtdProcessor {
public:
    IntegratedDtdProcessor(TapeBuilder* tape, const ParseOptions& opts, size_t raw_size)
        : tape_(tape), opts_(opts),
          budget_(raw_size + std::min<size_t>(raw_size, 128u * 1024u) * 64u + 1024u * 1024u) {}

    [[nodiscard]] static std::string normalize_eol(std::string_view raw) {
        std::string out; out.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\r') { out.push_back('\n'); if (i + 1u < raw.size() && raw[i + 1u] == '\n') ++i; }
            else out.push_back(raw[i]);
        }
        return out;
    }

    [[nodiscard]] Result<void> parse_document(std::string_view sv, size_t bom_off) {
        if (auto rc = check_xml_characters(sv, opts_); !rc) { Error e = rc.error(); e.offset += bom_off; return e; }
        src_ = sv;
        size_t pos = 0;
        if (sv.starts_with("<?xml") && sv.size() > 5u && (xml_space(sv[5]) || sv[5] == '?')) {
            const size_t ep = sv.find("?>", 5u);
            if (ep == std::string_view::npos) return Error{ErrorCode::UnexpectedEof, bom_off, "unterminated XML declaration"};
            if (opts_.strict_xml && !validate_xml_decl(sv.substr(5u, ep - 5u), standalone_yes_))
                return Error{ErrorCode::InvalidSyntax, bom_off, "malformed XML declaration"};
            pos = ep + 2u;
        }
        auto fail_bom = [&]() -> Error { err_.offset += bom_off; return err_; };
        bool saw_doctype = false;
        while (pos < sv.size()) {
            dtd_skip_ws(sv, pos);
            if (pos >= sv.size()) break;
            if (sv[pos] != '<') return Error{ErrorCode::InvalidSyntax, bom_off + pos, "unexpected char in XML prolog"};
            const int mr = try_consume_misc(sv, pos, 0u, tape_ != nullptr);
            if (mr < 0) return fail_bom();
            if (mr > 0) continue;
            if (sv.substr(pos).starts_with("<!DOCTYPE")) {
                if (saw_doctype) return Error{ErrorCode::InvalidSyntax, bom_off + pos, "duplicate DOCTYPE"};
                saw_doctype = true;
                if (!parse_doctype(sv, pos)) return fail_bom();
                continue;
            }
            break;
        }
        if (pos >= sv.size() || sv[pos] != '<' ||
            (pos + 1u < sv.size() && (sv[pos + 1u] == '!' || sv[pos + 1u] == '?' || sv[pos + 1u] == '/')))
            return Error{ErrorCode::InvalidSyntax, bom_off + pos, "missing root element"};
        if (!parse_element_tree(sv, pos, 0u, 0u)) return fail_bom();
        while (pos < sv.size()) {
            dtd_skip_ws(sv, pos);
            if (pos >= sv.size()) break;
            const int mr = try_consume_misc(sv, pos, 0u, tape_ != nullptr);
            if (mr < 0) return fail_bom();
            if (mr == 0) return Error{ErrorCode::InvalidSyntax, bom_off + pos, "trailing content after root"};
        }
        if (tape_) tape_->finish();
        return {};
    }

private:
    bool fail(ErrorCode c, size_t off, const char* msg) noexcept { err_ = Error{c, off, msg}; return false; }
    bool charge(size_t n, size_t off) noexcept {
        if (n > budget_) return fail(ErrorCode::InputTooLarge, off, "XML expansion budget exceeded");
        budget_ -= n; return true;
    }
    std::string_view read_name(std::string_view s, size_t& p) const noexcept {
        const size_t st = p;
        while (p < s.size() && !xml_space(s[p]) &&
               std::string_view(">/=?[]()|,*+;%&\"'").find(s[p]) == std::string_view::npos) ++p;
        const std::string_view nm = s.substr(st, p - st);
        if (nm.empty() || !valid_xml_name(nm)) { p = st; return {}; }
        return nm;
    }
    std::string_view read_ref_name(std::string_view s, size_t pos, size_t& after_semi) const noexcept {
        const size_t semi = s.find(';', pos + 1u);
        if (semi == std::string_view::npos) return {};
        size_t np = pos + 1u;
        const std::string_view nm = read_name(s, np);
        if (nm.empty() || np != semi) return {};
        after_semi = semi + 1u; return nm;
    }
    bool decode_char_ref(std::string_view s, size_t& pos, std::string& dst, bool strict, size_t err_off) {
        char dec[8]; char* dp = dec;
        if (!escape::decode_numeric_char_ref<is_valid_xml_char_ref>(s.data(), s.size(), pos, dp, strict))
            return fail(ErrorCode::InvalidEscape, err_off, "invalid numeric char ref");
        dst.append(dec, static_cast<size_t>(dp - dec)); return true;
    }
    static bool decode_builtin_entity(std::string_view en, std::string& dst) {
        char c = 0;
        if (en == "lt") c = '<'; else if (en == "gt") c = '>'; else if (en == "amp") c = '&';
        else if (en == "quot") c = '"'; else if (en == "apos") c = '\''; else return false;
        dst.push_back(c); return true;
    }
    int try_consume_misc(std::string_view s, size_t& pos, uint32_t parent, bool emit_dom) {
        if (s.substr(pos).starts_with("<!--")) {
            const size_t st = pos, end = s.find("-->", pos + 4u);
            if (end == std::string_view::npos) return fail(ErrorCode::UnclosedComment, st, "unterminated comment") ? 1 : -1;
            const std::string_view body = s.substr(pos + 4u, end - (pos + 4u));
            if (opts_.strict_xml && (body.ends_with('-') || body.find("--") != std::string_view::npos))
                return fail(ErrorCode::InvalidSyntax, st, "XML comment contains '--'") ? 1 : -1;
            if (emit_dom && tape_ && opts_.preserve_comments) {
                const std::string norm = normalize_eol(body);
                tape_->emit_leaf(NodeKind::Comment, parent, 0, 0, false, tape_->arena().append(norm), static_cast<uint32_t>(norm.size()), true);
            }
            pos = end + 3u; return 1;
        }
        if (s.substr(pos).starts_with("<?")) {
            const size_t st = pos, end = s.find("?>", pos + 2u);
            if (end == std::string_view::npos) return fail(ErrorCode::UnexpectedEof, st, "unterminated PI") ? 1 : -1;
            size_t p = pos + 2u;
            const std::string_view target = read_name(s, p);
            if (target.empty() || ascii_ieq(target, "xml") || (p < end && !xml_space(s[p])))
                return fail(ErrorCode::InvalidSyntax, st, "invalid PI target") ? 1 : -1;
            dtd_skip_ws(s, p);
            if (emit_dom && tape_ && opts_.preserve_comments) {
                const std::string norm = normalize_eol(s.substr(p, end - p));
                tape_->emit_leaf(NodeKind::PI, parent, tape_->arena().append(target), static_cast<uint32_t>(target.size()), true,
                                 tape_->arena().append(norm), static_cast<uint32_t>(norm.size()), true);
            }
            pos = end + 2u; return 1;
        }
        return 0;
    }
    static bool parse_quoted_literal(std::string_view s, size_t& p, std::string_view& out_lit) noexcept {
        if (p >= s.size() || (s[p] != '"' && s[p] != '\'')) return false;
        const char q = s[p++]; const size_t close = s.find(q, p);
        if (close == std::string_view::npos) return false;
        out_lit = s.substr(p, close - p); p = close + 1u; return true;
    }
    bool skip_external_id(std::string_view s, size_t& p, bool allow_pub_only, bool& found) {
        found = false;
        std::string_view lit;
        if (s.substr(p).starts_with("SYSTEM")) {
            p += 6u;
            if (!dtd_req_ws(s, p) || !parse_quoted_literal(s, p, lit)) return false;
            return found = has_external_subset_ = true;
        }
        if (s.substr(p).starts_with("PUBLIC")) {
            p += 6u;
            if (!dtd_req_ws(s, p) || !parse_quoted_literal(s, p, lit)) return false;
            for (char c : lit) {
                if (c != ' ' && c != '\r' && c != '\n' && static_cast<uint8_t>((c | 0x20) - 'a') >= 26u &&
                    static_cast<uint8_t>(c - '0') > 9u &&
                    std::string_view("-'()+,./:=?;!*#@$_%").find(c) == std::string_view::npos)
                    return false;
            }
            const size_t ws = p; dtd_skip_ws(s, p);
            if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
                if (p == ws || !parse_quoted_literal(s, p, lit)) return false;
            } else if (!allow_pub_only) return false;
            return found = has_external_subset_ = true;
        }
        return true;
    }
    bool build_entity_value(std::string_view raw, bool from_pe, std::string& out, size_t err_off) {
        out.clear();
        for (size_t i = 0; i < raw.size();) {
            const char c = raw[i];
            if (c == '%') {
                size_t next = 0;
                const std::string_view pn = from_pe ? read_ref_name(raw, i, next) : std::string_view{};
                if (pn.empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid PE ref");
                auto it = param_entities_.find(pn);
                if (it == param_entities_.end()) {
                    if (has_external_subset_ && !standalone_yes_) { i = next; continue; }
                    return fail(ErrorCode::InvalidSyntax, err_off, "undeclared PE");
                }
                if (!charge(it->second.value.size() + 1u, err_off)) return false;
                out.append(it->second.value); i = next;
            } else if (c == '&' && i + 1u < raw.size() && raw[i + 1u] == '#') {
                if (!decode_char_ref(raw, i, out, true, err_off)) return false;
            } else if (c == '&') {
                size_t next = 0;
                if (read_ref_name(raw, i, next).empty()) return fail(ErrorCode::InvalidSyntax, err_off, "malformed entity ref");
                out.append(raw.substr(i, next - i)); i = next;
            } else if (c == '\r') {
                out.push_back('\n'); i += (i + 1u < raw.size() && raw[i + 1u] == '\n') ? 2u : 1u;
            } else { out.push_back(c); ++i; }
        }
        return true;
    }
    bool parse_entity_decl(std::string_view s, size_t& p, bool from_pe, size_t err_off) {
        p += 8u;
        if (!dtd_req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after <!ENTITY");
        bool is_pe = false;
        if (p < s.size() && s[p] == '%') {
            is_pe = true; ++p;
            if (!dtd_req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "malformed PE decl");
        }
        const std::string_view ename = read_name(s, p);
        if (ename.empty() || !dtd_req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "invalid entity name");
        EntityDef def{};
        if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
            std::string_view lit;
            if (!parse_quoted_literal(s, p, lit) || !build_entity_value(lit, from_pe, def.value, err_off)) return false;
        } else {
            bool ext_ok = false;
            if (!skip_external_id(s, p, false, ext_ok) || !ext_ok) return fail(ErrorCode::InvalidSyntax, err_off, "expected entity value");
            def.external = true;
            const size_t ws = p; dtd_skip_ws(s, p);
            if (!is_pe && s.substr(p).starts_with("NDATA")) {
                p += 5u;
                if (ws == p - 5u || !dtd_req_ws(s, p) || read_name(s, p).empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid NDATA");
                def.unparsed = true;
            }
        }
        dtd_skip_ws(s, p);
        if (p >= s.size() || s[p++] != '>') return fail(ErrorCode::InvalidSyntax, err_off, "unclosed <!ENTITY>");
        (is_pe ? param_entities_ : general_entities_).try_emplace(std::string(ename), std::move(def));
        return true;
    }
    bool parse_attlist_decl(std::string_view s, size_t& p, bool from_pe, size_t err_off) {
        p += 9u;
        if (!dtd_req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after <!ATTLIST");
        const std::string_view elem_name = read_name(s, p);
        if (elem_name.empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid ATTLIST element");
        auto& elem_map = attlists_[std::string(elem_name)];
        for (;;) {
            const size_t wb = p; dtd_skip_ws(s, p);
            if (p < s.size() && s[p] == '>') { ++p; return true; }
            if (p == wb || (!from_pe && p < s.size() && s[p] == '%')) return fail(ErrorCode::InvalidSyntax, err_off, "malformed ATTLIST");
            const std::string_view aname = read_name(s, p);
            if (aname.empty() || !dtd_req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "invalid ATTLIST attr");
            bool non_cdata = true;
            if (s.substr(p).starts_with("CDATA") && p + 5u < s.size() && xml_space(s[p + 5u])) {
                non_cdata = false; p += 5u;
            } else if (p < s.size() && s[p] == '(') {
                for (++p; p < s.size() && s[p] != ')'; ++p)
                    if (s[p] == '<' || s[p] == '"' || s[p] == '\'') return fail(ErrorCode::InvalidSyntax, err_off, "bad enum in ATTLIST");
                if (p >= s.size()) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed '('");
                ++p;
            } else {
                const std::string_view tn = read_name(s, p);
                if (tn == "NOTATION") {
                    if (!dtd_req_ws(s, p) || p >= s.size() || s[p++] != '(') return fail(ErrorCode::InvalidSyntax, err_off, "bad NOTATION");
                    const size_t rp = s.find(')', p);
                    if (rp == std::string_view::npos) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed '('");
                    p = rp + 1u;
                } else if (tn != "ID" && tn != "IDREF" && tn != "IDREFS" && tn != "ENTITY" &&
                           tn != "ENTITIES" && tn != "NMTOKEN" && tn != "NMTOKENS") {
                    return fail(ErrorCode::InvalidSyntax, err_off, "unknown attribute type");
                }
            }
            if (!dtd_req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "missing space before DefaultDecl");
            AttrDefInfo info{non_cdata, false, {}};
            if (s.substr(p).starts_with("#REQUIRED")) p += 9u;
            else if (s.substr(p).starts_with("#IMPLIED")) p += 8u;
            else {
                if (s.substr(p).starts_with("#FIXED")) {
                    p += 6u;
                    if (!dtd_req_ws(s, p)) return fail(ErrorCode::InvalidSyntax, err_off, "missing space after #FIXED");
                }
                std::string_view dlit;
                if (!parse_quoted_literal(s, p, dlit) || dlit.find('<') != std::string_view::npos ||
                    !expand_attribute_value(dlit, info.non_cdata, info.default_val, err_off))
                    return err_.code == ErrorCode::Ok ? fail(ErrorCode::InvalidSyntax, err_off, "bad default literal") : false;
                info.has_default = true;
            }
            elem_map.try_emplace(std::string(aname), std::move(info));
        }
    }
    bool parse_generic_markup_decl(std::string_view s, size_t& p, bool from_pe, size_t err_off) {
        const bool is_elem = s.substr(p).starts_with("<!ELEMENT");
        const bool is_not  = !is_elem && s.substr(p).starts_with("<!NOTATION");
        p += 9u;
        if ((!is_elem && !is_not) || !dtd_req_ws(s, p) || read_name(s, p).empty() || p >= s.size() || !xml_space(s[p]))
            return fail(ErrorCode::InvalidSyntax, err_off, "invalid DTD declaration");
        if (is_not) {
            dtd_skip_ws(s, p); bool ext_ok = false;
            if (!skip_external_id(s, p, true, ext_ok) || !ext_ok) return fail(ErrorCode::InvalidSyntax, err_off, "bad NOTATION");
            dtd_skip_ws(s, p);
            return (p < s.size() && s[p] == '>') ? (++p, true) : fail(ErrorCode::InvalidSyntax, err_off, "unclosed NOTATION");
        }
        int paren = 0; char q = 0;
        while (p < s.size()) {
            const char c = s[p++];
            if (q) { if (c == q) q = 0; }
            else if (c == '"' || c == '\'') q = c;
            else if (!from_pe && c == '%') return fail(ErrorCode::InvalidSyntax, err_off, "PE inside <!ELEMENT>");
            else if (c == '(') ++paren;
            else if (c == ')' && --paren < 0) return fail(ErrorCode::InvalidSyntax, err_off, "unmatched ')'");
            else if (c == '>' && paren == 0) return true;
        }
        return fail(ErrorCode::UnexpectedEof, err_off, "unterminated <!ELEMENT>");
    }
    bool parse_dtd_subset(std::string_view sub, bool from_pe, size_t err_off, size_t pe_depth) {
        if (pe_depth > 64u) return fail(ErrorCode::InvalidSyntax, err_off, "PE recursion limit exceeded");
        for (size_t p = 0; p < sub.size();) {
            dtd_skip_ws(sub, p);
            if (p >= sub.size()) break;
            if (sub[p] == '%') {
                size_t next = 0;
                const std::string_view pn = read_ref_name(sub, p, next);
                if (pn.empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid PE ref");
                auto it = param_entities_.find(pn);
                if (it == param_entities_.end()) {
                    if (has_external_subset_ && !standalone_yes_) { p = next; continue; }
                    return fail(ErrorCode::InvalidSyntax, err_off, "undeclared PE");
                }
                if (it->second.external) { has_external_subset_ = true; p = next; continue; }
                std::string key(pn);
                if (!active_pes_.insert(key).second || !charge(it->second.value.size() + 8u, err_off))
                    return fail(ErrorCode::InvalidSyntax, err_off, "recursive or excessive PE");
                const std::string val_copy = it->second.value;
                const bool ok = parse_dtd_subset(val_copy, true, err_off, pe_depth + 1u);
                active_pes_.erase(key);
                if (!ok) return false;
                p = next; continue;
            }
            const int mr = try_consume_misc(sub, p, 0u, false);
            if (mr < 0) return false;
            if (mr > 0) continue;
            if (sub.substr(p).starts_with("<!ENTITY")) { if (!parse_entity_decl(sub, p, from_pe, err_off)) return false; }
            else if (sub.substr(p).starts_with("<!ATTLIST")) { if (!parse_attlist_decl(sub, p, from_pe, err_off)) return false; }
            else if (sub.substr(p).starts_with("<!ELEMENT") || sub.substr(p).starts_with("<!NOTATION")) {
                if (!parse_generic_markup_decl(sub, p, from_pe, err_off)) return false;
            } else if (from_pe && sub.substr(p).starts_with("<![")) {
                p += 3u; dtd_skip_ws(sub, p);
                const bool inc = sub.substr(p).starts_with("INCLUDE");
                const bool ign = !inc && sub.substr(p).starts_with("IGNORE");
                if (!inc && !ign) return fail(ErrorCode::InvalidSyntax, err_off, "bad conditional section");
                p += inc ? 7u : 6u; dtd_skip_ws(sub, p);
                if (p >= sub.size() || sub[p++] != '[') return fail(ErrorCode::InvalidSyntax, err_off, "expected '['");
                if (inc) {
                    const size_t close = sub.rfind("]]>");
                    if (close == std::string_view::npos || close < p ||
                        !parse_dtd_subset(sub.substr(p, close - p), true, err_off, pe_depth + 1u))
                        return err_.code == ErrorCode::Ok ? fail(ErrorCode::InvalidSyntax, err_off, "unclosed INCLUDE") : false;
                    p = close + 3u;
                } else {
                    int d = 1;
                    while (p + 2u < sub.size() && d > 0) {
                        if (sub.substr(p, 3u) == "<![") { ++d; p += 3u; }
                        else if (sub.substr(p, 3u) == "]]>") { --d; p += 3u; }
                        else ++p;
                    }
                    if (d != 0) return fail(ErrorCode::InvalidSyntax, err_off, "unclosed IGNORE");
                }
            } else return fail(ErrorCode::InvalidSyntax, err_off, "malformed DTD declaration");
        }
        return true;
    }
    bool parse_doctype(std::string_view s, size_t& pos) {
        const size_t st = pos; pos += 9u;
        if (!dtd_req_ws(s, pos) || read_name(s, pos).empty()) return fail(ErrorCode::InvalidSyntax, st, "invalid DOCTYPE");
        dtd_skip_ws(s, pos); bool ext = false;
        if (!skip_external_id(s, pos, false, ext)) return fail(ErrorCode::InvalidSyntax, pos, "invalid ExternalID");
        dtd_skip_ws(s, pos);
        if (pos < s.size() && s[pos] == '[') {
            const size_t sub_st = ++pos; char q = 0; int ib = 0;
            while (pos < s.size()) {
                if (!q && (s.substr(pos).starts_with("<!--") || s.substr(pos).starts_with("<?"))) {
                    const bool is_c = (s[pos + 1u] == '!');
                    const size_t ce = s.find(is_c ? "-->" : "?>", pos + (is_c ? 4u : 2u));
                    if (ce == std::string_view::npos)
                        return fail(is_c ? ErrorCode::UnclosedComment : ErrorCode::UnexpectedEof, pos, "unterminated misc");
                    pos = ce + (is_c ? 3u : 2u); continue;
                }
                const char c = s[pos];
                if (q) { if (c == q) q = 0; }
                else if (c == '"' || c == '\'') q = c;
                else if (c == '[') ++ib;
                else if (c == ']') { if (ib == 0) break; --ib; }
                ++pos;
            }
            if (pos >= s.size() || s[pos] != ']') return fail(ErrorCode::UnexpectedEof, st, "unclosed '[' in DOCTYPE");
            const std::string_view isub = s.substr(sub_st, pos++ - sub_st);
            if (!parse_dtd_subset(isub, false, sub_st, 0u)) return false;
            dtd_skip_ws(s, pos);
        }
        return (pos < s.size() && s[pos] == '>') ? (++pos, true) : fail(ErrorCode::InvalidSyntax, pos, "expected '>'");
    }
    bool expand_attribute_value(std::string_view raw, bool non_cdata, std::string& out, size_t err_off, size_t depth = 0) {
        if (depth > 64u) return fail(ErrorCode::InvalidSyntax, err_off, "entity recursion depth exceeded");
        if (depth == 0) out.clear();
        for (size_t i = 0; i < raw.size();) {
            const char c = raw[i];
            if (c == '<') return fail(ErrorCode::InvalidSyntax, err_off, "literal '<' forbidden in attribute");
            if (c == '&') {
                if (i + 1u < raw.size() && raw[i + 1u] == '#') {
                    if (!decode_char_ref(raw, i, out, true, err_off)) return false;
                    continue;
                }
                if (raw.find(';', i + 1u) == std::string_view::npos) return fail(ErrorCode::InvalidEscape, err_off, "unterminated '&'");
                size_t next = 0;
                const std::string_view en = read_ref_name(raw, i, next);
                if (en.empty()) return fail(ErrorCode::InvalidSyntax, err_off, "invalid entity");
                if (decode_builtin_entity(en, out)) { i = next; continue; }
                auto it = general_entities_.find(en);
                if (it == general_entities_.end() || it->second.external || it->second.unparsed)
                    return fail(ErrorCode::InvalidSyntax, err_off, "undeclared/external entity in attribute");
                std::string key(en);
                if (!active_ges_.insert(key).second || !charge(it->second.value.size() + 4u, err_off))
                    return fail(ErrorCode::InvalidSyntax, err_off, "recursive entity");
                const bool ok = expand_attribute_value(it->second.value, false, out, err_off, depth + 1u);
                active_ges_.erase(key);
                if (!ok) return false;
                i = next; continue;
            }
            if (c == '\r') {
                if (depth == 0 && i + 1u < raw.size() && raw[i + 1u] == '\n') ++i;
                out.push_back(' ');
            } else out.push_back((c == '\n' || c == '\t') ? ' ' : c);
            ++i;
        }
        if (depth == 0 && non_cdata) {
            std::string col; col.reserve(out.size()); bool in_sp = true;
            for (char ch : out) {
                if (ch != ' ') { col.push_back(ch); in_sp = false; }
                else if (!in_sp) { col.push_back(' '); in_sp = true; }
            }
            if (!col.empty() && col.back() == ' ') col.pop_back();
            out = std::move(col);
        }
        return true;
    }
    struct PendingText {
        std::string_view borrowed{};
        std::string owned{};
        bool has_borrowed = false, in_arena = false;
        bool empty() const noexcept { return !has_borrowed && owned.empty(); }
        void clear() noexcept { borrowed = {}; owned.clear(); has_borrowed = in_arena = false; }
        std::string& materialize() {
            if (has_borrowed && !in_arena) { owned.assign(borrowed); borrowed = {}; has_borrowed = false; }
            in_arena = true;
            return owned;
        }
    };
    void flush_text(uint32_t parent, PendingText& pt) {
        if (pt.empty()) return;
        if (tape_) {
            const std::string_view sv = (!pt.in_arena && pt.has_borrowed) ? pt.borrowed : std::string_view(pt.owned);
            if (opts_.preserve_whitespace || sv.find_first_not_of(" \t\r\n") != std::string_view::npos) {
                const bool arena = pt.in_arena || !pt.has_borrowed;
                const uint32_t voff = arena ? tape_->arena().append(sv) : static_cast<uint32_t>(sv.data() - src_.data());
                tape_->emit_leaf(NodeKind::Text, parent, 0, 0, false, voff, static_cast<uint32_t>(sv.size()), arena);
            }
        }
        pt.clear();
    }
    bool parse_content_fragment(std::string_view s, size_t& pos, uint32_t parent, uint32_t depth,
                                PendingText& pt, bool in_entity) {
        const bool from_src = (!in_entity && s.data() >= src_.data() && s.data() + s.size() <= src_.data() + src_.size());
        while (pos < s.size()) {
            if (s[pos] != '<' && s[pos] != '&') {
                const size_t st = pos;
                while (pos < s.size() && s[pos] != '<' && s[pos] != '&') ++pos;
                const std::string_view span = s.substr(st, pos - st);
                if (opts_.strict_xml && span.find("]]>") != std::string_view::npos)
                    return fail(ErrorCode::InvalidSyntax, st, "']]>' forbidden in text");
                if (tape_) {
                    if (from_src && pt.empty() && span.find('\r') == std::string_view::npos) {
                        pt.borrowed = span; pt.has_borrowed = true; pt.in_arena = false;
                    } else pt.materialize().append(normalize_eol(span));
                }
                continue;
            }
            if (s[pos] == '&') {
                std::string dummy;
                auto& dst = tape_ ? pt.materialize() : dummy;
                if (pos + 1u < s.size() && s[pos + 1u] == '#') {
                    if (!decode_char_ref(s, pos, dst, opts_.strict_xml, pos)) return false;
                    continue;
                }
                if (s.find(';', pos + 1u) == std::string_view::npos) return fail(ErrorCode::InvalidEscape, pos, "unterminated '&'");
                size_t next = 0;
                const std::string_view en = read_ref_name(s, pos, next);
                if (en.empty()) return fail(ErrorCode::InvalidSyntax, pos, "invalid entity");
                if (decode_builtin_entity(en, dst)) { pos = next; continue; }
                auto it = general_entities_.find(en);
                if (it == general_entities_.end()) {
                    if (has_external_subset_ && !standalone_yes_) { pos = next; continue; }
                    return fail(ErrorCode::InvalidSyntax, pos, "undeclared general entity");
                }
                if (it->second.unparsed) return fail(ErrorCode::InvalidSyntax, pos, "unparsed entity forbidden");
                if (it->second.external) { pos = next; continue; }
                std::string key(en);
                if (!active_ges_.insert(key).second || !charge(it->second.value.size() + 8u, pos))
                    return fail(ErrorCode::InvalidSyntax, pos, "recursive entity");
                size_t sp = 0;
                const bool ok = parse_content_fragment(it->second.value, sp, parent, depth, pt, true);
                active_ges_.erase(key);
                if (!ok || sp != it->second.value.size())
                    return err_.code == ErrorCode::Ok ? fail(ErrorCode::InvalidSyntax, pos, "unbalanced entity") : false;
                pos = next; continue;
            }
            if (pos + 1u < s.size() && s[pos + 1u] == '/')
                return in_entity ? fail(ErrorCode::MismatchedTag, pos, "closing tag in entity") : true;
            flush_text(parent, pt);
            const int mr = try_consume_misc(s, pos, parent, tape_ != nullptr);
            if (mr < 0) return false;
            if (mr > 0) continue;
            if (s.substr(pos).starts_with("<![CDATA[")) {
                const size_t ce = s.find("]]>", pos + 9u);
                if (ce == std::string_view::npos) return fail(ErrorCode::UnclosedCData, pos, "unterminated CDATA");
                if (tape_) {
                    const std::string_view rcd = s.substr(pos + 9u, ce - (pos + 9u));
                    const bool zero_cp = (from_src && rcd.find('\r') == std::string_view::npos);
                    const std::string norm = zero_cp ? std::string{} : normalize_eol(rcd);
                    const std::string_view vsv = zero_cp ? rcd : std::string_view(norm);
                    const uint32_t voff = zero_cp ? static_cast<uint32_t>(rcd.data() - src_.data()) : tape_->arena().append(vsv);
                    tape_->emit_leaf(NodeKind::CData, parent, 0, 0, false, voff, static_cast<uint32_t>(vsv.size()), !zero_cp);
                }
                pos = ce + 3u;
            } else if (pos + 1u < s.size() && s[pos + 1u] == '!') {
                return fail(ErrorCode::InvalidSyntax, pos, "unexpected '<!'");
            } else if (!parse_element_tree(s, pos, parent, depth)) return false;
        }
        return true;
    }
    bool parse_element_tree(std::string_view s, size_t& pos, uint32_t parent, uint32_t depth) {
        if (depth >= opts_.max_depth) return fail(ErrorCode::DepthLimitExceeded, pos, "XML depth exceeded");
        const size_t lt = pos++;
        const std::string_view tag_name = read_name(s, pos);
        if (tag_name.empty() || !charge(tag_name.size() + sizeof(TapeNode), lt))
            return err_.code == ErrorCode::Ok ? fail(ErrorCode::InvalidSyntax, lt, "invalid element name") : false;
        const auto eit = attlists_.find(tag_name);
        const auto* eattrs = (eit != attlists_.end()) ? &eit->second : nullptr;
        std::vector<std::pair<std::string, std::string>> attrs;
        while (pos < s.size()) {
            const size_t ws = pos; dtd_skip_ws(s, pos);
            if (pos >= s.size()) return fail(ErrorCode::UnclosedTag, lt, "unclosed start tag");
            if (s[pos] == '>' || (s[pos] == '/' && pos + 1u < s.size() && s[pos + 1u] == '>')) break;
            if (pos == ws) return fail(ErrorCode::InvalidSyntax, pos, "missing whitespace between attributes");
            const std::string_view an = read_name(s, pos);
            if (an.empty()) return fail(ErrorCode::InvalidSyntax, pos, "invalid attribute name");
            for (const auto& [ex, _] : attrs)
                if (ex == an) return fail(ErrorCode::InvalidSyntax, pos, "duplicate attribute");
            dtd_skip_ws(s, pos);
            if (pos >= s.size() || s[pos++] != '=') return fail(ErrorCode::InvalidSyntax, pos, "expected '='");
            dtd_skip_ws(s, pos);
            std::string_view rv;
            if (!parse_quoted_literal(s, pos, rv)) return fail(ErrorCode::InvalidSyntax, pos, "expected quoted attribute");
            bool non_cd = false;
            if (eattrs) {
                auto ait = eattrs->find(an);
                if (ait != eattrs->end()) non_cd = ait->second.non_cdata;
            }
            std::string nv;
            if (!expand_attribute_value(rv, non_cd, nv, pos)) return false;
            attrs.emplace_back(std::string(an), std::move(nv));
        }
        if (eattrs && tape_) {
            for (const auto& [dn, di] : *eattrs) {
                if (di.has_default && std::none_of(attrs.begin(), attrs.end(), [&](const auto& kv) { return kv.first == dn; }))
                    attrs.emplace_back(dn, di.default_val);
            }
        }
        const bool self_close = (s[pos] == '/');
        pos += self_close ? 2u : 1u;
        uint32_t eidx = 0u;
        if (tape_) {
            const bool k_in_src = (tag_name.data() >= src_.data() && tag_name.data() + tag_name.size() <= src_.data() + src_.size());
            const uint32_t k_off = k_in_src ? static_cast<uint32_t>(tag_name.data() - src_.data()) : tape_->arena().append(tag_name);
            uint32_t ab_off = 0;
            const bool has_attrs = !attrs.empty();
            if (has_attrs) {
                const auto cnt = static_cast<uint32_t>(attrs.size());
                size_t tot = 4u;
                for (const auto& [k, v] : attrs) tot += 8u + k.size() + v.size();
                if (!charge(tot, lt)) return false;
                char* cur = tape_->arena().alloc_raw(tot, ab_off);
                std::memcpy(cur, &cnt, 4u); cur += 4u;
                for (const auto& [k, v] : attrs) {
                    const auto kl = static_cast<uint32_t>(k.size()), vl = static_cast<uint32_t>(v.size());
                    std::memcpy(cur, &kl, 4u); std::memcpy(cur + 4u, &vl, 4u);
                    std::memcpy(cur + 8u, k.data(), kl); std::memcpy(cur + 8u + kl, v.data(), vl);
                    cur += 8u + kl + vl;
                }
            }
            eidx = tape_->open_container(NodeKind::Element, parent, k_off, static_cast<uint32_t>(tag_name.size()),
                                         !k_in_src, has_attrs, 0u, has_attrs, ab_off);
        }
        if (self_close) { if (tape_) tape_->close_container(eidx); return true; }
        PendingText pt;
        if (!parse_content_fragment(s, pos, eidx, depth + 1u, pt, false)) return false;
        flush_text(eidx, pt);
        if (pos + 2u >= s.size() || s[pos] != '<' || s[pos + 1u] != '/')
            return fail(ErrorCode::UnclosedTag, pos, "unclosed XML element at EOF");
        const size_t clt = pos; pos += 2u;
        const std::string_view cn = read_name(s, pos);
        dtd_skip_ws(s, pos);
        if (cn != tag_name || pos >= s.size() || s[pos] != '>')
            return fail((cn.empty() || pos >= s.size() || s[pos] != '>') ? ErrorCode::InvalidSyntax : ErrorCode::MismatchedTag,
                        clt, "mismatched or malformed closing tag");
        ++pos;
        if (tape_) tape_->close_container(eidx);
        return true;
    }

    TapeBuilder* tape_ = nullptr;
    const ParseOptions& opts_;
    size_t budget_;
    std::string_view src_;
    bool standalone_yes_ = false, has_external_subset_ = false;
    DtdStrMap<EntityDef> param_entities_{};
    DtdStrMap<EntityDef> general_entities_{};
    DtdStrMap<DtdStrMap<AttrDefInfo>> attlists_{};
    DtdStrSet active_pes_{};
    DtdStrSet active_ges_{};
    Error err_{ErrorCode::Ok, 0, {}};
};

[[nodiscard]] bool has_binary_xml_bom_or_interleave(std::string_view raw_input) noexcept {
    if (raw_input.size() < 2u) return false;
    const auto b0 = static_cast<uint8_t>(raw_input[0]), b1 = static_cast<uint8_t>(raw_input[1]);
    return (b0 == 0xFFu && b1 == 0xFEu) || (b0 == 0xFEu && b1 == 0xFFu) ||
           (b0 == 0x3Cu && b1 == 0x00u) || (b0 == 0x00u && b1 == 0x3Cu) || (b0 == 0x00u && b1 == 0x00u);
}

} // namespace

Result<void> parse_xml_dtd_integrated(Document& doc, std::string_view raw_input, const ParseOptions& opts) {
    std::string transcoded;
    std::string_view active_view;
    if (auto enc_res = normalize_xml_encoding(raw_input, transcoded, active_view); !enc_res) return enc_res.error();
    if (!transcoded.empty()) {
        doc.attach_owned_input(std::move(transcoded));
        active_view = doc.raw_input();
    }
    const size_t bom_off = flexser::detail::strip_utf8_bom(active_view);
    TapeBuilder tb(doc, Format::Xml, active_view.data(), active_view.size(), (active_view.size() / 24u) + 32u);
    IntegratedDtdProcessor proc(&tb, opts, raw_input.size());
    return proc.parse_document(active_view, bom_off);
}
Result<void> validate_markup_hwy(std::string_view raw_input, const ParseOptions& opts, Format fmt) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    auto validate_dtd = [&]() -> Result<void> {
        if (fmt != Format::Xml) return Error{ErrorCode::InvalidSyntax, 0, "unsupported markup prologue or DTD"};
        std::string transcoded;
        std::string_view active_view;
        if (auto enc_res = normalize_xml_encoding(raw_input, transcoded, active_view); !enc_res) return enc_res.error();
        const size_t bom_off = flexser::detail::strip_utf8_bom(active_view);
        IntegratedDtdProcessor proc(nullptr, opts, raw_input.size());
        return proc.parse_document(active_view, bom_off);
    };
    if (has_binary_xml_bom_or_interleave(raw_input)) [[unlikely]] return validate_dtd();

    std::string_view sv = raw_input;
    const size_t bom_off = flexser::detail::strip_utf8_bom(sv);
    if (opts.strict_xml && sv.starts_with("<?xml") && sv.size() > 5u && (xml_space(sv[5]) || sv[5] == '?')) {
        const std::string_view enc = sniff_xml_decl_encoding(sv);
        if (!enc.empty()) {
            if (!valid_enc_name(enc)) return Error{ErrorCode::InvalidSyntax, bom_off, "invalid XML encoding name"};
            if (bom_off > 0 && !ascii_ieq(enc, "utf-8"))
                return Error{ErrorCode::InvalidSyntax, bom_off, "XML encoding conflicts with UTF-8 BOM"};
            if (!ascii_ieq(enc, "utf-8")) [[unlikely]] return validate_dtd();
        }
    }

    const char* const buf = sv.data();
    const size_t len = sv.size();
    const char* const buf_end = buf + len;
    flexser::detail::SmallStack<OpenElemFrame, 128> stack;
    StringArena scratch;
    size_t pos = 0;
    bool saw_root = false;
    Error err{};

    while (pos < len) {
        size_t lt = pos;
        if (buf[lt] != '<') {
            const TextScanFlags tf = scan_xml_text_fused(buf, pos, len, opts.strict_xml);
            lt = tf.lt_pos;
            if (!stack.empty()) {
                if (tf.has_bad_ctrl) return Error{ErrorCode::InvalidSyntax, bom_off + pos, "forbidden control character in XML text"};
                const std::string_view text(buf + pos, lt - pos);
                if (tf.has_rbracket && opts.strict_xml && text.find("]]>") != std::string_view::npos)
                    return Error{ErrorCode::InvalidSyntax, bom_off + pos, "']]>' is forbidden in XML character data"};
                if (tf.has_non_ascii && !validate_non_ascii_span(text, pos, opts, err)) { err.offset += bom_off; return err; }
                if (tf.has_amp_or_cr) {
                    scratch.clear();
                    uint32_t aoff = 0;
                    char* dst = scratch.alloc_raw(lt - pos + 4u, aoff);
                    size_t ulen = 0;
                    if (!unescape_xml_span(buf + pos, lt - pos, dst, ulen, opts.strict_xml))
                        return Error{ErrorCode::InvalidEscape, bom_off + pos, "invalid XML entity or character reference"};
                }
            } else if (opts.strict_xml) {
                if (tf.has_bad_ctrl) return Error{ErrorCode::InvalidSyntax, bom_off + pos, "forbidden control byte outside root"};
                size_t ws = pos;
                while (ws < lt && xml_space(buf[ws])) ++ws;
                if (ws < lt) return Error{ErrorCode::InvalidSyntax, bom_off + ws, "text outside the XML root"};
            }
            if (lt == len) break;
        }
        if (lt + 1u < len && buf[lt + 1u] == '!' && opts.strict_xml && sv.substr(lt).starts_with("<!DOCTYPE")) [[unlikely]] {
            if (saw_root) return Error{ErrorCode::InvalidSyntax, bom_off + lt, "DOCTYPE after root element"};
            return validate_dtd();
        }
        LexedMarkup tok;
        if (!lex_xml_construct(buf, len, lt, opts, tok, err) || (opts.strict_xml && tok.doctype && saw_root)) {
            if (opts.strict_xml && tok.doctype && saw_root)
                return Error{ErrorCode::InvalidSyntax, bom_off + lt, "DOCTYPE after root element"};
            err.offset += bom_off; return err;
        }
        if (tok.has_non_ascii && !validate_non_ascii_span(std::string_view(buf + lt, tok.next_pos - lt), lt, opts, err)) {
            err.offset += bom_off; return err;
        }
        if (tok.kind == EventKind::EmptyElement || tok.kind == EventKind::StartElement) {
            if (opts.strict_xml && stack.empty() && saw_root)
                return Error{ErrorCode::InvalidSyntax, bom_off + lt, "multiple root elements in XML document"};
            if (stack.size() >= opts.max_depth)
                return Error{ErrorCode::DepthLimitExceeded, bom_off + lt, "XML element nesting exceeds max_depth"};
            if (tok.has_attrs && tok.has_amp_cr) {
                scratch.clear();
                uint32_t a_off = 0;
                if (!pack_escaped_attrs_to_arena(scratch, buf + tok.span_off, tok.span_len, opts.strict_xml, a_off))
                    return Error{ErrorCode::InvalidSyntax, bom_off + tok.span_off, "invalidly escaped XML attribute"};
            }
            saw_root = true;
            if (tok.kind == EventKind::StartElement) {
                const uint64_t w0 = flexser::detail::pack_first8_fast(buf + tok.name_off, tok.name_len, buf_end);
                (void)stack.push_checked(OpenElemFrame{0u, static_cast<uint32_t>(tok.name_off),
                                                       static_cast<uint32_t>(tok.name_len), w0}, opts.max_depth + 1u);
            }
        } else if (tok.kind == EventKind::EndElement) {
            if (stack.empty()) return Error{ErrorCode::MismatchedTag, bom_off + lt, "closing tag without matching open element"};
            const OpenElemFrame top = stack.pop();
            const uint64_t cw0 = flexser::detail::pack_first8_fast(buf + tok.name_off, tok.name_len, buf_end);
            if (tok.name_len != top.name_len || cw0 != top.name_w0 ||
                (tok.name_len > 8u && std::memcmp(buf + tok.name_off + 8u, buf + top.name_off + 8u, tok.name_len - 8u) != 0))
                return Error{ErrorCode::MismatchedTag, bom_off + lt, "closing tag name does not match open element"};
        } else if (tok.kind == EventKind::CData && stack.empty() && opts.strict_xml) {
            return Error{ErrorCode::InvalidSyntax, bom_off + lt, "CDATA outside root element"};
        }
        pos = tok.next_pos;
    }
    if (!stack.empty()) return Error{ErrorCode::UnclosedTag, bom_off + len, "unclosed XML element at EOF"};
    if (opts.strict_xml && !saw_root) return Error{ErrorCode::InvalidSyntax, bom_off, "empty XML document (no root element)"};
    return {};
}

bool DirectMarkupStream::open_root(
    std::string_view raw_input, const ParseOptions& opts,
    DirectElemToken& out_root, bool& out_needs_dtd_fallback, Error& err) {
    out_needs_dtd_fallback = false;
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return false;
    if (has_binary_xml_bom_or_interleave(raw_input)) { out_needs_dtd_fallback = true; return false; }

    opts_ = opts;
    std::string_view sv = raw_input;
    bom_off_ = flexser::detail::strip_utf8_bom(sv);
    buf_ = sv.data(); len_ = sv.size(); pos_ = 0; depth_ = 0; has_peek_ = false;
    arena_.clear();

    if (opts.strict_xml && sv.starts_with("<?xml") && sv.size() > 5u && (xml_space(sv[5]) || sv[5] == '?')) {
        const std::string_view enc = sniff_xml_decl_encoding(sv);
        if (!enc.empty()) {
            if (!valid_enc_name(enc)) { err = Error{ErrorCode::InvalidSyntax, bom_off_, "invalid XML encoding name"}; return false; }
            if (bom_off_ > 0 && !ascii_ieq(enc, "utf-8")) {
                err = Error{ErrorCode::InvalidSyntax, bom_off_, "XML encoding conflicts with UTF-8 BOM"}; return false;
            }
            if (!ascii_ieq(enc, "utf-8")) { out_needs_dtd_fallback = true; return false; }
        }
    }

    while (pos_ < len_) {
        size_t lt = pos_;
        if (buf_[lt] != '<') {
            const TextScanFlags tf = scan_xml_text_fused(buf_, pos_, len_, opts_.strict_xml);
            lt = tf.lt_pos;
            if (opts_.strict_xml) {
                if (tf.has_bad_ctrl) { err = Error{ErrorCode::InvalidSyntax, bom_off_ + pos_, "forbidden control byte outside root"}; return false; }
                size_t ws = pos_;
                while (ws < lt && xml_space(buf_[ws])) ++ws;
                if (ws < lt) { err = Error{ErrorCode::InvalidSyntax, bom_off_ + ws, "text outside the XML root"}; return false; }
            }
            if (lt == len_) break;
        }
        if (lt + 1u < len_ && buf_[lt + 1u] == '!' && opts_.strict_xml && sv.substr(lt).starts_with("<!DOCTYPE")) {
            out_needs_dtd_fallback = true; return false;
        }
        LexedMarkup tok{};
        if (!lex_xml_construct(buf_, len_, lt, opts_, tok, err)) { err.offset += bom_off_; return false; }
        if (tok.has_non_ascii && !validate_non_ascii_span(std::string_view(buf_ + lt, tok.next_pos - lt), lt, opts_, err)) {
            err.offset += bom_off_; return false;
        }
        pos_ = tok.next_pos;
        if (tok.kind == EventKind::StartElement || tok.kind == EventKind::EmptyElement) {
            AttributeRange ar{};
            const bool arena_attrs = tok.has_attrs && tok.has_amp_cr;
            if (tok.has_attrs) {
                if (arena_attrs) {
                    uint32_t boff = 0;
                    if (!pack_escaped_attrs_to_arena(arena_, buf_ + tok.span_off, tok.span_len, opts_.strict_xml, boff)) {
                        err = Error{ErrorCode::InvalidSyntax, bom_off_ + tok.span_off, "invalidly escaped XML attribute"};
                        return false;
                    }
                    ar = AttributeRange(arena_.base(), boff);
                } else ar = AttributeRange(std::string_view(buf_ + tok.span_off, tok.span_len));
            }
            const bool sc = (tok.kind == EventKind::EmptyElement);
            depth_ = sc ? 0u : 1u;
            out_root = DirectElemToken{std::string_view(buf_ + tok.name_off, tok.name_len), ar, bom_off_ + lt, sc, arena_attrs, tok.has_attrs};
            return true;
        }
        if (tok.kind == EventKind::EndElement) {
            err = Error{ErrorCode::MismatchedTag, bom_off_ + lt, "closing tag before root element"}; return false;
        }
        if (tok.kind == EventKind::CData && opts_.strict_xml) {
            err = Error{ErrorCode::InvalidSyntax, bom_off_ + lt, "CDATA outside root element"}; return false;
        }
    }
    err = Error{ErrorCode::InvalidSyntax, bom_off_, "empty XML document (no root element)"};
    return false;
}

DirectChildStep DirectMarkupStream::next_child(std::string_view open_elem_name) {
    if (has_peek_) { has_peek_ = false; return peek_; }
    auto fail_step = [&](ErrorCode c, size_t off, const char* msg) noexcept -> DirectChildStep {
        err_ = Error{c, bom_off_ + off, msg};
        return DirectChildStep{DirectChildStep::Kind::Error};
    };
    while (pos_ < len_) {
        size_t lt = pos_;
        if (buf_[lt] != '<') {
            if (!opts_.preserve_whitespace && (buf_[lt] == ' ' || buf_[lt] == '\n' || buf_[lt] == '\t')) {
                size_t p_ws = lt + 1u;
                while (p_ws + 8u <= len_ && flexser::detail::load_u64_le(buf_ + p_ws) == 0x2020202020202020ULL) p_ws += 8u;
                while (p_ws < len_ && (buf_[p_ws] == ' ' || buf_[p_ws] == '\n' || buf_[p_ws] == '\t')) ++p_ws;
                if (p_ws < len_ && buf_[p_ws] == '<') { pos_ = p_ws; continue; }
            }
            const TextScanFlags tf = scan_xml_text_fused(buf_, pos_, len_, opts_.strict_xml);
            lt = tf.lt_pos;
            if (tf.has_bad_ctrl) return fail_step(ErrorCode::InvalidSyntax, pos_, "forbidden control character in XML text");
            const std::string_view text(buf_ + pos_, lt - pos_);
            if (tf.has_rbracket && opts_.strict_xml && text.find("]]>") != std::string_view::npos)
                return fail_step(ErrorCode::InvalidSyntax, pos_, "']]>' is forbidden in XML character data");
            if (tf.has_non_ascii && !validate_non_ascii_span(text, pos_, opts_, err_)) {
                err_.offset += bom_off_; return DirectChildStep{DirectChildStep::Kind::Error};
            }
            size_t ws = pos_;
            if (!opts_.preserve_whitespace) {
                while (ws < lt && static_cast<uint8_t>(buf_[ws]) <= 0x20u) ++ws;
            }
            const size_t text_off = pos_;
            pos_ = lt;
            if (ws < lt) {
                const size_t tlen = lt - text_off;
                if (!tf.has_amp_or_cr)
                    return DirectChildStep{DirectChildStep::Kind::Text, {}, std::string_view(buf_ + text_off, tlen), bom_off_ + text_off, false};
                uint32_t aoff = 0;
                char* dst = arena_.alloc_raw(tlen + 4u, aoff);
                size_t ulen = 0;
                if (!unescape_xml_span(buf_ + text_off, tlen, dst, ulen, opts_.strict_xml))
                    return fail_step(ErrorCode::InvalidEscape, text_off, "invalid XML entity or character reference");
                arena_.commit_used(aoff, ulen);
                return DirectChildStep{DirectChildStep::Kind::Text, {}, arena_.view(aoff, static_cast<uint32_t>(ulen)), bom_off_ + text_off, true};
            }
            continue;
        }
        if (lt + 1u < len_ && buf_[lt + 1u] == '!' && opts_.strict_xml && std::string_view(buf_ + lt, len_ - lt).starts_with("<!DOCTYPE"))
            return fail_step(ErrorCode::InvalidSyntax, lt, "DOCTYPE after root element");
        LexedMarkup tok{};
        if (!lex_xml_construct(buf_, len_, lt, opts_, tok, err_, false) || (opts_.strict_xml && tok.doctype)) {
            if (opts_.strict_xml && tok.doctype) return fail_step(ErrorCode::InvalidSyntax, lt, "DOCTYPE after root element");
            err_.offset += bom_off_; return DirectChildStep{DirectChildStep::Kind::Error};
        }
        if (tok.has_non_ascii && !validate_non_ascii_span(std::string_view(buf_ + lt, tok.next_pos - lt), lt, opts_, err_)) {
            err_.offset += bom_off_; return DirectChildStep{DirectChildStep::Kind::Error};
        }
        pos_ = tok.next_pos;
        if (tok.kind == EventKind::StartElement || tok.kind == EventKind::EmptyElement) {
            if (depth_ >= opts_.max_depth) return fail_step(ErrorCode::DepthLimitExceeded, lt, "XML element nesting exceeds max_depth");
            AttributeRange ar{};
            const bool arena_attrs = tok.has_attrs && tok.has_amp_cr;
            if (tok.has_attrs) {
                if (arena_attrs) {
                    uint32_t boff = 0;
                    if (!pack_escaped_attrs_to_arena(arena_, buf_ + tok.span_off, tok.span_len, opts_.strict_xml, boff))
                        return fail_step(ErrorCode::InvalidSyntax, tok.span_off, "invalidly escaped XML attribute");
                    ar = AttributeRange(arena_.base(), boff);
                } else ar = AttributeRange(std::string_view(buf_ + tok.span_off, tok.span_len));
            }
            const bool sc = (tok.kind == EventKind::EmptyElement);
            if (!sc) ++depth_;
            return DirectChildStep{DirectChildStep::Kind::ChildElem,
                                   DirectElemToken{std::string_view(buf_ + tok.name_off, tok.name_len), ar, bom_off_ + lt, sc, arena_attrs, tok.has_attrs}};
        }
        if (tok.kind == EventKind::EndElement) {
            const std::string_view cnm(buf_ + tok.name_off, tok.name_len);
            if (!flexser::detail::fast_eq(cnm, open_elem_name))
                return fail_step(ErrorCode::MismatchedTag, lt, "closing tag name does not match open element");
            --depth_;
            return DirectChildStep{DirectChildStep::Kind::EndElem};
        }
        if (tok.kind == EventKind::CData) {
            const std::string_view raw(buf_ + tok.span_off, tok.span_len);
            if (raw.find('\r') == std::string_view::npos)
                return DirectChildStep{DirectChildStep::Kind::Text, {}, raw, bom_off_ + lt, false};
            uint32_t voff = 0, vsz = 0;
            char* dst = arena_.alloc_raw(raw.size(), voff);
            for (size_t i = 0; i < raw.size(); ++i) {
                dst[vsz++] = raw[i] == '\r' ? '\n' : raw[i];
                if (raw[i] == '\r' && i + 1u < raw.size() && raw[i + 1u] == '\n') ++i;
            }
            arena_.commit_used(voff, vsz);
            return DirectChildStep{DirectChildStep::Kind::Text, {}, arena_.view(voff, vsz), bom_off_ + lt, true};
        }
    }
    return fail_step(ErrorCode::UnclosedTag, len_, "unclosed XML element at EOF");
}

const DirectChildStep& DirectMarkupStream::peek_child(std::string_view open_elem_name) {
    if (!has_peek_) { peek_ = next_child(open_elem_name); has_peek_ = true; }
    return peek_;
}

bool DirectMarkupStream::skip_open_element(const DirectElemToken& elem, Error& err) {
    if (elem.self_closing) return true;
    flexser::detail::SmallStack<std::string_view, 64> open_names;
    (void)open_names.push_checked(elem.name, opts_.max_depth + 2u);
    while (!open_names.empty()) {
        const DirectChildStep step = next_child(open_names.back());
        if (step.kind == DirectChildStep::Kind::Error) { err = err_; return false; }
        if (step.kind == DirectChildStep::Kind::EndElem) open_names.pop();
        else if (step.kind == DirectChildStep::Kind::ChildElem && !step.elem.self_closing) {
            if (!open_names.push_checked(step.elem.name, opts_.max_depth + 2u)) {
                err = Error{ErrorCode::DepthLimitExceeded, step.elem.offset, "XML depth exceeded"}; return false;
            }
        }
    }
    return true;
}

bool DirectMarkupStream::finish_after_root(Error& err) {
    while (pos_ < len_) {
        size_t lt = pos_;
        if (buf_[lt] != '<') {
            const TextScanFlags tf = scan_xml_text_fused(buf_, pos_, len_, opts_.strict_xml);
            lt = tf.lt_pos;
            if (opts_.strict_xml) {
                if (tf.has_bad_ctrl) { err = Error{ErrorCode::InvalidSyntax, bom_off_ + pos_, "forbidden control byte outside root"}; return false; }
                size_t ws = pos_;
                while (ws < lt && xml_space(buf_[ws])) ++ws;
                if (ws < lt) { err = Error{ErrorCode::InvalidSyntax, bom_off_ + ws, "text outside the XML root"}; return false; }
            }
            pos_ = lt;
            if (lt == len_) break;
        }
        if (lt + 1u < len_ && buf_[lt + 1u] == '!' && opts_.strict_xml && std::string_view(buf_ + lt, len_ - lt).starts_with("<!DOCTYPE")) {
            err = Error{ErrorCode::InvalidSyntax, bom_off_ + lt, "DOCTYPE after root element"}; return false;
        }
        LexedMarkup tok{};
        if (!lex_xml_construct(buf_, len_, lt, opts_, tok, err, false) || (opts_.strict_xml && tok.doctype)) {
            if (opts_.strict_xml && tok.doctype) err = Error{ErrorCode::InvalidSyntax, bom_off_ + lt, "DOCTYPE after root element"};
            else err.offset += bom_off_;
            return false;
        }
        if (tok.has_non_ascii && !validate_non_ascii_span(std::string_view(buf_ + lt, tok.next_pos - lt), lt, opts_, err)) {
            err.offset += bom_off_; return false;
        }
        if (tok.kind == EventKind::StartElement || tok.kind == EventKind::EmptyElement) {
            err = Error{ErrorCode::InvalidSyntax, bom_off_ + lt, "multiple root elements in XML document"}; return false;
        }
        if (tok.kind == EventKind::EndElement) {
            err = Error{ErrorCode::MismatchedTag, bom_off_ + lt, "closing tag after root element"}; return false;
        }
        if (tok.kind == EventKind::CData && opts_.strict_xml) {
            err = Error{ErrorCode::InvalidSyntax, bom_off_ + lt, "CDATA outside root element"}; return false;
        }
        pos_ = tok.next_pos;
    }
    return true;
}

} // namespace detail

} // namespace flexser::core::markup
