// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/brace_engine.hpp — Parameterized Delimited-Tree Engine (`BraceDialect`)
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions: Safe-zone 64B SWAR quoted-string/key scanning, optimistic
//     type-prior struct & contiguous numeric array decoding (`dialect::fast` with
//     3-strike mismatch deopt), ECMA identifier key lexing, multiline `'''`
//     dedenting, and braceless/newline-separated container framing.
//   - Caller/Format obligations: Supply a `BraceSpec` constexpr trait struct
//     declaring lexical rules (`kTrivia`, `kQuote`, `kNum`) and structural flags
//     (`kAllowTrailingComma`, `kKeyMode`, `kAllowNewlineSep`, etc.).
//   - Failure semantics: Returns `false` and populates `Error{code, byte_offset}`
//     on the first syntax, UTF-8, escape, depth, or type-contract violation.
// ============================================================================

#include "dialect.hpp"
#include "dsl.hpp"
#include "escape.hpp"
#include "facade.hpp"
#include "shape_cache.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::core {

enum class BraceKeyMode : uint8_t {
    DoubleQuotedOnly = 0, // RFC 8259 JSON
    EcmaIdentOrQuoted = 1,// ECMA-51 JSON5 (`"..."`, `'...'`, or identifier)
    HjsonQuoteless    = 2,// Hjson (`"..."`, `'...'`, or quoteless key up to `:`)
};

struct BraceParseOptions {
    bool validate_utf8 = true;
    uint32_t max_depth = 512;
};

namespace brace_detail {

[[nodiscard]] bool skip_strict_brace_subtree(dsl::TextCursor& cur, Error& err) noexcept;
[[nodiscard]] Result<void> validate_strict_brace(std::string_view raw_input, BraceParseOptions opts) noexcept;
[[nodiscard]] Result<void> parse_strict_brace_dom(
    Document& doc, std::string_view raw_input, BraceParseOptions opts, Format fmt);

[[nodiscard]] constexpr bool is_ecma_ident_start(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

[[nodiscard]] constexpr bool is_ecma_ident_cont(char c) noexcept {
    return is_ecma_ident_start(c) || (c >= '0' && c <= '9');
}

[[nodiscard]] inline bool is_unicode_ws_at(const dsl::TextCursor& cur) noexcept {
    const uint8_t b = static_cast<uint8_t>(cur.peek_unchecked());
    if (b == 0xC2u && cur.remaining() >= 2u && static_cast<uint8_t>(cur.ptr()[1]) == 0xA0u) return true;
    if (b == 0xE2u && cur.remaining() >= 3u) {
        const uint8_t b1 = static_cast<uint8_t>(cur.ptr()[1]);
        const uint8_t b2 = static_cast<uint8_t>(cur.ptr()[2]);
        if ((b1 == 0x80u && ((b2 >= 0x80u && b2 <= 0x8Au) || b2 == 0xA8u || b2 == 0xA9u || b2 == 0xAFu)) ||
            (b1 == 0x81u && b2 == 0x9Fu)) return true;
    }
    if (b == 0xE3u && cur.remaining() >= 3u &&
        static_cast<uint8_t>(cur.ptr()[1]) == 0x80u && static_cast<uint8_t>(cur.ptr()[2]) == 0x80u) return true;
    if (b == 0xEFu && cur.remaining() >= 3u &&
        static_cast<uint8_t>(cur.ptr()[1]) == 0xBBu && static_cast<uint8_t>(cur.ptr()[2]) == 0xBFu) return true;
    return false;
}

[[nodiscard]] inline bool scan_ecma_ident_key(
    dsl::TextCursor& cur, dsl::StringToken& out, std::string& scratch, Error& err) {
    const size_t start_off = cur.offset();
    const char* const start = cur.ptr();
    if (cur.eof()) return cur.fail(err, ErrorCode::InvalidSyntax, "expected object key");

    const char c0 = cur.peek_unchecked();
    if (c0 != '\\' && !is_ecma_ident_start(c0) &&
        (static_cast<uint8_t>(c0) < 0x80u || is_unicode_ws_at(cur))) {
        return cur.fail(err, ErrorCode::InvalidSyntax, "invalid unquoted identifier key start");
    }

    bool has_escape = false;
    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (is_ecma_ident_cont(c) || (static_cast<uint8_t>(c) >= 0x80u && !is_unicode_ws_at(cur))) {
            if (!has_escape) cur.advance();
            else { scratch.push_back(c); cur.advance(); }
            continue;
        }
        if (c == '\\') {
            if (!has_escape) {
                scratch.assign(start, static_cast<size_t>(cur.ptr() - start));
                has_escape = true;
            }
            if (cur.remaining() < 6u || cur.ptr()[1] != 'u') {
                return cur.fail(err, ErrorCode::InvalidEscape, "only \\uXXXX escapes allowed in identifier key");
            }
            cur.advance(2u);
            uint32_t u = 0;
            if (!escape::parse_hex4(cur.ptr(), u) || !escape::append_utf8(scratch, u)) {
                return cur.fail(err, ErrorCode::InvalidEscape, "invalid \\uXXXX in identifier key");
            }
            cur.advance(4u);
            continue;
        }
        break;
    }

    if (!has_escape) {
        const size_t len = static_cast<size_t>(cur.ptr() - start);
        if (len == 0u) return cur.fail(err, ErrorCode::InvalidSyntax, "empty identifier key");
        out = dsl::StringToken{std::string_view(start, len), dsl::StringOrigin::InputBorrowed, start_off};
    } else {
        if (scratch.empty()) return cur.fail(err, ErrorCode::InvalidSyntax, "empty identifier key");
        out = dsl::StringToken{scratch, dsl::StringOrigin::ScratchUnescaped, start_off};
    }
    return true;
}

[[nodiscard]] inline bool scan_hjson_quoteless_key(
    dsl::TextCursor& cur, dsl::StringToken& out, Error& err) noexcept {
    const size_t start_off = cur.offset();
    const char* const start = cur.ptr();
    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (c == ':') break;
        if (c == ',' || c == '[' || c == ']' || c == '{' || c == '}' || c == '\n' || c == '\r' ||
            static_cast<uint8_t>(c) < 0x20u) {
            return cur.fail(err, ErrorCode::InvalidSyntax, "invalid character in quoteless key");
        }
        cur.advance();
    }
    if (cur.eof() || cur.peek_unchecked() != ':') {
        err = Error{ErrorCode::InvalidSyntax, start_off, "expected ':' after key"};
        return false;
    }
    size_t len = static_cast<size_t>(cur.ptr() - start);
    while (len > 0u && (start[len - 1u] == ' ' || start[len - 1u] == '\t')) --len;
    if (len == 0u) {
        err = Error{ErrorCode::InvalidSyntax, start_off, "empty quoteless key"};
        return false;
    }
    out = dsl::StringToken{std::string_view(start, len), dsl::StringOrigin::InputBorrowed, start_off};
    return true;
}

[[nodiscard]] inline bool scan_triple_single_multiline(
    dsl::TextCursor& cur, dsl::StringToken& out, std::string& scratch, Error& err) {
    const size_t open_off = cur.offset();
    const char* const base = cur.base_ptr();
    const char* col_p = cur.ptr();
    while (col_p > base && col_p[-1] != '\n') --col_p;
    const size_t indent_col = static_cast<size_t>(cur.ptr() - col_p);

    cur.advance(3u); // '''
    scratch.clear();

    const char* const line_ws = cur.ptr();
    while (!cur.eof() && (cur.peek_unchecked() == ' ' || cur.peek_unchecked() == '\t')) cur.advance();
    if (cur.consume_if('\r')) (void)cur.consume_if('\n');
    else if (!cur.consume_if('\n')) cur.set_ptr(line_ws);

    bool at_line_start = (cur.ptr() != line_ws || (cur.ptr() > base && cur.ptr()[-1] == '\n'));
    while (cur.remaining() >= 3u) {
        if (cur.ptr()[0] == '\'' && cur.ptr()[1] == '\'' && cur.ptr()[2] == '\'') {
            cur.advance(3u);
            size_t trim = scratch.size();
            while (trim > 0u && (scratch[trim - 1u] == ' ' || scratch[trim - 1u] == '\t')) --trim;
            if (trim == 0u || scratch[trim - 1u] == '\n') {
                if (trim > 0u && scratch[trim - 1u] == '\n') --trim;
                scratch.resize(trim);
            }
            out = dsl::StringToken{scratch, dsl::StringOrigin::ScratchUnescaped, open_off + 3u};
            return true;
        }
        if (at_line_start) {
            size_t col = 0;
            while (col < indent_col && !cur.eof() && (cur.peek_unchecked() == ' ' || cur.peek_unchecked() == '\t')) {
                cur.advance();
                ++col;
            }
            at_line_start = false;
            continue;
        }
        const char c = cur.peek_unchecked();
        if (c == '\r') {
            cur.advance();
            (void)cur.consume_if('\n');
            scratch.push_back('\n');
            at_line_start = true;
            continue;
        }
        if (c == '\n') {
            cur.advance();
            scratch.push_back('\n');
            at_line_start = true;
            continue;
        }
        scratch.push_back(c);
        cur.advance();
    }
    err = Error{ErrorCode::UnclosedQuote, open_off, "unterminated ''' multiline string"};
    return false;
}

[[nodiscard]] inline bool followed_by_hjson_scalar_end(const char* p, const char* end) noexcept {
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    if (p >= end) return true;
    const char c = *p;
    if (c == ',' || c == ']' || c == '}' || c == '\n' || c == '\r' || c == '#') return true;
    if (c == '/' && (p + 1 < end) && (p[1] == '/' || p[1] == '*')) return true;
    return false;
}

