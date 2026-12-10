// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/brace_engine.hpp — Parameterized Delimited-Tree Engine (`BraceDialect`)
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
    DoubleQuotedOnly = 0,
    EcmaIdentOrQuoted = 1,
    HjsonQuoteless = 2,
};

struct BraceParseOptions {
    bool validate_utf8 = true;
    uint32_t max_depth = 512;
};

namespace brace_detail {

// Exact worst-case TapeNode upper bound for any valid or unclosed JSON input:
// up to `d <= min(len, max_depth)` unclosed containers (1B/node) + `(len - d)/2` closed nodes + root/slack.
inline constexpr size_t BRACE_DOM_SAFE_MARGIN = 72u;
inline constexpr size_t BRACE_SWAR_QUOTED_SCAN_BYTES = 64u;
inline constexpr size_t BRACE_UNESCAPE_INLINE_BUF_BYTES = 2048u;
inline constexpr size_t BRACE_UNESCAPE_INLINE_PREFIX_LIMIT = 1500u;
inline constexpr size_t BRACE_UNESCAPE_INLINE_ESC_LIMIT = 1980u;
inline constexpr size_t BRACE_UNESCAPE_INLINE_W16_MAX = 2016u;
inline constexpr size_t BRACE_UNESCAPE_INLINE_W8_MAX = 2032u;
inline constexpr size_t BRACE_UNESCAPE_INLINE_W1_LIMIT = 2040u;

[[nodiscard]] constexpr size_t max_brace_tape_nodes(size_t len, uint32_t max_depth) noexcept {
    const size_t unclosed = (len < max_depth) ? len : static_cast<size_t>(max_depth);
    return ((len + unclosed) / 2u) + 16u;
}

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
    if (b == 0xC2u) return cur.remaining() >= 2u && static_cast<uint8_t>(cur.ptr()[1]) == 0xA0u;
    if (cur.remaining() < 3u) return false;
    const uint8_t b1 = static_cast<uint8_t>(cur.ptr()[1]);
    const uint8_t b2 = static_cast<uint8_t>(cur.ptr()[2]);
    if (b == 0xE2u) {
        return (b1 == 0x80u && ((b2 >= 0x80u && b2 <= 0x8Au) || b2 == 0xA8u || b2 == 0xA9u || b2 == 0xAFu)) ||
               (b1 == 0x81u && b2 == 0x9Fu);
    }
    return (b == 0xE3u && b1 == 0x80u && b2 == 0x80u) || (b == 0xEFu && b1 == 0xBBu && b2 == 0xBFu);
}

[[nodiscard]] inline bool scan_ecma_ident_key(
    dsl::TextCursor& cur, dsl::StringToken& out, std::string& scratch, Error& err) {
    const size_t start_off = cur.offset();
    const char* const start = cur.ptr();
    if (cur.eof()) return cur.fail(err, ErrorCode::InvalidSyntax, "expected object key");
    const char c0 = cur.peek_unchecked();
    if (c0 != '\\' && !is_ecma_ident_start(c0) && (static_cast<uint8_t>(c0) < 0x80u || is_unicode_ws_at(cur))) {
        return cur.fail(err, ErrorCode::InvalidSyntax, "invalid unquoted identifier key start");
    }
    bool has_escape = false;
    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (is_ecma_ident_cont(c) || (static_cast<uint8_t>(c) >= 0x80u && !is_unicode_ws_at(cur))) {
            if (has_escape) scratch.push_back(c);
            cur.advance();
            continue;
        }
        if (c != '\\') break;
        if (!has_escape) {
            scratch.assign(start, static_cast<size_t>(cur.ptr() - start));
            has_escape = true;
        }
        uint32_t u = 0;
        if (cur.remaining() < 6u || cur.ptr()[1] != 'u' ||
            !escape::parse_hex4(cur.ptr() + 2u, u) || !escape::append_utf8(scratch, u)) {
            return cur.fail(err, ErrorCode::InvalidEscape, "invalid \\uXXXX in identifier key");
        }
        cur.advance(6u);
    }
    const std::string_view sv = has_escape
        ? std::string_view(scratch)
        : std::string_view(start, static_cast<size_t>(cur.ptr() - start));
    if (sv.empty()) return cur.fail(err, ErrorCode::InvalidSyntax, "empty identifier key");
    out = dsl::StringToken{sv, has_escape ? dsl::StringOrigin::ScratchUnescaped : dsl::StringOrigin::InputBorrowed, start_off};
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

    cur.advance(3u);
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
            for (size_t col = 0; col < indent_col && !cur.eof() &&
                                 (cur.peek_unchecked() == ' ' || cur.peek_unchecked() == '\t'); ++col) {
                cur.advance();
            }
            at_line_start = false;
            continue;
        }
        const char c = cur.peek_unchecked();
        cur.advance();
        if (c == '\r') (void)cur.consume_if('\n');
        if (c == '\r' || c == '\n') {
            scratch.push_back('\n');
            at_line_start = true;
        } else {
            scratch.push_back(c);
        }
    }
    err = Error{ErrorCode::UnclosedQuote, open_off, "unterminated ''' multiline string"};
    return false;
}

