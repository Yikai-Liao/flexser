// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"

#include <flexser/core/markup_engine.hpp>
#include <flexser/core/escape.hpp>
#include <flexser/core/utf8_dfa.hpp>

#include <array>
#include <bit>
#include <cstring>

namespace flexser::core::markup {
namespace detail {
[[nodiscard]] constexpr bool is_valid_xml_char_ref(uint32_t cp) noexcept {
    return cp == 0x9u || cp == 0xAu || cp == 0xDu ||
           (cp >= 0x20u && cp <= 0xD7FFu) ||
           (cp >= 0xE000u && cp <= 0xFFFDu) ||
           (cp >= 0x10000u && cp <= 0x10FFFFu);
}

[[nodiscard]] FLEXSER_AINLINE bool decode_xml_numeric_ref(
    const char* src, size_t len, size_t& i, char*& out, bool strict) noexcept {
    return escape::decode_numeric_char_ref<is_valid_xml_char_ref>(src, len, i, out, strict);
}

[[nodiscard]] constexpr bool dtd_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] inline bool ascii_ieq(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] + 32) : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] + 32) : b[i];
        if (ca != cb) return false;
    }
    return true;
}

[[nodiscard]] inline bool valid_enc_name(std::string_view enc) noexcept {
    if (enc.empty()) return false;
    const char c0 = enc.front();
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z'))) return false;
    for (size_t i = 1; i < enc.size(); ++i) {
        const char c = enc[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return false;
    }
    return true;
}

[[nodiscard]] inline std::string_view sniff_xml_decl_encoding(std::string_view sv) noexcept {
    if (!sv.starts_with("<?xml") || sv.size() < 7u || !dtd_space(sv[5])) return {};
    const size_t end = sv.find("?>", 5u);
    if (end == std::string_view::npos) return {};
    const std::string_view decl = sv.substr(5u, end - 5u);
    for (size_t pos = decl.find("encoding"); pos != std::string_view::npos; pos = decl.find("encoding", pos + 8u)) {
        if (pos > 0 && dtd_space(decl[pos - 1u])) {
            size_t p = pos + 8u;
            while (p < decl.size() && dtd_space(decl[p])) ++p;
            if (p < decl.size() && decl[p] == '=') {
                ++p;
                while (p < decl.size() && dtd_space(decl[p])) ++p;
                if (p < decl.size() && (decl[p] == '"' || decl[p] == '\'')) {
                    const char q = decl[p++];
                    const size_t close = decl.find(q, p);
                    if (close != std::string_view::npos) return decl.substr(p, close - p);
                }
            }
        }
    }
    return {};
}

bool validate_xml_decl(std::string_view decl_inner, bool& out_standalone_yes) noexcept {
    out_standalone_yes = false;
    size_t p = 0;
    const size_t n = decl_inner.size();
    auto skip_s = [&]() noexcept -> size_t {
        const size_t s = p;
        while (p < n && dtd_space(decl_inner[p])) ++p;
        return p - s;
    };
    auto read_eq_q = [&](std::string_view& val_out) noexcept -> bool {
        while (p < n && dtd_space(decl_inner[p])) ++p;
        if (p >= n || decl_inner[p] != '=') return false;
        ++p;
        while (p < n && dtd_space(decl_inner[p])) ++p;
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

[[nodiscard]] constexpr bool xml_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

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
    const hn::CappedTag<uint8_t, 64> d;
    const hn::RebindToSigned<decltype(d)> di8;
    const size_t N = hn::Lanes(d);

    alignas(16) static constexpr auto kNameLowBits = []() consteval {
        std::array<uint8_t, 16> tab{};
        for (unsigned lo = 0; lo < 16u; ++lo) {
            for (unsigned hi = 0; hi < 8u; ++hi) {
                if (kXmlAsciiNameChar[(hi << 4) | lo]) tab[lo] |= static_cast<uint8_t>(1u << hi);
            }
        }
        return tab;
    }();

    const auto nm_lo    = hn::LoadDup128(d, kNameLowBits.data());
    const auto nm_hi    = hn::Dup128VecFromValues(d, 1,2,4,8,16,32,64,128, 0,0,0,0,0,0,0,0);
    const auto v_0f     = hn::Set(d, 0x0Fu);
    const auto v_zero   = hn::Zero(d);
    const auto v_dq     = hn::Set(d, uint8_t('"'));
    const auto v_gt     = hn::Set(d, uint8_t('>'));
    const auto v_eq     = hn::Set(d, uint8_t('='));
    const auto v_sp     = hn::Set(d, uint8_t(' '));
    const auto v_amp    = hn::Set(d, uint8_t('&'));
    const auto v_lt     = hn::Set(d, uint8_t('<'));
    const auto v_58     = hn::Set(d, uint8_t(58));
    const auto v_i8_32  = hn::Set(di8, int8_t{32});

    const char* const attr_base = ne;
    const size_t avail = static_cast<size_t>(end - attr_base);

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

    for (size_t chunk_off = 0; chunk_off < avail;) {
        const size_t rem = avail - chunk_off;

        // Quoted-Interior Fast Skip (0 mask extractions across 64B inside SVG `d="M 10 20 ..."`)
        if (q_carry != 0 && rem >= 64u) {
            const auto* qptr = reinterpret_cast<const uint8_t*>(attr_base + chunk_off);
            auto q_dq  = hn::MaskFalse(d);
            auto q_haz = hn::MaskFalse(d);
            for (size_t off = 0; off < 64u; off += N) {
                const auto v = hn::LoadU(d, qptr + off);
                q_dq = hn::Or(q_dq, hn::Eq(v, v_dq));
                const auto lt32_hi = hn::RebindMask(d, hn::Lt(hn::BitCast(di8, v), v_i8_32));
                q_haz = hn::Or(q_haz, hn::Or(lt32_hi, hn::Or(hn::Eq(v, v_amp), hn::Eq(v, v_lt))));
            }
            if (hn::AllFalse(d, q_dq)) {
                if (!hn::AllFalse(d, q_haz)) return false;
                chunk_off += 64u;
                continue;
            }
        }

        alignas(64) uint8_t tail_buf[64];
        const uint8_t* ptr = reinterpret_cast<const uint8_t*>(attr_base + chunk_off);
        if (rem < 64u) {
            std::memset(tail_buf, ' ', 64u);
            std::memcpy(tail_buf, attr_base + chunk_off, rem);
            ptr = tail_buf;
        }

        uint64_t dq = 0, gt = 0, eq = 0, sp = 0, nm = 0, nm_nonstart = 0, haz = 0;
        auto any_haz = hn::MaskFalse(d);
        if constexpr (!HWY_HAVE_SCALABLE && hn::MaxLanes(d) == 16) {
            const auto v0 = hn::LoadU(d, ptr + 0);
            const auto v1 = hn::LoadU(d, ptr + 16);
            const auto v2 = hn::LoadU(d, ptr + 32);
            const auto v3 = hn::LoadU(d, ptr + 48);
            auto hmask = [&](auto v) __attribute__((always_inline)) {
                const auto lt32_hi = hn::RebindMask(d, hn::Lt(hn::BitCast(di8, v), v_i8_32));
                return hn::Or(lt32_hi, hn::Or(hn::Eq(v, v_amp), hn::Eq(v, v_lt)));
            };
            any_haz = hn::Or(hn::Or(hmask(v0), hmask(v1)), hn::Or(hmask(v2), hmask(v3)));
            dq = simd::mask_bits_4x16(d, hn::Eq(v0, v_dq), hn::Eq(v1, v_dq), hn::Eq(v2, v_dq), hn::Eq(v3, v_dq));
            gt = simd::mask_bits_4x16(d, hn::Eq(v0, v_gt), hn::Eq(v1, v_gt), hn::Eq(v2, v_gt), hn::Eq(v3, v_gt));
            eq = simd::mask_bits_4x16(d, hn::Eq(v0, v_eq), hn::Eq(v1, v_eq), hn::Eq(v2, v_eq), hn::Eq(v3, v_eq));
            sp = simd::mask_bits_4x16(d, hn::Eq(v0, v_sp), hn::Eq(v1, v_sp), hn::Eq(v2, v_sp), hn::Eq(v3, v_sp));
            auto nm_m = [&](auto v) __attribute__((always_inline)) {
                const auto nv = hn::And(hn::TableLookupBytes(nm_lo, hn::And(v, v_0f)),
                                        hn::TableLookupBytes(nm_hi, hn::ShiftRight<4>(v)));
                return hn::Ne(nv, v_zero);
            };
            nm = simd::mask_bits_4x16(d, nm_m(v0), nm_m(v1), nm_m(v2), nm_m(v3));
            nm_nonstart = simd::mask_bits_4x16(d, hn::Lt(v0, v_58), hn::Lt(v1, v_58), hn::Lt(v2, v_58), hn::Lt(v3, v_58));
        } else {
            for (size_t off = 0; off < 64u; off += N) {
                const auto v = hn::LoadU(d, ptr + off);
                const auto lt32_hi = hn::RebindMask(d, hn::Lt(hn::BitCast(di8, v), v_i8_32));
                any_haz = hn::Or(any_haz, hn::Or(lt32_hi, hn::Or(hn::Eq(v, v_amp), hn::Eq(v, v_lt))));
                dq |= simd::mask_bits_u64(d, hn::Eq(v, v_dq)) << off;
                gt |= simd::mask_bits_u64(d, hn::Eq(v, v_gt)) << off;
                eq |= simd::mask_bits_u64(d, hn::Eq(v, v_eq)) << off;
                sp |= simd::mask_bits_u64(d, hn::Eq(v, v_sp)) << off;
                const auto nm_vec = hn::And(hn::TableLookupBytes(nm_lo, hn::And(v, v_0f)),
                                            hn::TableLookupBytes(nm_hi, hn::ShiftRight<4>(v)));
                nm |= simd::mask_bits_u64(d, hn::Not(hn::Eq(nm_vec, v_zero))) << off;
                nm_nonstart |= simd::mask_bits_u64(d, hn::Lt(v, v_58)) << off;
            }
        }
        if (!hn::AllFalse(d, any_haz)) {
            for (size_t off = 0; off < 64u; off += N) {
                const auto v = hn::LoadU(d, ptr + off);
                const auto lt32_hi = hn::RebindMask(d, hn::Lt(hn::BitCast(di8, v), v_i8_32));
                haz |= simd::mask_bits_u64(d, hn::Or(lt32_hi, hn::Or(hn::Eq(v, v_amp), hn::Eq(v, v_lt)))) << off;
            }
        }

        uint64_t qc_probe = q_carry;
        const uint64_t in_dq_probe = simd::prefix_xor_64_swar(dq, qc_probe);
        const uint64_t unq_probe = ~(in_dq_probe | (dq & ~in_dq_probe));
        const uint64_t rem_mask = (rem >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << rem) - 1ULL);
        const uint64_t unq_gt = gt & unq_probe & rem_mask;

        if (unq_gt == 0) {
            if (rem < 64u || haz != 0) return false;
            q_carry = qc_probe;
            const uint64_t open_q = dq & in_dq_probe;
            const uint64_t close_q = dq & ~in_dq_probe;
            const uint64_t unq_nm = nm & unq_probe;
            const uint64_t unq_eq = eq & unq_probe;
            const uint64_t unq_sp = sp & unq_probe;

            const uint64_t nm_sh = (unq_nm << 1) | prev_nm;
            const uint64_t eq_sh = (unq_eq << 1) | prev_eq;
            const uint64_t cq_sh = (close_q << 1) | prev_close_q;
            const uint64_t nm_starts = unq_nm & ~nm_sh;

            if (((unq_probe & ~(unq_nm | unq_sp | unq_eq)) |
                 (open_q ^ eq_sh) | (unq_eq & ~nm_sh) |
                 (nm_starts & nm_nonstart) | (cq_sh & ~unq_sp)) != 0) {
                return false;
            }

            uint64_t starts = nm_starts, eqs = unq_eq;
            total_nm_starts += static_cast<size_t>(std::popcount(starts));
            total_eqs += static_cast<size_t>(std::popcount(eqs));
            if (!check_bloom_pairs(chunk_off, starts, eqs)) return false;
            if (starts != 0) pending_attr_start = chunk_off + static_cast<size_t>(std::countr_zero(starts));

            prev_nm = unq_nm >> 63;
            prev_eq = unq_eq >> 63;
            prev_close_q = close_q >> 63;
            chunk_off += 64u;
            continue;
        }

        const auto hit = static_cast<size_t>(std::countr_zero(unq_gt));
        const uint64_t before_gt = (hit == 0u) ? 0ULL : ((uint64_t{1} << hit) - 1ULL);
        if ((haz & before_gt) != 0) return false;

        const size_t gt_rel = chunk_off + hit;
        const bool self_close = (gt_rel > 0u && attr_base[gt_rel - 1u] == '/');
        if (self_close && hit == 0u) return false;
        const size_t body_hit = self_close ? (hit - 1u) : hit;
        const uint64_t vmask = (body_hit == 0u) ? 0ULL : ((uint64_t{1} << body_hit) - 1ULL);

        uint64_t qc_end = q_carry;
        const uint64_t in_dq = simd::prefix_xor_64_swar(dq & vmask, qc_end) & vmask;
        if (qc_end != 0) return false;
        const uint64_t open_q = dq & in_dq;
        const uint64_t close_q = (dq & ~in_dq) & vmask;
        const uint64_t unq = ~(in_dq | close_q) & vmask;
        const uint64_t unq_nm = nm & unq;
        const uint64_t unq_eq = eq & unq;
        const uint64_t unq_sp = sp & unq;

        const uint64_t nm_sh = (unq_nm << 1) | prev_nm;
        const uint64_t eq_sh = ((unq_eq << 1) | prev_eq) & vmask;
        const uint64_t cq_sh = ((close_q << 1) | prev_close_q) & vmask;
        const uint64_t nm_starts = unq_nm & ~nm_sh;
        const uint64_t dangling_eq = (body_hit == 0u) ? prev_eq : ((unq_eq >> (body_hit - 1u)) & 1ULL);

        if (((unq & ~(unq_nm | unq_sp | unq_eq)) |
             (open_q ^ eq_sh) | (unq_eq & ~nm_sh) |
             (nm_starts & nm_nonstart) | (cq_sh & ~unq_sp) | dangling_eq) != 0) {
            return false;
        }

        uint64_t starts = nm_starts, eqs = unq_eq;
        total_nm_starts += static_cast<size_t>(std::popcount(starts));
        total_eqs += static_cast<size_t>(std::popcount(eqs));
        if (total_nm_starts != total_eqs) return false;

        if (total_eqs >= 2u) {
            if (!check_bloom_pairs(chunk_off, starts, eqs)) return false;
        }

        const size_t attr_off = static_cast<size_t>(attr_base - buf);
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

[[nodiscard]] HWY_ATTR Result<void> parse_markup_dom_hwy_impl(
    Document& doc, std::string_view raw_input, const ParseOptions& opts,
    Format fmt, PrologueFallbackFn fallback_fn) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;

    if (raw_input.size() >= 2u) {
        const auto b0 = static_cast<uint8_t>(raw_input[0]);
        const auto b1 = static_cast<uint8_t>(raw_input[1]);
        if ((b0 == 0xFFu && b1 == 0xFEu) || (b0 == 0xFEu && b1 == 0xFFu) ||
            (b0 == 0x3Cu && b1 == 0x00u) || (b0 == 0x00u && b1 == 0x3Cu) ||
            (b0 == 0x00u && b1 == 0x00u)) [[unlikely]] {
            if (fallback_fn) return fallback_fn(doc, raw_input, opts, &valid_xml_name, &check_xml_characters);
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
                if (fallback_fn) return fallback_fn(doc, raw_input, opts, &valid_xml_name, &check_xml_characters);
                return Error{ErrorCode::InvalidSyntax, 0, "unsupported markup prologue or DTD"};
            }
        }
    }

    const char* const buf = sv.data();
    const size_t len = sv.size();
    const char* const buf_end = buf + len;

    TapeBuilder tb(doc, fmt, buf, len, (len / 2u) + 8u);
    TapeNode* __restrict out = tb.reserve_raw_batch((len / 2u) + 8u);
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
            if (!opts.preserve_whitespace && xml_space(buf[lt]) && lt + 1u < len && buf[lt + 1u] == '<') [[likely]] {
                ++lt;
            } else {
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
            if (fallback_fn) return fallback_fn(doc, raw_input, opts, &valid_xml_name, &check_xml_characters);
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
    Document& doc, std::string_view raw_input, const ParseOptions& opts,
    Format fmt, PrologueFallbackFn fallback_fn) {
    return parse_markup_dom_hwy_impl(doc, raw_input, opts, fmt, fallback_fn);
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

} // namespace detail

} // namespace flexser::core::markup