[[nodiscard]] inline bool match_hjson_num_span(
    const char* p, const char* end, const char*& out_after, NodeKind& out_kind) noexcept {
    if (p < end && *p == '-') ++p;
    if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) return false;
    const char d0 = *p++;
    if (d0 == '0') {
        if (p < end && static_cast<uint8_t>(*p - '0') <= 9u) return false;
    } else {
        while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
    }
    out_kind = NodeKind::Int;
    if (p < end && *p == '.') {
        out_kind = NodeKind::Float;
        ++p;
        if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) return false;
        while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        out_kind = NodeKind::Float;
        ++p;
        if (p < end && (*p == '+' || *p == '-')) ++p;
        if (p >= end || static_cast<uint8_t>(*p - '0') > 9u) return false;
        while (p < end && static_cast<uint8_t>(*p - '0') <= 9u) ++p;
    }
    if (!followed_by_hjson_scalar_end(p, end)) return false;
    out_after = p;
    return true;
}

// Caller guarantees `q < field_safe` (`end - q >= 96`), so `s0 + 64 <= end` with 0 inner bounds checks!
template <uint8_t QuoteByte>
[[nodiscard]] FLEXSER_AINLINE bool try_read_quoted_string_reg(
    const char*& __restrict q, const char* const /*safe_end*/, const char* const end,
    uint8_t esc_flags, bool chk_u8, bool forbid_views, std::string_view& out_sv) noexcept {
    const char* const s0 = ++q;
    uint64_t hi_acc = 0ULL;
    for (size_t off = 0; off < 64u; off += 8u) {
        const uint64_t w = flexser::detail::load_u64_le(s0 + off);
        const uint64_t m = simd::quote_bs_ctrl_mask_u64<QuoteByte>(w);
        if (m == 0ULL) [[likely]] { if (chk_u8) hi_acc |= w; continue; }
        const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
        if (chk_u8 && in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
        const size_t hit = off + in_w;
        if (static_cast<uint8_t>(s0[hit]) != QuoteByte) [[unlikely]] return false;
        if (hit > 0u && forbid_views) [[unlikely]] return false;
        if (chk_u8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
            if (!simd::is_valid_utf8_l1(s0, hit)) [[unlikely]] return false;
        }
        (void)esc_flags; (void)end;
        out_sv = hit == 0u ? std::string_view{} : std::string_view(s0, hit);
        q = s0 + hit + 1u;
        return true;
    }
    return false;
}

template <uint8_t QuoteByte>
[[nodiscard]] FLEXSER_AINLINE bool try_read_quoted_owned_reg(
    const char*& __restrict q, const char* const safe_end, const char* const end,
    uint8_t esc_flags, bool chk_u8, std::string& fref) {
    const char* const s0 = ++q;
    size_t cap = fref.size();
    if (cap >= 16u) [[likely]] {
        char* dst = fref.data();
        size_t wpos = 0u;
        uint64_t hi_esc = 0ULL;
        const char* sp = s0;
        for (;;) {
            while (sp <= safe_end && wpos + 16u <= cap) {
                const uint64_t w0 = flexser::detail::load_u64_le(sp);
                const uint64_t w1 = flexser::detail::load_u64_le(sp + 8u);
                std::memcpy(dst + wpos, &w0, 8u);
                std::memcpy(dst + wpos + 8u, &w1, 8u);
                const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<QuoteByte>(w0);
                if (m0 != 0ULL) {
                    const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                    if (chk_u8 && hit > 0u) hi_esc |= (w0 << ((8u - hit) * 8u));
                    sp += hit; wpos += hit; goto str_hit;
                }
                if (chk_u8) hi_esc |= w0;
                const uint64_t m1 = simd::quote_bs_ctrl_mask_u64<QuoteByte>(w1);
                if (m1 != 0ULL) {
                    const size_t hit = static_cast<size_t>(std::countr_zero(m1) >> 3);
                    if (chk_u8 && hit > 0u) hi_esc |= (w1 << ((8u - hit) * 8u));
                    sp += 8u + hit; wpos += 8u + hit; goto str_hit;
                }
                if (chk_u8) hi_esc |= w1;
                sp += 16u; wpos += 16u;
            }
            while (sp <= safe_end) {
                const uint64_t w = flexser::detail::load_u64_le(sp);
                const uint64_t m = simd::quote_bs_ctrl_mask_u64<QuoteByte>(w);
                if (m == 0ULL) {
                    if (chk_u8) hi_esc |= w;
                    if (wpos + 8u > cap) [[unlikely]] { fref.resize(cap + 128u); dst = fref.data(); cap = fref.size(); }
                    std::memcpy(dst + wpos, &w, 8u);
                    sp += 8u; wpos += 8u;
                    continue;
                }
                const size_t hit = static_cast<size_t>(std::countr_zero(m) >> 3);
                if (hit > 0u) {
                    if (chk_u8) hi_esc |= (w << ((8u - hit) * 8u));
                    if (wpos + hit > cap) [[unlikely]] { fref.resize(cap + 128u); dst = fref.data(); cap = fref.size(); }
                    std::memcpy(dst + wpos, sp, hit);
                    sp += hit; wpos += hit;
                }
                goto str_hit;
            }
            return false;
        str_hit:
            const uint8_t hc = static_cast<uint8_t>(*sp);
            if (hc == QuoteByte) [[likely]] {
                if (chk_u8 && (hi_esc & 0x8080808080808080ULL) != 0ULL) {
                    if (!simd::is_valid_utf8_l1(dst, wpos)) [[unlikely]] return false;
                }
                if (wpos != cap) [[unlikely]] fref.resize(wpos);
                q = sp + 1u;
                return true;
            }
            if (hc != 0x5Cu) [[unlikely]] return false;
            ++sp;
            if (wpos + 4u > cap) [[unlikely]] { fref.resize(cap + 128u); dst = fref.data(); cap = fref.size(); }
            char* up = dst + wpos;
            if (escape::decode_backslash_step(sp, end, esc_flags, up) != escape::EscapeStep::Ok) [[unlikely]]
                return false;
            wpos = static_cast<size_t>(up - dst);
        }
    }

    uint64_t hi_s = 0ULL;
    for (size_t off = 0; off < 32u; off += 8u) {
        if (s0 + off >= safe_end) return false;
        const uint64_t w = flexser::detail::load_u64_le(s0 + off);
        const uint64_t m = simd::quote_bs_ctrl_mask_u64<QuoteByte>(w);
        if (m == 0ULL) [[likely]] { if (chk_u8) hi_s |= w; continue; }
        const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
        if (chk_u8 && in_w > 0u) hi_s |= (w << ((8u - in_w) * 8u));
        const size_t hit = off + in_w;
        if (static_cast<uint8_t>(s0[hit]) != QuoteByte) return false;
        if (chk_u8 && (hi_s & 0x8080808080808080ULL) != 0ULL) {
            if (!simd::is_valid_utf8_l1(s0, hit)) [[unlikely]] return false;
        }
        if (cap == hit) [[likely]] {
            char* dst = fref.data();
            if (hit >= 8u && hit <= 16u) [[likely]] {
                std::memcpy(dst, s0, 8u);
                std::memcpy(dst + hit - 8u, s0 + hit - 8u, 8u);
            } else if (hit > 0u) {
                std::memcpy(dst, s0, hit);
            }
        } else {
            fref.assign(s0, hit);
        }
        q = s0 + hit + 1u;
        return true;
    }
    return false;
}

[[nodiscard]] inline bool is_quoteless_brace_plain_string(const char* s0, uint32_t len) noexcept {
    const char c0 = *s0;
    if (static_cast<uint8_t>(c0 - '0') <= 9u || c0 == '-') [[unlikely]] return false;
    if (len == 4u && (c0 == 't' || c0 == 'n')) {
        const uint32_t w = flexser::detail::load_u32_le(s0);
        if (w == flexser::detail::load_u32_le("true") || w == flexser::detail::load_u32_le("null")) return false;
    } else if (len == 5u && c0 == 'f') {
        if (flexser::detail::load_u32_le(s0 + 1u) == flexser::detail::load_u32_le("alse")) return false;
    }
    return true;
}

inline constexpr PlainScalarSpec kQuotelessBracePlainSpec{
    true, 0x2Fu, &is_quoteless_brace_plain_string
};

} // namespace brace_detail