[[nodiscard]] inline bool followed_by_hjson_scalar_end(const char* p, const char* end) noexcept {
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    if (p >= end) return true;
    const char c = *p;
    return c == ',' || c == ']' || c == '}' || c == '\n' || c == '\r' || c == '#' ||
           (c == '/' && (p + 1 < end) && (p[1] == '/' || p[1] == '*'));
}

template <uint8_t QuoteByte>
[[nodiscard]] FLEXSER_AINLINE bool try_read_quoted_string_reg(
    const char*& __restrict q, bool chk_u8, bool forbid_views, std::string_view& out_sv) noexcept {
    const char* const s0 = ++q;
    uint64_t hi_acc = 0ULL;
    for (size_t off = 0; off < BRACE_SWAR_QUOTED_SCAN_BYTES; off += 8u) {
        const uint64_t w = flexser::detail::load_u64_le(s0 + off);
        const uint64_t m = simd::quote_bs_ctrl_mask_u64<QuoteByte>(w);
        if (m == 0ULL) [[likely]] { if (chk_u8) hi_acc |= w; continue; }
        const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
        if (chk_u8 && in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
        const size_t hit = off + in_w;
        if (static_cast<uint8_t>(s0[hit]) != QuoteByte || (hit > 0u && forbid_views)) [[unlikely]] return false;
        if (chk_u8 && (hi_acc & 0x8080808080808080ULL) != 0ULL && !simd::is_valid_utf8_l1(s0, hit)) [[unlikely]]
            return false;
        out_sv = hit == 0u ? std::string_view{} : std::string_view(s0, hit);
        q = s0 + hit + 1u;
        return true;
    }
    return false;
}

template <uint8_t QuoteByte>
[[nodiscard]] FLEXSER_AINLINE bool try_read_quoted_owned_reg(
    const char*& __restrict q, const char* const end, uint8_t esc_flags, bool chk_u8, std::string& fref) {
    const char* probe = q;
    std::string_view sv{};
    if (try_read_quoted_string_reg<QuoteByte>(probe, chk_u8, false, sv)) [[likely]] {
        (void)assign_clean_slice_reg(sv.data(), static_cast<uint32_t>(sv.size()), false, fref);
        q = probe;
        return true;
    }
    const char* const s0 = q + 1u;
    uint32_t dummy_aoff = 0u;
    const char* out_data = nullptr;
    const char* after_q = nullptr;
    size_t out_len = 0, eoff = 0;
    bool escaped = false;
    if (dsl::detail::scan_or_unescape_quoted_wide(
            s0, s0, end, static_cast<char>(QuoteByte), esc_flags,
            chk_u8, false, true, nullptr, &fref, dummy_aoff,
            out_data, out_len, escaped, after_q, eoff, s0) != ErrorCode::Ok) [[unlikely]] {
        return false;
    }
    if (!escaped) (void)assign_clean_slice_reg(out_data, static_cast<uint32_t>(out_len), false, fref);
    q = after_q;
    return true;
}

[[nodiscard]] inline bool is_quoteless_brace_plain_string(const char* s0, uint32_t len) noexcept {
    const char c0 = *s0;
    if (static_cast<uint8_t>(c0 - '0') <= 9u || c0 == '-') [[unlikely]] return false;
    if (len == 4u && (c0 == 't' || c0 == 'n')) {
        const uint32_t w = flexser::detail::load_u32_le(s0);
        return w != flexser::detail::load_u32_le("true") && w != flexser::detail::load_u32_le("null");
    }
    return !(len == 5u && c0 == 'f' && flexser::detail::load_u32_le(s0 + 1u) == flexser::detail::load_u32_le("alse"));
}

inline constexpr PlainScalarSpec kQuotelessBracePlainSpec{
    true, 0x2Fu, &is_quoteless_brace_plain_string
};

} // namespace brace_detail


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

    static constexpr size_t kSafeFieldMargin = 64u;
    static_assert(kSafeFieldMargin >= core::MAX_FRAMED_KEY_BYTES + 2u,
                  "BraceDialect::kSafeFieldMargin must cover PreFormattedKeys + quote/space lead");

    template <size_t>
    [[nodiscard]] static FLEXSER_AINLINE bool try_open_struct_reg(
        const char*& __restrict q, const char* const, const char* const) noexcept {
        if (*q != '{') [[unlikely]] return false;
        ++q;
        return true;
    }

    template <size_t>
    [[nodiscard]] static FLEXSER_AINLINE bool try_close_struct_reg(
        const char*& __restrict q, const char* const end) noexcept {
        if (q >= end || *q != '}') [[unlikely]] return false;
        ++q;
        return true;
    }

    template <size_t K, size_t I, typename AggT>
    [[nodiscard]] static FLEXSER_AINLINE bool try_match_alt_key_reg(
        const char*& __restrict q, const char* const) noexcept {
        if constexpr (Spec::kKeyMode == BraceKeyMode::DoubleQuotedOnly) {
            return false;
        } else {
            constexpr auto& ent = (K == 0u)
                ? PreFormattedKeys<AggT, kBareFirstKeySpec>::kEntries[I]
                : PreFormattedKeys<AggT, kBareNextKeySpec>::kEntries[I];
            if constexpr (ent.len == 0u) return false;
            else {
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
            const bool ok = kIsStrictJson
                ? dsl::scan_safe_f64<dsl::kDefaultStopLut>(q, dv)
                : dsl::scan_safe_f64<Spec::kNum.stop_lut>(q, dv);
            if (!ok || (std::same_as<ArithT, float> && !std::isfinite(static_cast<float>(dv)))) [[unlikely]]
                return false;
            out = static_cast<ArithT>(dv);
            return true;
        } else if constexpr (kIsStrictJson) {
            return num::detail::scan_swar_int<dsl::kDefaultStopLut>(q, out);
        } else {
            return num::detail::scan_swar_int<Spec::kNum.stop_lut>(q, out);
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
        const char*& __restrict q, const char* const, const char* const end,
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
            if (((w ^ exp_w) & msk_w) != 0ULL || !is_num_stop(q[adv])) [[unlikely]] return false;
            fref = is_t;
            q += adv;
            return true;
        } else if constexpr (std::is_arithmetic_v<F>) {
            return try_read_arith_no_ws(q, fref);
        } else if constexpr (std::same_as<F, std::string_view>) {
            if (*q == '"') [[likely]] return brace_detail::try_read_quoted_string_reg<uint8_t('"')>(q, chk_u8, forbid_views, fref);
            if constexpr (Spec::kQuote.allow_single_quote) {
                if (*q == '\'') return brace_detail::try_read_quoted_string_reg<uint8_t('\'')>(q, chk_u8, forbid_views, fref);
            }
            return false;
        } else if constexpr (std::same_as<F, std::string>) {
            if (*q == '"') [[likely]] return brace_detail::try_read_quoted_owned_reg<uint8_t('"')>(q, end, Spec::kQuote.escape_flags, chk_u8, fref);
            if constexpr (Spec::kQuote.allow_single_quote) {
                if (*q == '\'') return brace_detail::try_read_quoted_owned_reg<uint8_t('\'')>(q, end, Spec::kQuote.escape_flags, chk_u8, fref);
            }
            return false;
        } else {
            return false;
        }
    }

    [[nodiscard]] static FLEXSER_AINLINE bool skip_value(dsl::TextCursor& cur, Error& err) {
        dialect::ValidateSink vs{};
        return parse_value(cur, vs, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_value(dsl::TextCursor& cur, Sink& sink, Error& err) {
        if constexpr (Spec::kTrivia.is_pure_ws4()) {
            if (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked()) <= 0x20u) cur.skip_ws();
        } else if (!dsl::skip_trivia<Spec::kTrivia>(cur, err)) {
            return false;
        }
        if (cur.eof()) [[unlikely]] return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in value");
        const char c = cur.peek_unchecked();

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
                return brace_detail::scan_triple_single_multiline(cur, tok, scratch, err) && sink.on_string(tok, err);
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
            if (c == 't' || c == 'f') {
                const size_t off = cur.offset();
                const bool is_t = (c == 't');
                const size_t adv = is_t ? 4u : 5u;
                const bool ok = cur.in_safe_zone()
                    ? (((flexser::detail::load_u64_le(cur.ptr()) ^ (is_t ? 0x65757274ULL : 0x65736C6166ULL)) &
                        (is_t ? 0xFFFFFFFFULL : 0xFFFFFFFFFFULL)) == 0ULL &&
                       Spec::kNum.stop_lut[static_cast<uint8_t>(cur.ptr()[adv])])
                    : ((is_t ? cur.match_advance<4u>("true") : cur.match_advance<5u>("false")) &&
                       (cur.eof() || Spec::kNum.stop_lut[static_cast<uint8_t>(cur.peek_unchecked())]));
                if (!ok) [[unlikely]] { err = Error{ErrorCode::InvalidSyntax, off, "invalid boolean literal"}; return false; }
                if (cur.offset() == off) cur.advance(adv);
                return sink.on_bool(is_t, off, err);
            }
            if (c == 'n') {
                const size_t off = cur.offset();
                if (!cur.match_advance<4u>("null") ||
                    (!cur.eof() && !Spec::kNum.stop_lut[static_cast<uint8_t>(cur.peek_unchecked())])) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, off, "invalid null literal"};
                    return false;
                }
                return sink.on_null(off, err);
            }
            if (c == '-' || static_cast<uint8_t>(c - '0') <= 9u ||
                (Spec::kNum.allow_plus && c == '+') ||
                (Spec::kNum.allow_leading_dot && c == '.') ||
                (Spec::kNum.allow_inf_nan && (c == 'I' || c == 'N'))) {
                return dsl::scan_number<Spec::kNum>(cur, sink, err);
            }
            if (cur.validate_utf8() && static_cast<uint8_t>(c) >= 0x80u &&
                utf8::valid_up_to(std::string_view(cur.ptr(), cur.remaining())) == 0u) {
                return cur.fail(err, ErrorCode::InvalidUtf8, "invalid UTF-8 byte");
            }
            return cur.fail(err, ErrorCode::InvalidSyntax, "unexpected character in value");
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
                    return parse_general_members(cur, obj, true, open_off, oe);
                }, err);
            }
        }
        if (!parse_value(cur, sink, err) || !dsl::skip_trivia<Spec::kTrivia>(cur, err)) return false;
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
        if (c0 == '-' || static_cast<uint8_t>(c0 - '0') <= 9u) {
            const char* q = p;
            while (q < end && (static_cast<uint8_t>(*q - '0') <= 9u || *q == '-' || *q == '+' ||
                               *q == '.' || *q == 'e' || *q == 'E')) {
                ++q;
            }
            const auto nk = num::detail::scan_strict_decimal(p, static_cast<size_t>(q - p));
            if (nk != num::NumLexKind::Invalid && brace_detail::followed_by_hjson_scalar_end(q, end)) {
                cur.set_ptr(q);
                return sink.on_number(
                    dsl::NumberToken{std::string_view(p, static_cast<size_t>(q - p)), start_off,
                                     nk == num::NumLexKind::Float ? NodeKind::Float : NodeKind::Int},
                    err);
            }
        }
        while (!cur.eof() && cur.peek_unchecked() != '\n' && cur.peek_unchecked() != '\r') cur.advance();
        size_t slen = static_cast<size_t>(cur.ptr() - p);
        while (slen > 0u && (p[slen - 1u] == ' ' || p[slen - 1u] == '\t')) --slen;
        return sink.on_string(dsl::StringToken{std::string_view(p, slen), dsl::StringOrigin::InputBorrowed, start_off}, err);
    }

    [[nodiscard]] static bool looks_like_braceless_root(dsl::TextCursor probe) noexcept {
        if (probe.eof()) return false;
        const char c = probe.peek_unchecked();
        if (c == '{' || c == '[' || (c == '\'' && probe.remaining() >= 3u && probe.ptr()[1] == '\'' && probe.ptr()[2] == '\''))
            return false;
        Error dummy{};
        if (c == '"' || c == '\'') {
            probe.advance(1u);
            dialect::ValidateSink vs{};
            if (!dsl::scan_quoted_with<Spec::kQuote>(probe, c, vs, dummy)) return false;
        } else {
            dsl::StringToken ktok{};
            if (!brace_detail::scan_hjson_quoteless_key(probe, ktok, dummy)) return false;
        }
        return dsl::skip_trivia<Spec::kTrivia>(probe, dummy) && probe.consume_if(':');
    }

    template <typename Sink>
    [[nodiscard]] static FLEXSER_AINLINE bool parse_array(dsl::TextCursor& cur, Sink& sink, Error& err) {
        const size_t arr_off = cur.offset();
        if (!cur.enter_depth(err)) return false;
        cur.advance(1u);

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
            bool saw_nl = false;
            if constexpr (ArrScopeT::kIsContiguousArithScope && !Spec::kAllowNewlineSep && !Spec::kAllowQuotelessStrings) {
                using ElemT = typename ArrScopeT::elem_type;
                const char* p = cur.ptr();
                const char* const safe_end = cur.safe_end_ptr();
                while (p < safe_end) {
                    const char* q = p;
                    ElemT val{};
                    if (!try_read_arith_reg(q, safe_end, val)) break;
                    if (arr.idx < arr.seq.size()) arr.seq[arr.idx++] = val;
                    else { arr.seq.push_back(val); ++arr.idx; }
                    p = q;
                    if (*p == ',') [[likely]] { ++p; continue; }
                    if (*p == ']') [[likely]] { cur.set_ptr(p + 1u); return true; }
                    cur.set_ptr(p);
                    goto after_elem;
                }
                cur.set_ptr(p);
            } else if constexpr (ArrScopeT::kIsNestedArithVecScope && !Spec::kAllowNewlineSep && !Spec::kAllowQuotelessStrings) {
                using InnerT = typename ArrScopeT::elem_type::value_type;
                if (cur.remaining_depth() > 0u) [[likely]] {
                    const char* p = cur.ptr();
                    const char* const safe_end = cur.safe_end_ptr();
                    while (p < safe_end && *p == '[') {
                        const char* q = p + 1u;
                        const bool reusing_row = (arr.idx < arr.seq.size());
                        auto& row = reusing_row ? arr.seq[arr.idx] : arr.seq.emplace_back();
                        size_t k = 0u;
                        bool row_ok = true;
                        if (*q == ']') {
                            ++q;
                        } else {
                            for (;;) {
                                InnerT val{};
                                if (!try_read_arith_reg(q, safe_end, val)) { row_ok = false; break; }
                                if (k < row.size()) row[k++] = val;
                                else { row.push_back(val); ++k; }
                                if (*q == ',') [[likely]] { ++q; continue; }
                                if (*q == ']') [[likely]] { ++q; break; }
                                row_ok = false; break;
                            }
                        }
                        if (!row_ok) {
                            if (!reusing_row) arr.seq.pop_back();
                            break;
                        }
                        if (k != row.size()) row.resize(k);
                        ++arr.idx;
                        p = q;
                        if (*p == ',') [[likely]] { ++p; p += (*p == ' '); continue; }
                        if (*p == ']') [[likely]] { cur.set_ptr(p + 1u); return true; }
                        cur.set_ptr(p);
                        goto after_elem;
                    }
                    cur.set_ptr(p);
                }
            } else if constexpr (dialect::speculative::can_decode_seq_scope<ArrScopeT>() && !Spec::kAllowNewlineSep) {
                if (cur.remaining_depth() >= 2u) [[likely]] {
                    const char* p = cur.ptr();
                    size_t dummy_i = 0u;
                    const bool finished = dialect::speculative::decode_struct_seq<BraceDialect<Spec>>(
                        p, cur.safe_end_ptr(), cur.end_ptr(), cur.validate_utf8(),
                        arr, std::numeric_limits<size_t>::max(), dummy_i,
                        [](const char* xp) noexcept { return *xp == '{'; },
                        [](const char*& xp) noexcept -> dialect::speculative::SeqSpecStep {
                            if (*xp == ',') [[likely]] { ++xp; xp += (*xp == ' '); return dialect::speculative::SeqSpecStep::Continue; }
                            if (*xp == ']') [[likely]] { ++xp; return dialect::speculative::SeqSpecStep::Done; }
                            return dialect::speculative::SeqSpecStep::Fallback;
                        });
                    cur.set_ptr(p);
                    if (finished) [[likely]] return true;
                }
            } else if constexpr (requires { typename ArrScopeT::elem_type; arr.seq; } &&
                                 ArrScopeT::kIsReflectableStructSeqScope && Spec::kAllowNewlineSep) {
                using ElemT = typename ArrScopeT::elem_type;
                if constexpr (can_stamp_flat_struct<ElemT>()) {
                    const char* p = cur.ptr();
                    const char* const safe_end = cur.safe_end_ptr();
                    if (p < safe_end && p[0] == '{' && p[1] == '\n') {
                        size_t ind = 0u;
                        while (ind <= 14u && p[2u + ind] == ' ') ++ind;
                        const size_t cpos = 2u + ind + reflect::field_names_v<ElemT>[0].size();
                        const std::string_view kv_sep =
                            (cpos + 1u < 64u && p[cpos] == ':' && p[cpos + 1u] == ' ') ? ": " : ":";
                        char fbuf[24]{'{', '\n'}, nbuf[24]{'\n'};
                        if (ind > 0u) { std::memset(fbuf + 2u, ' ', ind); std::memset(nbuf + 1u, ' ', ind); }
                        constexpr PlainScalarSpec kPS = Spec::kAllowQuotelessStrings
                            ? brace_detail::kQuotelessBracePlainSpec : kQuotedScalarOnly;
                        bool dummy_u8 = false;
                        const bool done = try_drain_shaped_struct_seq<kPS, kNewlineBraceStopLut>(
                            p, safe_end, dummy_u8,
                            std::string_view(fbuf, 2u + ind), kv_sep, std::string_view(nbuf, 1u + ind), arr,
                            [&](const char*& q) noexcept -> ShapedSeqStep {
                                if (*q == ',') ++q;
                                if (*q != '\n') return ShapedSeqStep::Stop;
                                ++q;
                                while (q < safe_end && *q == ' ') ++q;
                                if (q >= safe_end || *q != '}') return ShapedSeqStep::Stop;
                                ++q;
                                if (*q == ']') { ++q; return ShapedSeqStep::FinishedContainer; }
                                bool ok_sep = false;
                                if (*q == ',') { ++q; ok_sep = true; }
                                while (q < safe_end && (*q == ' ' || *q == '\n')) {
                                    if (*q == '\n') ok_sep = true;
                                    ++q;
                                }
                                if (*q == ']') { ++q; return ShapedSeqStep::FinishedContainer; }
                                return ok_sep ? ShapedSeqStep::Continue : ShapedSeqStep::Stop;
                            });
                        cur.set_ptr(p);
                        if (done) return true;
                    }
                }
            }

            for (;;) {
                saw_nl = false;
                if constexpr (Spec::kAllowTrailingComma) {
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, ae, &saw_nl)) return false;
                    if (cur.consume_if(']')) return true;
                }
                if (cur.eof()) [[unlikely]] return cur.fail(ae, ErrorCode::UnexpectedEof, "unterminated array");
                if (!arr.next_element([&](auto& esink, Error& ee) { return parse_value(cur, esink, ee); }, ae))
                    return false;
            after_elem:
                if constexpr (!Spec::kAllowNewlineSep) {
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
                    if (cur.consume_if(',') || saw_nl) continue;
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
        cur.advance(1u);

        const bool ok = sink.enter_object(0u, obj_off, [&](auto& obj, Error& oe) -> bool {
            using ScopeT = std::remove_cvref_t<decltype(obj)>;
            if constexpr (ScopeT::kIsStructScope && !Spec::kAllowNewlineSep && !Spec::kAllowQuotelessStrings) {
                auto match_key = [&]<size_t I, auto plain_ent>() __attribute__((always_inline)) -> bool {
                    if constexpr (plain_ent.len > 0u) {
                        if (cur.match_advance<plain_ent.len>(plain_ent.bytes.data())) [[likely]] {
                            if (!cur.eof() && cur.peek_unchecked() == ' ') cur.advance(1u);
                            return true;
                        }
                    }
                    if constexpr (Spec::kKeyMode != BraceKeyMode::DoubleQuotedOnly) {
                        constexpr auto& bare = PreFormattedKeys<typename ScopeT::struct_type, kBareFirstKeySpec>::kEntries[I];
                        if constexpr (bare.len > 0u) {
                            if (cur.match_advance<bare.len>(bare.bytes.data())) {
                                if (!cur.eof() && cur.peek_unchecked() == ' ') cur.advance(1u);
                                return true;
                            }
                        }
                    }
                    return false;
                };
                const auto st = obj.template try_parse_ordered_fields<kFirstKeySpec, kNextKeySpec>(
                    [&]<size_t K, size_t I, auto ent, auto plain_ent>(Error& ke) __attribute__((always_inline))
                        -> dialect::OrderedFieldStep {
                        if constexpr (K == 0u) {
                            if (!cur.eof() && cur.peek_unchecked() == '"') [[likely]] {
                                return match_key.template operator()<I, plain_ent>()
                                    ? dialect::OrderedFieldStep::Matched
                                    : dialect::OrderedFieldStep::FallbackMidPair;
                            }
                            if (!dsl::skip_trivia<Spec::kTrivia>(cur, ke)) return dialect::OrderedFieldStep::Error;
                            if (cur.consume_if('}')) return dialect::OrderedFieldStep::EarlyEnd;
                            if (cur.eof()) {
                                ke = Error{ErrorCode::UnexpectedEof, cur.offset(), "unclosed object"};
                                return dialect::OrderedFieldStep::Error;
                            }
                        } else {
                            if constexpr (ent.len > 0u) {
                                if (cur.match_advance<ent.len>(ent.bytes.data())) [[likely]] {
                                    if (!cur.eof() && cur.peek_unchecked() == ' ') cur.advance(1u);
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
                        }
                        return match_key.template operator()<I, plain_ent>()
                            ? dialect::OrderedFieldStep::Matched
                            : dialect::OrderedFieldStep::FallbackMidPair;
                    },
                    [&](auto& fsink, Error& fe) __attribute__((always_inline)) { return parse_value(cur, fsink, fe); },
                    oe);

                if (st == dialect::OrderedFieldStep::EarlyEnd) return true;
                if (st == dialect::OrderedFieldStep::Error) return false;
                if (st == dialect::OrderedFieldStep::Matched) [[likely]] {
                    if (!cur.eof() && cur.peek_unchecked() == '}') [[likely]] { cur.advance(1u); return true; }
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, oe)) return false;
                    if (cur.consume_if('}')) return true;
                    if (!cur.consume_if(',') || !dsl::skip_trivia<Spec::kTrivia>(cur, oe)) {
                        if (oe.code == ErrorCode::Ok) {
                            oe = Error{cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                       cur.offset(), "expected ',' or '}' after object fields"};
                        }
                        return false;
                    }
                    if constexpr (Spec::kAllowTrailingComma) {
                        if (cur.consume_if('}')) return true;
                    }
                }
                return parse_general_members(cur, obj, false, obj_off, oe);
            } else {
                if constexpr (Spec::kTrivia.is_pure_ws4()) {
                    if (!cur.eof() && cur.peek_unchecked() == '}') { cur.advance(1u); return true; }
                    cur.skip_ws();
                    if (cur.consume_if('}')) return true;
                } else {
                    if (!dsl::skip_trivia<Spec::kTrivia>(cur, oe)) return false;
                    if (cur.consume_if('}')) return true;
                }
                return parse_general_members(cur, obj, false, obj_off, oe);
            }
        }, err);

        cur.leave_depth();
        return ok;
    }

    template <char QuoteChar>
    [[nodiscard]] static bool scan_quoted_key_tok(dsl::TextCursor& cur, dsl::StringToken& ktok, Error& err) {
        const char* const start = cur.ptr();
        const size_t start_raw_off = cur.raw_offset();
        uint32_t dummy_aoff = 0;
        const char* out_data = nullptr;
        const char* after_q = nullptr;
        size_t out_len = 0, eoff = 0;
        bool escaped = false;
        const ErrorCode ec = dsl::detail::scan_or_unescape_quoted_wide(
            start, start, cur.end_ptr(), QuoteChar, Spec::kQuote.escape_flags,
            cur.validate_utf8(), false, true, nullptr, nullptr, dummy_aoff,
            out_data, out_len, escaped, after_q, eoff, cur.base_ptr());
        if (ec != ErrorCode::Ok) [[unlikely]] {
            err = Error{ec, cur.bom_offset() + eoff, "invalid object key"};
            return false;
        }
        cur.set_ptr(after_q);
        ktok = dsl::StringToken{
            std::string_view(out_data, out_len),
            escaped ? dsl::StringOrigin::ScratchUnescaped : dsl::StringOrigin::InputBorrowed,
            cur.bom_offset() + start_raw_off};
        return true;
    }

    template <typename ObjScope>
    [[nodiscard]] static bool parse_general_members(
        dsl::TextCursor& cur, ObjScope& obj, bool braceless, size_t open_off, Error& err) {
        std::string key_scratch;
        bool saw_nl = true;
        for (;;) {
            if constexpr (!Spec::kTrivia.is_pure_ws4()) {
                if (!dsl::skip_trivia<Spec::kTrivia>(cur, err, &saw_nl)) return false;
                if (braceless && cur.eof()) return true;
                if constexpr (Spec::kAllowTrailingComma) {
                    if (!braceless && cur.consume_if('}')) return true;
                }
            }
            if (cur.eof()) [[unlikely]] {
                err = Error{ErrorCode::UnexpectedEof, open_off, "unclosed object"};
                return false;
            }

            dsl::StringToken ktok{};
            const char kc = cur.peek_unchecked();
            if constexpr (Spec::kKeyMode == BraceKeyMode::DoubleQuotedOnly) {
                if (kc != '"') [[unlikely]] return cur.fail(err, ErrorCode::InvalidSyntax, "expected quoted key in object");
                cur.advance(1u);
                if (!scan_quoted_key_tok<'"'>(cur, ktok, err)) return false;
            } else if (kc == '"') {
                cur.advance(1u);
                if (!scan_quoted_key_tok<'"'>(cur, ktok, err)) return false;
            } else if (Spec::kQuote.allow_single_quote && kc == '\'') {
                cur.advance(1u);
                if (!scan_quoted_key_tok<'\''>(cur, ktok, err)) return false;
            } else if constexpr (Spec::kKeyMode == BraceKeyMode::EcmaIdentOrQuoted) {
                if (!brace_detail::scan_ecma_ident_key(cur, ktok, key_scratch, err)) return false;
            } else {
                if (!brace_detail::scan_hjson_quoteless_key(cur, ktok, err)) return false;
            }

            if (!(!cur.eof() && cur.peek_unchecked() == ':' ? (cur.advance(1u), true)
                             : (dsl::skip_trivia<Spec::kTrivia>(cur, err) && cur.consume_if(':')))) [[unlikely]] {
                if (err.code == ErrorCode::Ok) {
                    err = Error{cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                cur.offset(), "expected ':' after object key"};
                }
                return false;
            }
            if (!obj.on_key(ktok,
                            [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                            [&](Error& se) { return skip_value(cur, se); },
                            err)) return false;

            if constexpr (!Spec::kAllowNewlineSep) {
                if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] {
                    cur.advance(1u);
                    if constexpr (Spec::kTrivia.is_pure_ws4()) {
                        if (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked()) <= 0x20u) cur.skip_ws();
                    }
                    continue;
                }
                if (!cur.eof() && cur.peek_unchecked() == '}') [[likely]] { cur.advance(1u); return true; }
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
                if (braceless ? cur.eof() : cur.consume_if('}')) return true;
                if (cur.consume_if(',') || saw_nl) continue;
                return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected ',', newline, or '}' in object");
            }
        }
    }
};

template <bool AllowInfNanLiterals = false, bool LinearDomWrite = false>
struct BraceEmitterBase {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = true;
    static constexpr bool kPreservesDecimalText = true;
    static constexpr bool HAS_BOUNDED_BATCH_EMIT = true;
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
            if (std::isinf(v)) { sink.put_sv(v < 0.0 ? "-Infinity" : "Infinity"); return; }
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
    static FLEXSER_AINLINE size_t field_max_wire_bytes(const F& v) noexcept {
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
    static FLEXSER_AINLINE void write_bounded_scalar_unchecked(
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
            const size_t hit = simd::copy_until_escape(sv.data(), sv.size(), p);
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