// ============================================================================
// `BraceDialect<Spec>` — Unified Delimited-Tree Dialect (JSON / JSON5 / Hjson)
// ============================================================================
template <typename Spec>
struct BraceDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool kStripUtf8Bom = true;
    static constexpr bool allows_reopened_paths = false;
    static constexpr bool kIsStrictJson =
        Spec::kTrivia.is_pure_ws4() &&
        !Spec::kAllowTrailingComma &&
        Spec::kKeyMode == BraceKeyMode::DoubleQuotedOnly &&
        !Spec::kAllowNewlineSep &&
        !Spec::kAllowBracelessRoot &&
        !Spec::kAllowTripleSingleMultiline &&
        !Spec::kAllowQuotelessStrings &&
        !Spec::kQuote.allow_single_quote &&
        Spec::kQuote.escape_flags == escape::kEscapeStrict;

    static constexpr KeyFrameSpec kFirstKeySpec{"", ":", '"', nullptr, KeyLenMode::None};
    static constexpr KeyFrameSpec kNextKeySpec{",", ":", '"', nullptr, KeyLenMode::None};
    static constexpr KeyFrameSpec kBareFirstKeySpec{
        "", ":", '\0', brace_detail::is_ecma_ident_cont, KeyLenMode::None, brace_detail::is_ecma_ident_start};
    static constexpr KeyFrameSpec kBareNextKeySpec{
        ",", ":", '\0', brace_detail::is_ecma_ident_cont, KeyLenMode::None, brace_detail::is_ecma_ident_start};

    // --- `dialect::fast` Optimistic Register-Codec Hooks ---
    // `field_safe = end - 96` guarantees `step_k` (`<=25B` key + `' '` + `64B` value) stays within `end`!
    static constexpr size_t kSafeFieldMargin = 32u;

    template <size_t /*N*/>
    [[nodiscard]] static FLEXSER_AINLINE bool try_open_struct_reg(
        const char*& __restrict q, const char* const /*safe_end*/, const char* const /*end*/) noexcept {
        if (*q != '{') [[unlikely]] return false;
        ++q;
        return true;
    }

    template <size_t /*N*/>
    [[nodiscard]] static FLEXSER_AINLINE bool try_close_struct_reg(
        const char*& __restrict q, const char* const end) noexcept {
        if (q >= end || *q != '}') [[unlikely]] return false;
        ++q;
        return true;
    }

    template <size_t K, size_t I, typename AggT>
    [[nodiscard]] static FLEXSER_AINLINE bool try_match_alt_key_reg(
        const char*& __restrict q, const char* const /*safe_end*/) noexcept {
        if constexpr (Spec::kKeyMode == BraceKeyMode::DoubleQuotedOnly) {
            return false;
        } else {
            using BareFirst = PreFormattedKeys<AggT, kBareFirstKeySpec>;
            using BareNext  = PreFormattedKeys<AggT, kBareNextKeySpec>;
            constexpr auto& ent = (K == 0u) ? BareFirst::kEntries[I] : BareNext::kEntries[I];
            if constexpr (ent.len == 0u) {
                return false;
            } else {
                if (!dsl::detail::match_bytes_unchecked<ent.len>(q, ent.bytes.data())) return false;
                q += ent.len;
                return true;
            }
        }
    }

    [[nodiscard]] static FLEXSER_AINLINE bool is_num_stop(char c) noexcept {
        if constexpr (kIsStrictJson) return dsl::kDefaultStopLut[static_cast<uint8_t>(c)];
        else return Spec::kNum.stop_lut[static_cast<uint8_t>(c)];
    }

    template <typename ArithT>
    [[nodiscard]] static FLEXSER_AINLINE bool try_read_arith_no_ws(
        const char*& __restrict q, ArithT& out) noexcept {
        if constexpr (std::is_floating_point_v<ArithT>) {
            double dv = 0.0;
            if constexpr (kIsStrictJson) {
                if (!dsl::scan_safe_f64<dsl::kDefaultStopLut>(q, dv)) [[unlikely]] return false;
            } else {
                if (!dsl::scan_safe_f64<Spec::kNum.stop_lut>(q, dv)) [[unlikely]] return false;
            }
            if constexpr (std::same_as<ArithT, float>) {
                if (!std::isfinite(static_cast<float>(dv))) [[unlikely]] return false;
            }
            out = static_cast<ArithT>(dv);
            return true;
        } else if constexpr (std::is_unsigned_v<ArithT>) {
            if (*q == '0') {
                if (!is_num_stop(q[1])) [[unlikely]] return false;
                out = 0; ++q; return true;
            }
            if (static_cast<uint8_t>(*q - '1') >= 9u) [[unlikely]] return false;
            const uint64_t wi = flexser::detail::load_u64_le(q);
            const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
            if (noni != 0ULL) [[likely]] {
                const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
                if (!is_num_stop(q[r])) [[unlikely]] return false;
                const uint64_t v = num::detail::swar_parse_1_to_8_digits_le(wi, r);
                if (v > static_cast<uint64_t>(std::numeric_limits<ArithT>::max())) [[unlikely]] return false;
                out = static_cast<ArithT>(v); q += r; return true;
            }
            if constexpr (sizeof(ArithT) == 8u) {
                const uint64_t wi2 = flexser::detail::load_u64_le(q + 8u);
                const uint64_t noni2 = (wi2 | (wi2 - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi2)) & 0x8080808080808080ULL;
                if (noni2 != 0ULL) [[likely]] {
                    const size_t r2 = static_cast<size_t>(std::countr_zero(noni2) >> 3);
                    if (!is_num_stop(q[8u + r2])) [[unlikely]] return false;
                    out = num::detail::swar_parse_1_to_8_digits_le(wi, 8u) * num::detail::kPow10U64_8[r2] +
                          num::detail::swar_parse_1_to_8_digits_le(wi2, r2);
                    q += 8u + r2; return true;
                }
            }
            return false;
        } else {
            const uint32_t neg = (*q == '-') ? 1u : 0u;
            if (!neg && *q == '0') {
                if (!is_num_stop(q[1])) [[unlikely]] return false;
                out = 0; ++q; return true;
            }
            if (static_cast<uint8_t>(q[neg] - '1') >= 9u) [[unlikely]] return false;
            const uint64_t wi = flexser::detail::load_u64_le(q + neg);
            const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
            if (noni == 0ULL) [[unlikely]] return false;
            const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
            if (!is_num_stop(q[neg + r])) [[unlikely]] return false;
            const int64_t v = static_cast<int64_t>(num::detail::swar_parse_1_to_8_digits_le(wi, r));
            const int64_t sv = neg ? -v : v;
            if (sv < static_cast<int64_t>(std::numeric_limits<ArithT>::min()) ||
                sv > static_cast<int64_t>(std::numeric_limits<ArithT>::max())) [[unlikely]] return false;
            out = static_cast<ArithT>(sv);
            q += neg + r;
            return true;
        }
    }

    template <typename ArithT>
    [[nodiscard]] static FLEXSER_AINLINE bool try_read_arith_reg(
        const char*& __restrict q, const char* const safe_end, ArithT& out) noexcept {
        if (q >= safe_end) [[unlikely]] return false;
        q += (*q == ' ');
        return try_read_arith_no_ws(q, out);
    }

    template <typename F>
    [[nodiscard]] static FLEXSER_AINLINE bool try_read_scalar_reg(
        const char*& __restrict q, const char* const safe_end, const char* const end,
        bool chk_u8, bool forbid_views, F& fref) {
        q += (*q == ' ');
        if constexpr (std::same_as<F, bool>) {
            const char c = *q;
            if (c != 't' && c != 'f') [[unlikely]] return false;
            const bool is_t = (c == 't');
            const uint64_t w = flexser::detail::load_u64_le(q);
            const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
            const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
            const size_t adv = is_t ? 4u : 5u;
            if (((w ^ exp_w) & msk_w) != 0ULL || !is_num_stop(q[adv])) [[unlikely]]
                return false;
            fref = is_t;
            q += adv;
            return true;
        } else if constexpr (std::is_arithmetic_v<F>) {
            return try_read_arith_no_ws(q, fref);
        } else if constexpr (std::same_as<F, std::string_view>) {
            if (*q == '"') [[likely]] {
                return brace_detail::try_read_quoted_string_reg<uint8_t('"')>(
                    q, safe_end, end, Spec::kQuote.escape_flags, chk_u8, forbid_views, fref);
            }
            if constexpr (Spec::kQuote.allow_single_quote) {
                if (*q == '\'') {
                    return brace_detail::try_read_quoted_string_reg<uint8_t('\'')>(
                        q, safe_end, end, Spec::kQuote.escape_flags, chk_u8, forbid_views, fref);
                }
            }
            return false;
        } else if constexpr (std::same_as<F, std::string>) {
            if (*q == '"') [[likely]] {
                return brace_detail::try_read_quoted_owned_reg<uint8_t('"')>(
                    q, safe_end, end, Spec::kQuote.escape_flags, chk_u8, fref);
            }
            if constexpr (Spec::kQuote.allow_single_quote) {
                if (*q == '\'') {
                    return brace_detail::try_read_quoted_owned_reg<uint8_t('\'')>(
                        q, safe_end, end, Spec::kQuote.escape_flags, chk_u8, fref);
                }
            }
            return false;
        } else {
            return false;
        }
    }

    [[nodiscard]] static FLEXSER_AINLINE bool skip_value(dsl::TextCursor& cur, Error& err) {
        if constexpr (kIsStrictJson) {
            return brace_detail::skip_strict_brace_subtree(cur, err);
        } else {
            dialect::ValidateSink vs{};
            return parse_value(cur, vs, err);
        }
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_value(dsl::TextCursor& cur, Sink& sink, Error& err) {
        if (cur.eof()) [[unlikely]] {
            return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in value");
        }
        char c = cur.peek_unchecked();
        if constexpr (Spec::kTrivia.is_pure_ws4()) {
            if (static_cast<uint8_t>(c) <= 0x20u) {
                cur.skip_ws();
                if (cur.eof()) [[unlikely]] {
                    return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in value");
                }
                c = cur.peek_unchecked();
            }
        } else {
            if (!dsl::skip_trivia<Spec::kTrivia>(cur, err)) return false;
            if (cur.eof()) [[unlikely]] {
                return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in value");
            }
            c = cur.peek_unchecked();
        }

        if constexpr (!Spec::kAllowQuotelessStrings &&
                      std::is_arithmetic_v<typename Sink::target_type> &&
                      !std::same_as<typename Sink::target_type, bool>) {
            if (c == '-' || static_cast<uint8_t>(c - '0') <= 9u) [[likely]] {
                return dsl::scan_number<Spec::kNum>(cur, sink, err);
            }
        }

        if (c == '"') {
            cur.advance(1u);
            return dsl::scan_quoted<Spec::kQuote, '"'>(cur, sink, err);
        }
        if constexpr (Spec::kAllowTripleSingleMultiline) {
            if (c == '\'' && cur.remaining() >= 3u && cur.ptr()[1] == '\'' && cur.ptr()[2] == '\'') {
                std::string scratch;
                dsl::StringToken tok{};
                if (!brace_detail::scan_triple_single_multiline(cur, tok, scratch, err)) return false;
                return sink.on_string(tok, err);
            }
        }
        if constexpr (Spec::kQuote.allow_single_quote) {
            if (c == '\'') {
                cur.advance(1u);
                return dsl::scan_quoted<Spec::kQuote, '\''>(cur, sink, err);
            }
        }
        if (c == '{') return parse_object(cur, sink, err);
        if (c == '[') return parse_array(cur, sink, err);

        if constexpr (Spec::kAllowQuotelessStrings) {
            return parse_hjson_bare_scalar(cur, sink, err);
        } else {
            switch (c) {
                case 't':
                case 'f': {
                    const size_t off = cur.offset();
                    const bool is_t = (c == 't');
                    if (cur.in_safe_zone()) [[likely]] {
                        const char* const p = cur.ptr();
                        const uint64_t w = flexser::detail::load_u64_le(p);
                        const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
                        const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
                        const size_t adv = is_t ? 4u : 5u;
                        if (((w ^ exp_w) & msk_w) != 0ULL || !Spec::kNum.stop_lut[static_cast<uint8_t>(p[adv])]) [[unlikely]] {
                            err = Error{ErrorCode::InvalidSyntax, off, "invalid boolean literal"};
                            return false;
                        }
                        cur.advance(adv);
                        return sink.on_bool(is_t, off, err);
                    }
                    if (is_t) {
                        if (!cur.match_advance<4u>("true") ||
                            (!cur.eof() && !Spec::kNum.stop_lut[static_cast<uint8_t>(cur.peek_unchecked())])) [[unlikely]] {
                            err = Error{ErrorCode::InvalidSyntax, off, "invalid true literal"};
                            return false;
                        }
                        return sink.on_bool(true, off, err);
                    }
                    if (!cur.match_advance<5u>("false") ||
                        (!cur.eof() && !Spec::kNum.stop_lut[static_cast<uint8_t>(cur.peek_unchecked())])) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, off, "invalid false literal"};
                        return false;
                    }
                    return sink.on_bool(false, off, err);
                }
                case 'n': {
                    const size_t off = cur.offset();
                    if (!cur.match_advance<4u>("null") ||
                        (!cur.eof() && !Spec::kNum.stop_lut[static_cast<uint8_t>(cur.peek_unchecked())])) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, off, "invalid null literal"};
                        return false;
                    }
                    return sink.on_null(off, err);
                }
                case '-':
                case '0': case '1': case '2': case '3': case '4':
                case '5': case '6': case '7': case '8': case '9':
                    return dsl::scan_number<Spec::kNum>(cur, sink, err);
                default:
                    if constexpr (Spec::kNum.allow_plus || Spec::kNum.allow_leading_dot || Spec::kNum.allow_inf_nan) {
                        if ((Spec::kNum.allow_plus && c == '+') ||
                            (Spec::kNum.allow_leading_dot && c == '.') ||
                            (Spec::kNum.allow_inf_nan && (c == 'I' || c == 'N'))) {
                            return dsl::scan_number<Spec::kNum>(cur, sink, err);
                        }
                    }
                    if (cur.validate_utf8() && static_cast<uint8_t>(c) >= 0x80u &&
                        utf8::valid_up_to(std::string_view(cur.ptr(), cur.remaining())) == 0u) {
                        return cur.fail(err, ErrorCode::InvalidUtf8, "invalid UTF-8 byte");
                    }
                    return cur.fail(err, ErrorCode::InvalidSyntax, "unexpected character in value");
            }
        }
    }

    [[nodiscard]] static Result<void> validate_compiled(std::string_view input, BraceParseOptions opts = {}) noexcept
        requires (kIsStrictJson) {
        return brace_detail::validate_strict_brace(input, opts);
    }

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view input, BraceParseOptions opts = {})
        requires (kIsStrictJson) {
        return brace_detail::parse_strict_brace_dom(doc, input, opts, kFormat);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, BraceParseOptions opts = {}) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if constexpr (!kIsStrictJson) {
            if (opts.validate_utf8 && !utf8::validate(input)) {
                err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8"};
                return false;
            }
        }
        dsl::TextCursor cur(input, opts.max_depth, opts.validate_utf8, bom);
        if constexpr (Spec::kAllowBracelessRoot) {
            if (!dsl::skip_trivia<Spec::kTrivia>(cur, err)) return false;
            if (looks_like_braceless_root(cur)) {
                const size_t open_off = cur.offset();
                return sink.enter_object(0u, open_off, [&](auto& obj, Error& oe) {
                    return parse_general_members(cur, obj, /*braceless=*/true, open_off, oe);
                }, err);
            }
        }
        if (!parse_value(cur, sink, err)) return false;
        if (!dsl::skip_trivia<Spec::kTrivia>(cur, err)) return false;
        if (!cur.eof()) [[unlikely]] {
            if (opts.validate_utf8 && static_cast<uint8_t>(cur.peek_unchecked()) >= 0x80u &&
                utf8::valid_up_to(std::string_view(cur.ptr(), cur.remaining())) == 0u) {
                return cur.fail(err, ErrorCode::InvalidUtf8, "invalid UTF-8 in trailing bytes");
            }
            return cur.fail(err, ErrorCode::InvalidSyntax, "trailing tokens after root value");
        }
        return true;
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8) {
        return parse_root(raw_input, sink, err, BraceParseOptions{validate_utf8, 512u});
    }

private:
    template <typename Sink>
    [[nodiscard]] static bool parse_hjson_bare_scalar(dsl::TextCursor& cur, Sink& sink, Error& err) {
        const char c0 = cur.peek_unchecked();
        if (c0 == ',' || c0 == ':' || c0 == ']' || c0 == '}') {
            return cur.fail(err, ErrorCode::InvalidSyntax, "unexpected punctuation in value");
        }
        const size_t start_off = cur.offset();
        const char* const p = cur.ptr();
        const char* const end = cur.end_ptr();
        if (cur.remaining() >= 4u && std::memcmp(p, "null", 4u) == 0 &&
            brace_detail::followed_by_hjson_scalar_end(p + 4u, end)) {
            cur.advance(4u);
            return sink.on_null(start_off, err);
        }
        if (cur.remaining() >= 4u && std::memcmp(p, "true", 4u) == 0 &&
            brace_detail::followed_by_hjson_scalar_end(p + 4u, end)) {
            cur.advance(4u);
            return sink.on_bool(true, start_off, err);
        }
        if (cur.remaining() >= 5u && std::memcmp(p, "false", 5u) == 0 &&
            brace_detail::followed_by_hjson_scalar_end(p + 5u, end)) {
            cur.advance(5u);
            return sink.on_bool(false, start_off, err);
        }
        const char* num_end = nullptr;
        NodeKind nkind = NodeKind::Int;
        if (brace_detail::match_hjson_num_span(p, end, num_end, nkind)) {
            const size_t nlen = static_cast<size_t>(num_end - p);
            cur.set_ptr(num_end);
            return sink.on_number(dsl::NumberToken{std::string_view(p, nlen), start_off, nkind}, err);
        }
        while (!cur.eof() && cur.peek_unchecked() != '\n' && cur.peek_unchecked() != '\r') cur.advance();
        size_t slen = static_cast<size_t>(cur.ptr() - p);
        while (slen > 0u && (p[slen - 1u] == ' ' || p[slen - 1u] == '\t')) --slen;
        return sink.on_string(dsl::StringToken{std::string_view(p, slen), dsl::StringOrigin::InputBorrowed, start_off}, err);
    }

    [[nodiscard]] static bool looks_like_braceless_root(dsl::TextCursor probe) noexcept {
        if (probe.eof()) return false;
        const char c = probe.peek_unchecked();
        if (c == '{' || c == '[') return false;
        if (c == '\'' && probe.remaining() >= 3u && probe.ptr()[1] == '\'' && probe.ptr()[2] == '\'') return false;
        Error dummy{};
        if (c == '"' || c == '\'') {
            probe.advance(1u);
            dialect::ValidateSink vs{};
            if (!dsl::scan_quoted_with<Spec::kQuote>(probe, c, vs, dummy)) return false;
        } else {
            dsl::StringToken ktok{};
            if (!brace_detail::scan_hjson_quoteless_key(probe, ktok, dummy)) return false;
        }
        if (!dsl::skip_trivia<Spec::kTrivia>(probe, dummy)) return false;
        return probe.consume_if(':');
    }

    template <typename Sink>
    [[nodiscard]] static FLEXSER_AINLINE bool parse_array(dsl::TextCursor& cur, Sink& sink, Error& err) {
        const size_t arr_off = cur.offset();
        if (!cur.enter_depth(err)) return false;
        cur.advance(1u); // '['

        const bool ok = sink.enter_array(0u, arr_off, [&](auto& arr, Error& ae) -> bool {
            if constexpr (Spec::kTrivia.is_pure_ws4()) {
                if (!cur.eof() && cur.peek_unchecked() == ']') { cur.advance(1u); return true; }
                cur.skip_ws();
                if (cur.consume_if(']')) return true;
            } else {
                if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae)) return false;
                if (cur.consume_if(']')) return true;
            }

            using ArrScopeT = std::remove_cvref_t<decltype(arr)>;

            // 1. Contiguous 1D arithmetic array (`vector<ArithT>`)
            if constexpr (ArrScopeT::kIsContiguousArithScope && !Spec::kAllowNewlineSep && !Spec::kAllowQuotelessStrings) {
                for (;;) {
                    if constexpr (Spec::kAllowTrailingComma) {
                        if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae)) return false;
                        if (cur.consume_if(']')) return true;
                    }
                    if (cur.eof()) [[unlikely]] {
                        return cur.fail(ae, ErrorCode::UnexpectedEof, "unexpected EOF in numeric array");
                    }
                    char ch = cur.peek_unchecked();
                    if (static_cast<uint8_t>(ch) <= 0x20u) {
                        if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae)) return false;
                        if (cur.eof()) [[unlikely]] {
                            return cur.fail(ae, ErrorCode::UnexpectedEof, "unexpected EOF in numeric array");
                        }
                        ch = cur.peek_unchecked();
                    }
                    if (!arr.next_arith_element([&](auto& esink, Error& ee) __attribute__((always_inline)) -> bool {
                            if (ch == '-' || static_cast<uint8_t>(ch - '0') <= 9u) [[likely]] {
                                return dsl::scan_number<Spec::kNum>(cur, esink, ee);
                            }
                            return parse_value(cur, esink, ee);
                        }, ae)) {
                        return false;
                    }
                    if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] { cur.advance(1u); continue; }
                    if (!cur.eof() && cur.peek_unchecked() == ']') [[likely]] { cur.advance(1u); return true; }
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae)) return false;
                    if (cur.consume_if(',')) continue;
                    if (cur.consume_if(']')) return true;
                    return cur.fail(ae, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected ',' or ']' in array");
                }
            }
            // 2. General N-element 2D numeric sequences (`vector<vector<ArithT>>` of ANY inner length!)
            //    Uses a guarded optimistic tuple-arity prior (`pred_arity`) learned from the stream so
            //    fixed-stride tuples (1D, 2D, 3D, 4D, ..., ND) run with zero per-element resize checks
            //    and zero loop-exit branch mispredictions while falling back cleanly on ragged rows.
            else if constexpr (ArrScopeT::kIsNestedArithVecScope && !Spec::kAllowNewlineSep && !Spec::kAllowQuotelessStrings) {
                using InnerT = typename ArrScopeT::elem_type::value_type;
                if (cur.remaining_depth() > 0u) [[likely]] {
                    const char* __restrict p = cur.ptr();
                    const char* const safe_end = cur.safe_end_ptr();
                    size_t idx_local = arr.idx;
                    size_t seq_sz = arr.seq.size();
                    auto* seq_data = arr.seq.data();
                    size_t pred_arity = (idx_local < seq_sz) ? seq_data[idx_local].size() : 0u;
                    uint32_t misses = 0u;
                    while (p < safe_end && *p == '[' && misses <= dialect::fast::kMaxSpeculationMisses) {
                        const char* q = p + 1u;
                        if (pred_arity > 0u && idx_local < seq_sz) [[likely]] {
                            auto& row = seq_data[idx_local];
                            if (row.size() == pred_arity) [[likely]] {
                                InnerT* __restrict rp = row.data();
                                size_t rem = pred_arity - 1u;
                                bool fast_ok = true;
                                while (rem >= 2u) {
                                    InnerT v0{}, v1{};
                                    q += (*q == ' ');
                                    if (!try_read_arith_no_ws(q, v0) || *q != ',') [[unlikely]] { fast_ok = false; break; }
                                    ++q; q += (*q == ' ');
                                    if (!try_read_arith_no_ws(q, v1) || *q != ',') [[unlikely]] { fast_ok = false; break; }
                                    ++q;
                                    rp[0] = v0;
                                    rp[1] = v1;
                                    rp += 2;
                                    rem -= 2u;
                                    if (q >= safe_end) [[unlikely]] { fast_ok = false; break; }
                                }
                                if (fast_ok) [[likely]] {
                                    if (rem != 0u) [[likely]] {
                                        InnerT v0{}, v1{};
                                        q += (*q == ' ');
                                        if (try_read_arith_no_ws(q, v0) && *q == ',') [[likely]] {
                                            ++q; q += (*q == ' ');
                                            if (try_read_arith_no_ws(q, v1) && *q == ']') [[likely]] {
                                                rp[0] = v0;
                                                rp[1] = v1;
                                                ++idx_local;
                                                p = q + 1u;
                                                if (*p == ',') [[likely]] { ++p; p += (*p == ' '); continue; }
                                                if (*p == ']') [[likely]] {
                                                    arr.idx = idx_local;
                                                    cur.set_ptr(p + 1u);
                                                    return true;
                                                }
                                                break;
                                            }
                                        }
                                    } else {
                                        InnerT v0{};
                                        q += (*q == ' ');
                                        if (try_read_arith_no_ws(q, v0) && *q == ']') [[likely]] {
                                            rp[0] = v0;
                                            ++idx_local;
                                            p = q + 1u;
                                            if (*p == ',') [[likely]] { ++p; p += (*p == ' '); continue; }
                                            if (*p == ']') [[likely]] {
                                                arr.idx = idx_local;
                                                cur.set_ptr(p + 1u);
                                                return true;
                                            }
                                            break;
                                        }
                                    }
                                }
                                pred_arity = 0u;
                                q = p + 1u;
                            }
                        }
                        bool row_ok = true;
                        size_t k = 0u;
                        if (idx_local < seq_sz) [[likely]] {
                            auto& row = seq_data[idx_local];
                            size_t rsz = row.size();
                            InnerT* rp = row.data();
                            if (*q == ']') {
                                ++q;
                            } else {
                                for (;;) {
                                    InnerT val{};
                                    if (!try_read_arith_reg(q, safe_end, val)) { row_ok = false; break; }
                                    if (k < rsz) [[likely]] rp[k++] = val;
                                    else { row.push_back(val); rsz = row.size(); rp = row.data(); ++k; }
                                    if (*q == ',') [[likely]] { ++q; continue; }
                                    if (*q == ']') [[likely]] { ++q; break; }
                                    row_ok = false; break;
                                }
                            }
                            if (!row_ok) { ++misses; break; }
                            if (k != rsz) [[unlikely]] row.resize(k);
                            ++idx_local;
                        } else {
                            auto& row = arr.seq.emplace_back();
                            if (*q == ']') {
                                ++q;
                            } else {
                                for (;;) {
                                    InnerT val{};
                                    if (!try_read_arith_reg(q, safe_end, val)) { row_ok = false; break; }
                                    row.push_back(val);
                                    ++k;
                                    if (*q == ',') [[likely]] { ++q; continue; }
                                    if (*q == ']') [[likely]] { ++q; break; }
                                    row_ok = false; break;
                                }
                            }
                            if (!row_ok) {
                                arr.seq.pop_back();
                                seq_sz = arr.seq.size();
                                seq_data = arr.seq.data();
                                ++misses;
                                break;
                            }
                            ++idx_local;
                            seq_sz = arr.seq.size();
                            seq_data = arr.seq.data();
                        }
                        if (k > 0u && k <= 64u && misses == 0u) pred_arity = k;
                        p = q;
                        if (*p == ',') [[likely]] { ++p; p += (*p == ' '); continue; }
                        if (*p == ']') [[likely]] {
                            arr.idx = idx_local;
                            cur.set_ptr(p + 1u);
                            return true;
                        }
                        break;
                    }
                    arr.idx = idx_local;
                    cur.set_ptr(p);
                }
            }
            // 3. Homogeneous reflected struct array (`vector<StructT>`) via `dialect::fast` + 3-strike guard
            else if constexpr (dialect::fast::can_decode_seq_scope<ArrScopeT>() && !Spec::kAllowNewlineSep) {
                using ElemT = typename ArrScopeT::elem_type;
                if (cur.remaining_depth() >= 2u) [[likely]] {
                    const char* p = cur.ptr();
                    size_t dummy_i = 0u;
                    const bool finished = dialect::fast::decode_struct_seq<BraceDialect<Spec>>(
                        p, cur.safe_end_ptr(), cur.end_ptr(), cur.validate_utf8(),
                        arr, std::numeric_limits<size_t>::max(), dummy_i,
                        [](const char* xp) noexcept { return *xp == '{'; },
                        [](const char*& xp) noexcept -> dialect::fast::SeqSpecStep {
                            if (*xp == ',') [[likely]] { ++xp; xp += (*xp == ' '); return dialect::fast::SeqSpecStep::Continue; }
                            if (*xp == ']') [[likely]] { ++xp; return dialect::fast::SeqSpecStep::Done; }
                            return dialect::fast::SeqSpecStep::Fallback;
                        });
                    cur.set_ptr(p);
                    if (finished) [[likely]] return true;
                }
                // Direct capacity-reusing tail loop for trailing elements near the 64B buffer boundary
                size_t idx_local = arr.idx;
                size_t seq_sz = arr.seq.size();
                auto* seq_data = arr.seq.data();
                for (;;) {
                    if constexpr (Spec::kAllowTrailingComma) {
                        if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae)) { arr.idx = idx_local; return false; }
                        if (cur.consume_if(']')) { arr.idx = idx_local; return true; }
                    } else if (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked()) <= 0x20u) {
                        if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae)) { arr.idx = idx_local; return false; }
                    }
                    if (!cur.eof() && cur.peek_unchecked() == '{') [[likely]] {
                        if (idx_local < seq_sz) [[likely]] {
                            dialect::DirectSink<ElemT> esink(seq_data[idx_local], arr.forbid_views);
                            if (!parse_object(cur, esink, ae)) [[unlikely]] { arr.idx = idx_local; return false; }
                            ++idx_local;
                        } else {
                            arr.seq.emplace_back();
                            dialect::DirectSink<ElemT> esink(arr.seq.back(), arr.forbid_views);
                            if (!parse_object(cur, esink, ae)) [[unlikely]] {
                                arr.seq.pop_back(); arr.idx = idx_local; return false;
                            }
                            ++idx_local;
                            seq_sz = arr.seq.size();
                            seq_data = arr.seq.data();
                        }
                    } else {
                        arr.idx = idx_local;
                        if (!arr.next_element([&](auto& esink, Error& ee) { return parse_value(cur, esink, ee); }, ae))
                            return false;
                        idx_local = arr.idx;
                        seq_sz = arr.seq.size();
                        seq_data = arr.seq.data();
                    }
                    if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] { cur.advance(1u); continue; }
                    if (!cur.eof() && cur.peek_unchecked() == ']') [[likely]] { arr.idx = idx_local; cur.advance(1u); return true; }
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae)) { arr.idx = idx_local; return false; }
                    if (cur.consume_if(',')) continue;
                    if (cur.consume_if(']')) { arr.idx = idx_local; return true; }
                    arr.idx = idx_local;
                    return cur.fail(ae, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected ',' or ']' in struct array");
                }
            }

            // 4. Newline-separated / quoteless struct array (`Hjson`) via shared `RuntimeStructShape`
            else if constexpr (requires { typename ArrScopeT::elem_type; arr.seq; } &&
                               ArrScopeT::kIsReflectableStructSeqScope && Spec::kAllowNewlineSep) {
                using ElemT = typename ArrScopeT::elem_type;
                if constexpr (can_stamp_flat_struct<ElemT>()) {
                    bool lead_nl = false;
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae, &lead_nl)) return false;
                    if (cur.consume_if(']')) return true;
                    const char* p = cur.ptr();
                    const char* const safe_end = cur.safe_end_ptr();
                    if (p < safe_end && p[0] == '{' && p[1] == '\n') [[likely]] {
                        size_t ind = 0u;
                        while (ind <= 14u && p[2u + ind] == ' ') ++ind;
                        constexpr std::string_view kName0 = reflect::field_names_v<ElemT>[0];
                        const size_t cpos = 2u + ind + kName0.size();
                        const std::string_view kv_sep =
                            (cpos + 1u < 64u && p[cpos] == ':' && p[cpos + 1u] == ' ') ? ": " : ":";
                        char fbuf[24]{}, nbuf[24]{};
                        fbuf[0] = '{'; fbuf[1] = '\n';
                        if (ind > 0u) std::memset(fbuf + 2u, ' ', ind);
                        nbuf[0] = '\n';
                        if (ind > 0u) std::memset(nbuf + 1u, ' ', ind);
                        constexpr PlainScalarSpec kSpec = Spec::kAllowQuotelessStrings
                            ? brace_detail::kQuotelessBracePlainSpec
                            : kQuotedScalarOnly;
                        RuntimeStructShape<ElemT, kSpec, kNewlineBraceStopLut> shape{};
                        shape.stamp(std::string_view(fbuf, 2u + ind), kv_sep, std::string_view(nbuf, 1u + ind));
                        if (shape.valid && match_wire_prefix(p, shape.fields[0])) [[likely]] {
                            size_t idx_local = arr.idx, seq_sz = arr.seq.size();
                            ElemT* seq_data = arr.seq.data();
                            bool dummy_u8 = false;
                            while (p < safe_end && match_wire_prefix(p, shape.fields[0])) {
                                const char* q = p;
                                bool ok_i = false;
                                if (idx_local < seq_sz) [[likely]] {
                                    ok_i = shape.try_decode(q, safe_end, arr.forbid_views, dummy_u8, seq_data[idx_local]);
                                } else {
                                    ElemT tmp{};
                                    if (shape.try_decode(q, safe_end, arr.forbid_views, dummy_u8, tmp)) [[likely]] {
                                        arr.seq.push_back(std::move(tmp));
                                        seq_sz = arr.seq.size(); seq_data = arr.seq.data(); ok_i = true;
                                    }
                                }
                                if (!ok_i) [[unlikely]] {
                                    if (idx_local < seq_sz) seq_data[idx_local] = ElemT{};
                                    break;
                                }
                                if (*q == ',') ++q;
                                if (*q != '\n') [[unlikely]] {
                                    if (idx_local < seq_sz) seq_data[idx_local] = ElemT{};
                                    break;
                                }
                                ++q;
                                while (q < safe_end && *q == ' ') ++q;
                                if (q >= safe_end || *q != '}') [[unlikely]] {
                                    if (idx_local < seq_sz) seq_data[idx_local] = ElemT{};
                                    break;
                                }
                                ++q;
                                if (*q == ']') {
                                    arr.idx = idx_local + 1u;
                                    cur.set_ptr(q + 1u);
                                    return true;
                                }
                                bool ok_sep = false;
                                if (*q == ',') { ++q; ok_sep = true; }
                                while (q < safe_end && (*q == ' ' || *q == '\n')) {
                                    if (*q == '\n') ok_sep = true;
                                    ++q;
                                }
                                if (*q == ']') {
                                    arr.idx = idx_local + 1u;
                                    cur.set_ptr(q + 1u);
                                    return true;
                                }
                                if (!ok_sep) [[unlikely]] {
                                    if (idx_local < seq_sz) seq_data[idx_local] = ElemT{};
                                    break;
                                }
                                ++idx_local;
                                p = q;
                            }
                            if (idx_local > arr.idx) [[likely]] {
                                arr.idx = idx_local;
                                cur.set_ptr(p);
                            }
                        }
                    }
                }
            }

            // General element loop (handles trailing commas, Hjson newline separators, and fallback tails)
            bool saw_nl = false;
            for (;;) {
                if constexpr (Spec::kAllowTrailingComma) {
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae, &saw_nl)) return false;
                    if (cur.consume_if(']')) return true;
                }
                if (cur.eof()) [[unlikely]] {
                    return cur.fail(ae, ErrorCode::UnexpectedEof, "unterminated array");
                }
                if (!arr.next_element([&](auto& esink, Error& ee) __attribute__((always_inline)) {
                        return parse_value(cur, esink, ee);
                    }, ae)) {
                    return false;
                }
                if (!Spec::kAllowNewlineSep) {
                    if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] { cur.advance(1u); continue; }
                    if (!cur.eof() && cur.peek_unchecked() == ']') [[likely]] { cur.advance(1u); return true; }
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae)) return false;
                    if (cur.consume_if(',')) continue;
                    if (cur.consume_if(']')) return true;
                    return cur.fail(ae, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected ',' or ']' in array");
                } else {
                    saw_nl = false;
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae, &saw_nl)) return false;
                    if (cur.consume_if(']')) return true;
                    if (cur.consume_if(',')) continue;
                    if (saw_nl) continue;
                    return cur.fail(ae, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected ',', newline, or ']' in array");
                }
            }
        }, err);

        cur.leave_depth();
        return ok;
    }

    template <typename Sink>
    [[nodiscard]] static FLEXSER_AINLINE bool parse_object(dsl::TextCursor& cur, Sink& sink, Error& err) {
        const size_t obj_off = cur.offset();
        if (!cur.enter_depth(err)) return false;
        cur.advance(1u); // '{'

        const bool ok = sink.enter_object(0u, obj_off, [&](auto& obj, Error& oe) -> bool {
            using ScopeT = std::remove_cvref_t<decltype(obj)>;
            if constexpr (ScopeT::kIsStructScope && !Spec::kAllowNewlineSep && !Spec::kAllowQuotelessStrings) {
                const auto st = obj.template try_parse_ordered_fields<kFirstKeySpec, kNextKeySpec>(
                    [&]<size_t K, size_t I, auto ent, auto plain_ent>(Error& ke) __attribute__((always_inline))
                        -> dialect::OrderedFieldStep {
                        if constexpr (K == 0u) {
                            if (!cur.eof() && cur.peek_unchecked() == '"') [[likely]] {
                                if constexpr (plain_ent.len > 0u) {
                                    if (cur.match_advance<plain_ent.len>(plain_ent.bytes.data())) [[likely]] {
                                        return dialect::OrderedFieldStep::Matched;
                                    }
                                }
                                return dialect::OrderedFieldStep::FallbackMidPair;
                            }
                            if (!dsl::skip_trivia<Spec::kTrivia>(cur, ke)) return dialect::OrderedFieldStep::Error;
                            if (cur.consume_if('}')) return dialect::OrderedFieldStep::EarlyEnd;
                            if (cur.eof()) {
                                ke = Error{ErrorCode::UnexpectedEof, cur.offset(), "unclosed object"};
                                return dialect::OrderedFieldStep::Error;
                            }
                            if constexpr (plain_ent.len > 0u) {
                                if (cur.match_advance<plain_ent.len>(plain_ent.bytes.data())) [[likely]] {
                                    if (!cur.eof() && cur.peek_unchecked() == ' ') cur.advance(1u);
                                    return dialect::OrderedFieldStep::Matched;
                                }
                            }
                            if constexpr (Spec::kKeyMode != BraceKeyMode::DoubleQuotedOnly) {
                                constexpr auto& bare_ent = PreFormattedKeys<typename ScopeT::struct_type, kBareFirstKeySpec>::kEntries[I];
                                if constexpr (bare_ent.len > 0u) {
                                    if (cur.match_advance<bare_ent.len>(bare_ent.bytes.data())) {
                                        if (!cur.eof() && cur.peek_unchecked() == ' ') cur.advance(1u);
                                        return dialect::OrderedFieldStep::Matched;
                                    }
                                }
                            }
                            return dialect::OrderedFieldStep::FallbackMidPair;
                        } else {
                            if constexpr (ent.len > 0u) {
                                if (cur.match_advance<ent.len>(ent.bytes.data())) [[likely]] {
                                    return dialect::OrderedFieldStep::Matched;
                                }
                            }
                            if (!dsl::skip_trivia<Spec::kTrivia>(cur, ke)) return dialect::OrderedFieldStep::Error;
                            if (cur.consume_if('}')) return dialect::OrderedFieldStep::EarlyEnd;
                            if (!cur.consume_if(',')) {
                                ke = Error{cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                           cur.offset(), "expected ',' or '}' in object"};
                                return dialect::OrderedFieldStep::Error;
                            }
                            if (!dsl::skip_trivia<Spec::kTrivia>(cur, ke)) return dialect::OrderedFieldStep::Error;
                            if constexpr (Spec::kAllowTrailingComma) {
                                if (cur.consume_if('}')) return dialect::OrderedFieldStep::EarlyEnd;
                            }
                            if constexpr (plain_ent.len > 0u) {
                                if (cur.match_advance<plain_ent.len>(plain_ent.bytes.data())) [[likely]] {
                                    if (!cur.eof() && cur.peek_unchecked() == ' ') cur.advance(1u);
                                    return dialect::OrderedFieldStep::Matched;
                                }
                            }
                            if constexpr (Spec::kKeyMode != BraceKeyMode::DoubleQuotedOnly) {
                                constexpr auto& bare_ent = PreFormattedKeys<typename ScopeT::struct_type, kBareFirstKeySpec>::kEntries[I];
                                if constexpr (bare_ent.len > 0u) {
                                    if (cur.match_advance<bare_ent.len>(bare_ent.bytes.data())) {
                                        if (!cur.eof() && cur.peek_unchecked() == ' ') cur.advance(1u);
                                        return dialect::OrderedFieldStep::Matched;
                                    }
                                }
                            }
                            return dialect::OrderedFieldStep::FallbackMidPair;
                        }
                    },
                    [&](auto& fsink, Error& fe) __attribute__((always_inline)) -> bool {
                        using FTarget = typename std::remove_cvref_t<decltype(fsink)>::target_type;
                        if (!cur.eof()) [[likely]] {
                            const char fc = cur.peek_unchecked();
                            if constexpr (std::same_as<FTarget, std::string_view> || std::same_as<FTarget, std::string>) {
                                if (fc == '"') [[likely]] {
                                    cur.advance(1u);
                                    return dsl::scan_quoted<Spec::kQuote, '"'>(cur, fsink, fe);
                                }
                            } else if constexpr (std::is_arithmetic_v<FTarget> && !std::same_as<FTarget, bool>) {
                                if (fc == '-' || static_cast<uint8_t>(fc - '0') <= 9u) [[likely]] {
                                    return dsl::scan_number<Spec::kNum>(cur, fsink, fe);
                                }
                            } else if constexpr (std::same_as<FTarget, bool>) {
                                if ((fc == 't' || fc == 'f') && cur.in_safe_zone()) [[likely]] {
                                    const char* const bp = cur.ptr();
                                    const bool is_t = (fc == 't');
                                    const uint64_t w = flexser::detail::load_u64_le(bp);
                                    const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
                                    const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
                                    const size_t adv = is_t ? 4u : 5u;
                                    if (((w ^ exp_w) & msk_w) == 0ULL &&
                                        Spec::kNum.stop_lut[static_cast<uint8_t>(bp[adv])]) [[likely]] {
                                        cur.advance(adv);
                                        return fsink.on_bool(is_t, cur.offset() - adv, fe);
                                    }
                                }
                            } else if constexpr (reflect::ReflectableAggregate<FTarget>) {
                                if (fc == '{') [[likely]] {
                                    return parse_object(cur, fsink, fe);
                                }
                            }
                        }
                        return parse_value(cur, fsink, fe);
                    },
                    oe);

                if (st == dialect::OrderedFieldStep::EarlyEnd) return true;
                if (st == dialect::OrderedFieldStep::Error) return false;
                if (st == dialect::OrderedFieldStep::Matched) [[likely]] {
                    if (!cur.eof() && cur.peek_unchecked() == '}') [[likely]] {
                        cur.advance(1u);
                        return true;
                    }
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, oe)) return false;
                    if (cur.consume_if('}')) return true;
                    if (!cur.consume_if(',')) {
                        return cur.fail(oe, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                        "expected ',' or '}' after object fields");
                    }
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, oe)) return false;
                    if constexpr (Spec::kAllowTrailingComma) {
                        if (cur.consume_if('}')) return true;
                    }
                }
                return parse_general_members(cur, obj, /*braceless=*/false, obj_off, oe);
            } else {
                if constexpr (Spec::kTrivia.is_pure_ws4()) {
                    if (!cur.eof() && cur.peek_unchecked() == '}') { cur.advance(1u); return true; }
                    cur.skip_ws();
                    if (cur.consume_if('}')) return true;
                } else {
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, oe)) return false;
                    if (cur.consume_if('}')) return true;
                }
                return parse_general_members(cur, obj, /*braceless=*/false, obj_off, oe);
            }
        }, err);

        cur.leave_depth();
        return ok;
    }

    template <typename ObjScope>
    [[nodiscard]] static bool parse_general_members(
        dsl::TextCursor& cur, ObjScope& obj, bool braceless, size_t open_off, Error& err) {
        std::string key_scratch;
        bool saw_nl = true;
        for (;;) {
            if constexpr (!Spec::kTrivia.is_pure_ws4()) {
                if (!dsl::skip_trivia<Spec::kTrivia>(cur, err, &saw_nl)) return false;
                if (braceless) {
                    if (cur.eof()) return true;
                } else if constexpr (Spec::kAllowTrailingComma) {
                    if (cur.consume_if('}')) return true;
                }
            }
            if (cur.eof()) [[unlikely]] {
                err = Error{ErrorCode::UnexpectedEof, open_off, "unclosed object"};
                return false;
            }

            if constexpr (Spec::kKeyMode == BraceKeyMode::DoubleQuotedOnly) {
                if (cur.peek_unchecked() != '"') [[unlikely]] {
                    return cur.fail(err, ErrorCode::InvalidSyntax, "expected quoted key in object");
                }
                cur.advance(1u);
                if (!scan_quoted_key_and_dispatch<'"'>(cur, obj, err)) return false;
            } else {
                const char kc = cur.peek_unchecked();
                if (kc == '"') {
                    cur.advance(1u);
                    if (!scan_quoted_key_and_dispatch<'"'>(cur, obj, err)) return false;
                } else if (Spec::kQuote.allow_single_quote && kc == '\'') {
                    cur.advance(1u);
                    if (!scan_quoted_key_and_dispatch<'\''>(cur, obj, err)) return false;
                } else if constexpr (Spec::kKeyMode == BraceKeyMode::EcmaIdentOrQuoted) {
                    dsl::StringToken ktok{};
                    if (!brace_detail::scan_ecma_ident_key(cur, ktok, key_scratch, err)) return false;
                    if (!consume_colon_after_key(cur, err)) return false;
                    if (!obj.on_key(ktok,
                                    [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                                    [&](Error& se) { return skip_value(cur, se); },
                                    err)) return false;
                } else {
                    dsl::StringToken ktok{};
                    if (!brace_detail::scan_hjson_quoteless_key(cur, ktok, err)) return false;
                    if (!consume_colon_after_key(cur, err)) return false;
                    if (!obj.on_key(ktok,
                                    [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                                    [&](Error& se) { return skip_value(cur, se); },
                                    err)) return false;
                }
            }

            if constexpr (!Spec::kAllowNewlineSep) {
                if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] {
                    cur.advance(1u);
                    if constexpr (Spec::kTrivia.is_pure_ws4()) {
                        if (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked()) <= 0x20u) cur.skip_ws();
                    }
                    continue;
                }
                if (!cur.eof() && cur.peek_unchecked() == '}') [[likely]] {
                    cur.advance(1u);
                    return true;
                }
                if (!dsl::skip_trivia<Spec::kTrivia>(cur, err)) return false;
                if (cur.consume_if(',')) {
                    if constexpr (Spec::kTrivia.is_pure_ws4()) cur.skip_ws();
                    continue;
                }
                if (cur.consume_if('}')) return true;
                return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected ',' or '}' in object");
            } else {
                saw_nl = false;
                if (!dsl::skip_trivia<Spec::kTrivia>(cur, err, &saw_nl)) return false;
                if (braceless) {
                    if (cur.eof()) return true;
                } else {
                    if (cur.consume_if('}')) return true;
                }
                if (cur.consume_if(',')) continue;
                if (saw_nl) continue;
                return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected ',', newline, or '}' in object");
            }
        }
    }

    [[nodiscard]] static FLEXSER_AINLINE bool consume_colon_after_key(dsl::TextCursor& cur, Error& err) noexcept {
        if (!cur.eof() && cur.peek_unchecked() == ':') [[likely]] {
            cur.advance(1u);
            return true;
        }
        if (!dsl::skip_trivia<Spec::kTrivia>(cur, err)) return false;
        if (cur.consume_if(':')) return true;
        return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        "expected ':' after object key");
    }

    template <char QuoteChar, typename ObjScope>
    [[nodiscard]] static bool scan_quoted_key_and_dispatch(dsl::TextCursor& cur, ObjScope& obj, Error& err) {
        const char* const start = cur.ptr();
        const size_t start_raw_off = cur.raw_offset();
        const char* const safe_end = cur.safe_end_ptr();
        const char* const end = cur.end_ptr();
        const char* resume = start;

        if (resume < safe_end) [[likely]] {
            const bool chk_u8 = cur.validate_utf8();
            for (int iter = 0; iter < 5 && resume < safe_end; ++iter) {
                const uint64_t w = flexser::detail::load_u64_le(resume);
                const uint64_t m = chk_u8
                    ? simd::quote_bs_ctrl_hi_mask_u64<static_cast<uint8_t>(QuoteChar)>(w)
                    : simd::quote_bs_ctrl_mask_u64<static_cast<uint8_t>(QuoteChar)>(w);
                if (m == 0ULL) [[likely]] { resume += 8u; continue; }
                resume += static_cast<size_t>(std::countr_zero(m) >> 3);
                const uint8_t ch = static_cast<uint8_t>(*resume);
                if (ch == static_cast<uint8_t>(QuoteChar)) [[likely]] {
                    const size_t len = static_cast<size_t>(resume - start);
                    cur.set_ptr(resume + 1u);
                    if (!consume_colon_after_key(cur, err)) return false;
                    const dsl::StringToken ktok{std::string_view(start, len), dsl::StringOrigin::InputBorrowed,
                                                cur.bom_offset() + start_raw_off};
                    return obj.on_key(ktok,
                                      [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                                      [&](Error& se) { return skip_value(cur, se); },
                                      err);
                }
                if (ch >= 0x80u) [[likely]] {
                    if (!simd::step_utf8_run(resume, end)) [[unlikely]] {
                        err = Error{ErrorCode::InvalidUtf8,
                                    cur.bom_offset() + static_cast<size_t>(resume - cur.base_ptr()),
                                    "invalid UTF-8 in object key"};
                        return false;
                    }
                    continue;
                }
                if (ch < 0x20u && !escape::is_allowed_raw_ctrl(ch, Spec::kQuote.escape_flags)) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax,
                                cur.bom_offset() + static_cast<size_t>(resume - cur.base_ptr()),
                                "unescaped control character in object key"};
                    return false;
                }
                break;
            }
        }

        uint32_t dummy_aoff = 0;
        const char* out_data = nullptr;
        size_t out_len = 0;
        bool escaped = false;
        const char* after_q = nullptr;
        size_t eoff = 0;
        const ErrorCode ec = dsl::detail::scan_or_unescape_quoted_wide(
            start, resume, cur.end_ptr(), QuoteChar, Spec::kQuote.escape_flags,
            cur.validate_utf8(), false, true,
            nullptr, nullptr, dummy_aoff,
            out_data, out_len, escaped, after_q, eoff, cur.base_ptr());
        if (ec != ErrorCode::Ok) [[unlikely]] {
            err = Error{ec, cur.bom_offset() + eoff, "invalid object key"};
            return false;
        }
        cur.set_ptr(after_q);
        if (!consume_colon_after_key(cur, err)) return false;
        const dsl::StringToken ktok{std::string_view(out_data, out_len),
                                    escaped ? dsl::StringOrigin::ScratchUnescaped : dsl::StringOrigin::InputBorrowed,
                                    cur.bom_offset() + start_raw_off};
        return obj.on_key(ktok,
                          [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                          [&](Error& se) { return skip_value(cur, se); },
                          err);
    }
};

// ============================================================================
// `BraceEmitterBase` — Shared Delimited-Tree Emitter & Fast-Batch Struct Writer
// ============================================================================
template <bool AllowInfNanLiterals = false, bool LinearDomWrite = false>
struct BraceEmitterBase {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = true;
    static constexpr bool kPreservesDecimalText = true;
    static constexpr bool kHasFastBatchEmit = true;
    static constexpr bool kSkipLeadingCommaOnFirstKey = true;
    static constexpr bool kLinearBraceDomWrite = LinearDomWrite;
    static constexpr KeyFrameSpec kWriteKeySpec{",", ":", '"', nullptr, KeyLenMode::None};

    static FLEXSER_AINLINE void emit_null(flexser::detail::ByteSink& sink) { sink.put_raw("null", 4u); }
    static FLEXSER_AINLINE void emit_bool(flexser::detail::ByteSink& sink, bool v) { sink.put_bool(v); }
    static FLEXSER_AINLINE void emit_i64(flexser::detail::ByteSink& sink, int64_t v) { sink.put_i64(v); }
    static FLEXSER_AINLINE void emit_u64(flexser::detail::ByteSink& sink, uint64_t v) { sink.put_u64(v); }
    static FLEXSER_AINLINE void emit_f64(flexser::detail::ByteSink& sink, double v) {
        if constexpr (AllowInfNanLiterals) {
            if (std::isnan(v)) { sink.put_raw("NaN", 3u); return; }
            if (std::isinf(v)) {
                if (v < 0.0) sink.put_raw("-Infinity", 9u);
                else sink.put_raw("Infinity", 8u);
                return;
            }
        }
        sink.put_f64<num::FloatStyle::Shortest>(v);
    }
    static FLEXSER_AINLINE void emit_string(flexser::detail::ByteSink& sink, std::string_view s) {
        sink.put_double_quoted(s);
    }
    static FLEXSER_AINLINE void emit_bytes(flexser::detail::ByteSink& sink, std::span<const std::byte> b) {
        sink.put_char('[');
        for (size_t i = 0; i < b.size(); ++i) {
            if (i > 0u) sink.put_char(',');
            sink.put_u64(static_cast<uint8_t>(b[i]));
        }
        sink.put_char(']');
    }

    static FLEXSER_AINLINE void begin_array(flexser::detail::ByteSink& sink, size_t) { sink.put_char('['); }
    static FLEXSER_AINLINE void before_element(flexser::detail::ByteSink& sink, size_t idx) {
        if (idx > 0u) sink.put_char(',');
    }
    static FLEXSER_AINLINE void end_array(flexser::detail::ByteSink& sink) { sink.put_char(']'); }

    static FLEXSER_AINLINE void begin_object(flexser::detail::ByteSink& sink, size_t) { sink.put_char('{'); }
    static FLEXSER_AINLINE void emit_key(flexser::detail::ByteSink& sink, std::string_view k, size_t idx) {
        if (idx > 0u) sink.put_char(',');
        sink.put_double_quoted(k);
        sink.put_char(':');
    }
    static FLEXSER_AINLINE void end_object(flexser::detail::ByteSink& sink) { sink.put_char('}'); }

    template <typename F>
    static FLEXSER_AINLINE size_t fast_field_max_bytes(const F& v) noexcept {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) return 5u;
        else if constexpr (std::is_integral_v<Clean>) return 24u;
        else if constexpr (std::is_floating_point_v<Clean>) return 40u;
        else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) return v.size() * 4u + 4u;
        else return std::string_view(v).size() + 4u;
    }

    static FLEXSER_AINLINE void write_begin_object_unchecked(char*& __restrict p, size_t) noexcept { *p++ = '{'; }
    static FLEXSER_AINLINE void write_end_object_unchecked(char*& __restrict p) noexcept { *p++ = '}'; }
    static FLEXSER_AINLINE void write_elem_sep_unchecked(char*& __restrict p) noexcept { *p++ = ','; }

    template <typename F>
    static FLEXSER_AINLINE void write_fast_scalar_unchecked(
        flexser::detail::ByteSink& sink, char*& __restrict p, const F& v, size_t remaining_bound) {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) {
            if (v) { std::memcpy(p, "true", 4u); p += 4; }
            else   { std::memcpy(p, "false", 5u); p += 5; }
        } else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
            p = num::write_i64_radix100(p, static_cast<int64_t>(v));
        } else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
            p = num::write_u64_radix100(p, static_cast<uint64_t>(v));
        } else if constexpr (std::is_floating_point_v<Clean>) {
            if constexpr (AllowInfNanLiterals) {
                if (std::isnan(v)) [[unlikely]] { std::memcpy(p, "NaN", 3u); p += 3; return; }
                if (std::isinf(v)) [[unlikely]] {
                    if (v < 0.0) { std::memcpy(p, "-Infinity", 9u); p += 9; }
                    else { std::memcpy(p, "Infinity", 8u); p += 8; }
                    return;
                }
            }
            p = num::format_f64_into<num::FloatStyle::Shortest>(p, p + 40, v);
        } else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) {
            *p++ = '[';
            for (size_t i = 0; i < v.size(); ++i) {
                if (i > 0u) *p++ = ',';
                p = num::write_u64_radix100(p, static_cast<uint8_t>(v[i]));
            }
            *p++ = ']';
        } else {
            const std::string_view sv(v);
            *p++ = '"';
            const size_t hit = simd::copy_escaped_fast(sv.data(), sv.size(), p);
            p += hit;
            if (hit == sv.size()) [[likely]] {
                *p++ = '"';
            } else {
                sink.set_raw_cursor(p);
                sink.put_backslash_escaped(sv.substr(hit));
                sink.put_char('"');
                if (remaining_bound > 0u) sink.ensure(remaining_bound);
                p = sink.raw_cursor();
            }
        }
    }
};

} // namespace flexser::core
