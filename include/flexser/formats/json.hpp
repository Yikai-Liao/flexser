// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json.hpp — Pure Lexy-Inspired RFC 8259 JSON Dialect & Emitter
// ----------------------------------------------------------------------------
// Replaces the legacy 4-header Stage-1/Stage-2/FlatStructLayout/JsonWriter
// stack with ONE deterministic `JsonDialect` + `JsonEmitter` built directly on
// `flexser::dsl::TextCursor` and `flexser::dialect::ScopedValueSink`:
//   - `json::validate`          -> `JsonDialect` + `ValidateSink`
//   - `json::parse` / `Parser`  -> `JsonDialect` + `TapeValueSink` (compiled in `libflexser`)
//   - `from_json` / `_into`     -> `JsonDialect` + `DirectSink<T>`
//   - `to_json` / `_into`       -> `dialect::emit_reflected<JsonEmitter>`
//   - `json::write_string`      -> Linear preorder `TapeView` serializer (`libflexser`)
// ============================================================================

#include "../core/dialect.hpp"
#include "../core/document.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::json {

struct ParseOptions {
    bool validate_utf8 = true;
    uint32_t max_depth = 512;
};

namespace detail {

// Compiled iterative `SmallStack` untyped engines in `src/formats/json.cpp`
[[nodiscard]] bool skip_json_subtree(dsl::TextCursor& cur, Error& err) noexcept;
[[nodiscard]] Result<void> validate_compiled(std::string_view input, ParseOptions opts) noexcept;
[[nodiscard]] Result<void> parse_dom_compiled(Document& doc, std::string_view input, ParseOptions opts);
void write_dom_linear_into(flexser::detail::ByteSink& sink, const Document& doc);

} // namespace detail

struct JsonDialect {
    static constexpr Format kFormat = Format::Json;
    static constexpr bool kStripUtf8Bom = true;
    static constexpr bool allows_reopened_paths = false;

    static constexpr core::KeyFrameSpec kFirstKeySpec{"", ":", '"', nullptr, core::KeyLenMode::None};
    static constexpr core::KeyFrameSpec kNextKeySpec{",", ":", '"', nullptr, core::KeyLenMode::None};

    [[nodiscard]] static FLEXSER_AINLINE bool skip_value(dsl::TextCursor& cur, Error& err) noexcept {
        return detail::skip_json_subtree(cur, err);
    }

    template <typename Sink>
    [[nodiscard]] static FLEXSER_AINLINE bool parse_value(dsl::TextCursor& cur, Sink& sink, Error& err) {
        if (cur.eof()) [[unlikely]] {
            return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in JSON value");
        }
        char c = cur.peek_unchecked();
        if (static_cast<uint8_t>(c) <= 0x20u) {
            cur.skip_json_ws();
            if (cur.eof()) [[unlikely]] {
                return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF in JSON value");
            }
            c = cur.peek_unchecked();
        }

        if constexpr (std::is_arithmetic_v<typename Sink::target_type> &&
                      !std::same_as<typename Sink::target_type, bool>) {
            if (c == '-' || static_cast<uint8_t>(c - '0') <= 9u) [[likely]] {
                return dsl::scan_json_number(cur, sink, err);
            }
        }

        switch (c) {
            case '"':
                cur.advance(1u);
                return dsl::scan_json_quoted(cur, sink, err);
            case '{':
                return parse_object(cur, sink, err);
            case '[':
                return parse_array(cur, sink, err);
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
                    if (((w ^ exp_w) & msk_w) != 0ULL || !dsl::detail::kJsonStopLut[static_cast<uint8_t>(p[adv])]) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, off, "invalid JSON boolean literal"};
                        return false;
                    }
                    cur.advance(adv);
                    return sink.on_bool(is_t, off, err);
                }
                if (is_t) {
                    if (!cur.match_advance<4u>("true") ||
                        (!cur.eof() && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) [[unlikely]] {
                        err = Error{ErrorCode::InvalidSyntax, off, "invalid JSON true literal"};
                        return false;
                    }
                    return sink.on_bool(true, off, err);
                }
                if (!cur.match_advance<5u>("false") ||
                    (!cur.eof() && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, off, "invalid JSON false literal"};
                    return false;
                }
                return sink.on_bool(false, off, err);
            }
            case 'n': {
                const size_t off = cur.offset();
                if (!cur.match_advance<4u>("null") ||
                    (!cur.eof() && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, off, "invalid JSON null literal"};
                    return false;
                }
                return sink.on_null(off, err);
            }
            case '-':
            case '0': case '1': case '2': case '3': case '4':
            case '5': case '6': case '7': case '8': case '9':
                return dsl::scan_json_number(cur, sink, err);
            default:
                if (cur.validate_utf8() && static_cast<uint8_t>(c) >= 0x80u &&
                    utf8::valid_up_to(std::string_view(cur.ptr(), cur.remaining())) == 0u) {
                    return cur.fail(err, ErrorCode::InvalidUtf8, "invalid UTF-8 byte in JSON");
                }
                return cur.fail(err, ErrorCode::InvalidSyntax, "unexpected character in JSON value");
        }
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, ParseOptions opts = {}) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        dsl::TextCursor cur(input, opts.max_depth, opts.validate_utf8, bom);
        if (!parse_value(cur, sink, err)) return false;
        cur.skip_json_ws();
        if (!cur.eof()) [[unlikely]] {
            if (opts.validate_utf8 && static_cast<uint8_t>(cur.peek_unchecked()) >= 0x80u &&
                utf8::valid_up_to(std::string_view(cur.ptr(), cur.remaining())) == 0u) {
                return cur.fail(err, ErrorCode::InvalidUtf8, "invalid UTF-8 in trailing JSON");
            }
            return cur.fail(err, ErrorCode::InvalidSyntax, "trailing tokens after JSON root");
        }
        return true;
    }

private:
    template <typename F, int Depth = 0>
    static consteval bool can_fast_parse_field() {
        using Clean = std::remove_cvref_t<F>;
        using Unwrapped = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<Clean&>()))>;
        if constexpr (!std::same_as<Clean, Unwrapped>) {
            return false;
        } else if constexpr (std::same_as<Clean, bool> ||
                             (std::is_arithmetic_v<Clean> && std::endian::native == std::endian::little) ||
                             std::same_as<Clean, std::string_view> ||
                             std::same_as<Clean, std::string>) {
            return true;
        } else if constexpr (Depth < 2 && reflect::ReflectableAggregate<Clean>) {
            return can_fast_parse_struct<Clean, Depth + 1>();
        } else {
            return false;
        }
    }

    template <typename AggT, int Depth = 0>
    static consteval bool can_fast_parse_struct() {
        constexpr size_t N = reflect::field_count_v<AggT>;
        if constexpr (N == 0u || N > 16u) return false;
        else {
            using TieT = decltype(reflect::detail::tie_fields<N>(std::declval<AggT&>()));
            return [&]<size_t... Is>(std::index_sequence<Is...>) {
                return (can_fast_parse_field<std::tuple_element_t<Is, TieT>, Depth>() && ...);
            }(std::make_index_sequence<N>{});
        }
    }

    template <typename F>
    [[nodiscard]] static FLEXSER_AINLINE bool try_parse_scalar_field_reg(
        const char*& __restrict q, const char* const safe_end, const char* const end,
        bool chk_u8, bool forbid_views, F& fref) {
        if (q >= safe_end) [[unlikely]] return false;
        q += (*q == ' ');
        if constexpr (std::same_as<F, bool>) {
            const char c = *q;
            if (c != 't' && c != 'f') [[unlikely]] return false;
            const bool is_t = (c == 't');
            const uint64_t w = flexser::detail::load_u64_le(q);
            const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
            const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
            const size_t adv = is_t ? 4u : 5u;
            if (((w ^ exp_w) & msk_w) != 0ULL || !dsl::detail::kJsonStopLut[static_cast<uint8_t>(q[adv])]) [[unlikely]]
                return false;
            fref = is_t;
            q += adv;
            return true;
        } else if constexpr (std::is_integral_v<F> && std::is_unsigned_v<F>) {
            if (*q == '0') {
                if (!dsl::detail::kJsonStopLut[static_cast<uint8_t>(q[1])]) [[unlikely]] return false;
                fref = 0;
                ++q;
                return true;
            }
            if (static_cast<uint8_t>(*q - '1') >= 9u) [[unlikely]] return false;
            const uint64_t wi = flexser::detail::load_u64_le(q);
            const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
            if (noni != 0ULL) [[likely]] {
                const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
                if (!dsl::detail::kJsonStopLut[static_cast<uint8_t>(q[r])]) [[unlikely]] return false;
                const uint64_t v = num::detail::swar_parse_1_to_8_digits_le(wi, r);
                if (v > static_cast<uint64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
                fref = static_cast<F>(v);
                q += r;
                return true;
            }
            if constexpr (sizeof(F) == 8u) {
                const uint64_t wi2 = flexser::detail::load_u64_le(q + 8u);
                const uint64_t noni2 = (wi2 | (wi2 - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi2)) & 0x8080808080808080ULL;
                if (noni2 != 0ULL) [[likely]] {
                    const size_t r2 = static_cast<size_t>(std::countr_zero(noni2) >> 3);
                    if (!dsl::detail::kJsonStopLut[static_cast<uint8_t>(q[8u + r2])]) [[unlikely]] return false;
                    fref = num::detail::swar_parse_1_to_8_digits_le(wi, 8u) * num::detail::kPow10U64_8[r2] +
                           num::detail::swar_parse_1_to_8_digits_le(wi2, r2);
                    q += 8u + r2;
                    return true;
                }
            }
            return false;
        } else if constexpr (std::is_integral_v<F> && std::is_signed_v<F>) {
            const uint32_t neg = (*q == '-') ? 1u : 0u;
            if (!neg && *q == '0') {
                if (!dsl::detail::kJsonStopLut[static_cast<uint8_t>(q[1])]) [[unlikely]] return false;
                fref = 0;
                ++q;
                return true;
            }
            if (static_cast<uint8_t>(q[neg] - '1') >= 9u) [[unlikely]] return false;
            const uint64_t wi = flexser::detail::load_u64_le(q + neg);
            const uint64_t noni = (wi | (wi - 0x3030303030303030ULL) | (0x3939393939393939ULL - wi)) & 0x8080808080808080ULL;
            if (noni == 0ULL) [[unlikely]] return false;
            const size_t r = static_cast<size_t>(std::countr_zero(noni) >> 3);
            if (!dsl::detail::kJsonStopLut[static_cast<uint8_t>(q[neg + r])]) [[unlikely]] return false;
            const int64_t v = static_cast<int64_t>(num::detail::swar_parse_1_to_8_digits_le(wi, r));
            const int64_t sv = neg ? -v : v;
            if (sv < static_cast<int64_t>(std::numeric_limits<F>::min()) ||
                sv > static_cast<int64_t>(std::numeric_limits<F>::max())) [[unlikely]] return false;
            fref = static_cast<F>(sv);
            q += neg + r;
            return true;
        } else if constexpr (std::is_floating_point_v<F>) {
            double dval = 0.0;
            if (!dsl::scan_safe_f64_fast(q, dval)) [[unlikely]] return false;
            if constexpr (std::same_as<F, float>) {
                if (!std::isfinite(static_cast<float>(dval))) [[unlikely]] return false;
            }
            fref = static_cast<F>(dval);
            return true;
        } else if constexpr (std::same_as<F, std::string_view>) {
            if (*q != '"') [[unlikely]] return false;
            const char* const s0 = ++q;
            uint64_t hi_acc = 0ULL;
            for (size_t off = 0; off < 64u; off += 8u) {
                const uint64_t w = flexser::detail::load_u64_le(s0 + off);
                const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                if (m == 0ULL) [[likely]] { if (chk_u8) hi_acc |= w; continue; }
                const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
                if (chk_u8 && in_w > 0u) hi_acc |= (w << ((8u - in_w) * 8u));
                const size_t hit = off + in_w;
                if (s0[hit] != '"') [[unlikely]] return false;
                if (hit > 0u && forbid_views) [[unlikely]] return false;
                if (chk_u8 && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                    if (!simd::is_valid_utf8_l1(s0, hit)) [[unlikely]] return false;
                }
                fref = hit == 0u ? std::string_view{} : std::string_view(s0, hit);
                q = s0 + hit + 1u;
                return true;
            }
            return false;
        } else if constexpr (std::same_as<F, std::string>) {
            if (*q != '"') [[unlikely]] return false;
            const char* const s0 = ++q;
            // Inline single-pass 16B copy + unescape directly into `fref.data()` when pre-sized!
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
                        const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<'"'>(w0);
                        if (m0 != 0ULL) {
                            const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                            if (chk_u8 && hit > 0u) hi_esc |= (w0 << ((8u - hit) * 8u));
                            sp += hit; wpos += hit; goto str_hit;
                        }
                        if (chk_u8) hi_esc |= w0;
                        const uint64_t m1 = simd::quote_bs_ctrl_mask_u64<'"'>(w1);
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
                        const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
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
                            if (hit >= 4u) {
                                std::memcpy(dst + wpos, sp, 4u);
                                std::memcpy(dst + wpos + hit - 4u, sp + hit - 4u, 4u);
                            } else {
                                dst[wpos] = sp[0];
                                if (hit > 1u) dst[wpos + 1u] = sp[1];
                                if (hit > 2u) dst[wpos + 2u] = sp[2];
                            }
                            sp += hit; wpos += hit;
                        }
                        goto str_hit;
                    }
                    return false;
                str_hit:
                    const uint8_t hc = static_cast<uint8_t>(*sp);
                    if (hc == uint8_t('"')) [[likely]] {
                        if (chk_u8 && (hi_esc & 0x8080808080808080ULL) != 0ULL) {
                            if (!simd::is_valid_utf8_l1(dst, wpos)) [[unlikely]] return false;
                        }
                        if (wpos != cap) [[unlikely]] fref.resize(wpos);
                        q = sp + 1u;
                        return true;
                    }
                    if (hc != 0x5Cu || sp + 1 >= end) [[unlikely]] return false;
                    ++sp;
                    const uint8_t esc = static_cast<uint8_t>(*sp++);
                    if (wpos + 4u > cap) [[unlikely]] { fref.resize(cap + 128u); dst = fref.data(); cap = fref.size(); }
                    const char simple = escape::detail::kStandardBackslashLut[esc];
                    if (simple != 0) [[likely]] { dst[wpos++] = simple; continue; }
                    if (esc == 'u') {
                        char* up = dst + wpos;
                        size_t rel = 0;
                        if (!escape::detail::decode_u16_escape(sp, static_cast<size_t>(end - sp), rel, up)) return false;
                        sp += rel;
                        wpos = static_cast<size_t>(up - dst);
                        continue;
                    }
                    return false;
                }
            }
            // Short `<16B` string (`screen_name` = `"engineer_123"`):
            uint64_t hi_s = 0ULL;
            for (size_t off = 0; off < 32u; off += 8u) {
                if (s0 + off >= safe_end) return false;
                const uint64_t w = flexser::detail::load_u64_le(s0 + off);
                const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                if (m == 0ULL) [[likely]] { if (chk_u8) hi_s |= w; continue; }
                const size_t in_w = static_cast<size_t>(std::countr_zero(m) >> 3);
                if (chk_u8 && in_w > 0u) hi_s |= (w << ((8u - in_w) * 8u));
                const size_t hit = off + in_w;
                if (s0[hit] != '"') return false;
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
        } else {
            if (*q != '{') [[unlikely]] return false;
            ++q;
            return try_parse_struct_reg(q, safe_end, end, chk_u8, forbid_views, fref);
        }
    }

    template <typename AggT>
    [[nodiscard]] static FLEXSER_AINLINE bool try_parse_struct_reg(
        const char*& __restrict q, const char* const safe_end, const char* const end,
        bool chk_u8, bool forbid_views, AggT& obj) {
        constexpr size_t N = reflect::field_count_v<AggT>;
        using FirstKeys = core::PreFormattedKeys<AggT, kFirstKeySpec>;
        using NextKeys  = core::PreFormattedKeys<AggT, kNextKeySpec>;
        auto refs = reflect::detail::tie_fields<N>(obj);
        const bool ok = [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) -> bool {
            auto step_i = [&]<size_t I>() __attribute__((always_inline)) -> bool {
                if (q >= safe_end) [[unlikely]] return false;
                constexpr auto& ent = (I == 0u) ? FirstKeys::kEntries[I] : NextKeys::kEntries[I];
                if (!dsl::detail::match_bytes_unchecked<ent.len>(q, ent.bytes.data())) [[unlikely]] return false;
                q += ent.len;
                return try_parse_scalar_field_reg(q, safe_end, end, chk_u8, forbid_views, std::get<I>(refs));
            };
            return (step_i.template operator()<Is>() && ...);
        }(std::make_index_sequence<N>{});
        if (!ok || q >= end || *q != '}') [[unlikely]] return false;
        ++q;
        return true;
    }

    template <typename Sink>
    [[nodiscard]] static FLEXSER_AINLINE bool parse_array(dsl::TextCursor& cur, Sink& sink, Error& err) {
        const size_t arr_off = cur.offset();
        if (!cur.enter_depth(err)) return false;
        cur.advance(1u); // '['

        const bool ok = sink.enter_array(0u, arr_off, [&](auto& arr, Error& ae) -> bool {
            if (!cur.eof() && cur.peek_unchecked() == ']') {
                cur.advance(1u);
                return true;
            }
            cur.skip_json_ws();
            if (cur.consume_if(']')) return true;

            using ArrScopeT = std::remove_cvref_t<decltype(arr)>;
            if constexpr (ArrScopeT::kIsContiguousArithScope) {
                for (;;) {
                    if (cur.eof()) [[unlikely]] {
                        return cur.fail(ae, ErrorCode::UnexpectedEof, "unexpected EOF in JSON numeric array");
                    }
                    char ch = cur.peek_unchecked();
                    if (static_cast<uint8_t>(ch) <= 0x20u) {
                        cur.skip_json_ws();
                        if (cur.eof()) [[unlikely]] {
                            return cur.fail(ae, ErrorCode::UnexpectedEof, "unexpected EOF in JSON numeric array");
                        }
                        ch = cur.peek_unchecked();
                    }
                    if (!arr.next_arith_element([&](auto& esink, Error& ee) __attribute__((always_inline)) -> bool {
                            if (ch == '-' || static_cast<uint8_t>(ch - '0') <= 9u) [[likely]] {
                                return dsl::scan_json_number(cur, esink, ee);
                            }
                            return parse_value(cur, esink, ee);
                        }, ae)) {
                        return false;
                    }
                    if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] {
                        cur.advance(1u);
                        continue;
                    }
                    if (!cur.eof() && cur.peek_unchecked() == ']') [[likely]] {
                        cur.advance(1u);
                        return true;
                    }
                    cur.skip_json_ws();
                    if (cur.consume_if(',')) continue;
                    if (cur.consume_if(']')) return true;
                    return cur.fail(ae, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected ',' or ']' in JSON array");
                }
            } else if constexpr (ArrScopeT::kIsNestedArithVecScope) {
                using InnerT = typename ArrScopeT::elem_type::value_type;
                if constexpr (std::same_as<InnerT, double>) {
                    if (cur.remaining_depth() > 0u) [[likely]] {
                        const char* __restrict p = cur.ptr();
                        const char* const safe_end = cur.safe_end_ptr();
                        size_t idx_local = arr.idx;
                        size_t seq_sz = arr.seq.size();
                        auto* seq_data = arr.seq.data();
                        while (p < safe_end && *p == '[') {
                            const char* q = p + 1u;
                            double d0 = 0.0, d1 = 0.0;
                            if (!dsl::scan_safe_f64_fast(q, d0) || *q != ',') break;
                            ++q;
                            if (!dsl::scan_safe_f64_fast(q, d1) || *q != ']') break;
                            ++q;
                            if (idx_local < seq_sz) [[likely]] {
                                auto& row = seq_data[idx_local++];
                                if (row.size() == 2u) [[likely]] {
                                    double* __restrict rp = row.data();
                                    rp[0] = d0;
                                    rp[1] = d1;
                                } else {
                                    row.resize(2u);
                                    row[0] = d0;
                                    row[1] = d1;
                                }
                            } else {
                                auto& row = arr.seq.emplace_back(2u);
                                row[0] = d0;
                                row[1] = d1;
                                ++idx_local;
                                seq_sz = arr.seq.size();
                                seq_data = arr.seq.data();
                            }
                            p = q;
                            if (*p == ',') [[likely]] { ++p; continue; }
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
                for (;;) {
                    if (!arr.next_element([&](auto& esink, Error& ee) { return parse_value(cur, esink, ee); }, ae))
                        return false;
                    if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] { cur.advance(1u); continue; }
                    if (!cur.eof() && cur.peek_unchecked() == ']') [[likely]] { cur.advance(1u); return true; }
                    cur.skip_json_ws();
                    if (cur.consume_if(',')) continue;
                    if (cur.consume_if(']')) return true;
                    return cur.fail(ae, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected ',' or ']' in 2D JSON array");
                }
            } else if constexpr (ArrScopeT::kIsReflectableStructSeqScope) {
                using ElemT = typename ArrScopeT::elem_type;
                size_t idx_local = arr.idx;
                size_t seq_sz = arr.seq.size();
                auto* seq_data = arr.seq.data();

                if constexpr (can_fast_parse_struct<ElemT>()) {
                    if (cur.remaining_depth() >= 2u) [[likely]] {
                        const char* __restrict p = cur.ptr();
                        const char* const safe_end = cur.safe_end_ptr();
                        const char* const end = cur.end_ptr();
                        const bool chk_u8 = cur.validate_utf8();
                        const bool fviews = arr.forbid_views;
                        while (p < safe_end && *p == '{') {
                            const char* q = p + 1u;
                            if (idx_local < seq_sz) [[likely]] {
                                if (!try_parse_struct_reg(q, safe_end, end, chk_u8, fviews, seq_data[idx_local])) [[unlikely]]
                                    break;
                                ++idx_local;
                            } else {
                                arr.seq.emplace_back();
                                seq_sz = arr.seq.size();
                                seq_data = arr.seq.data();
                                if (!try_parse_struct_reg(q, safe_end, end, chk_u8, fviews, seq_data[idx_local])) [[unlikely]] {
                                    arr.seq.pop_back();
                                    seq_sz = arr.seq.size();
                                    seq_data = arr.seq.data();
                                    break;
                                }
                                ++idx_local;
                            }
                            p = q;
                            if (*p == ',') [[likely]] { ++p; p += (*p == ' '); continue; }
                            if (*p == ']') [[likely]] {
                                arr.idx = idx_local;
                                cur.set_ptr(p + 1u);
                                return true;
                            }
                            break;
                        }
                        cur.set_ptr(p);
                    }
                }

                for (;;) {
                    if (!cur.eof() && cur.peek_unchecked() == '{') [[likely]] {
                        if (idx_local < seq_sz) [[likely]] {
                            dialect::DirectSink<ElemT> esink(seq_data[idx_local], arr.forbid_views);
                            if (!parse_object(cur, esink, ae)) [[unlikely]] { arr.idx = idx_local; return false; }
                            ++idx_local;
                        } else {
                            arr.seq.emplace_back();
                            dialect::DirectSink<ElemT> esink(arr.seq.back(), arr.forbid_views);
                            if (!parse_object(cur, esink, ae)) [[unlikely]] { arr.seq.pop_back(); arr.idx = idx_local; return false; }
                            ++idx_local;
                            seq_sz = arr.seq.size();
                            seq_data = arr.seq.data();
                        }
                    } else {
                        cur.skip_json_ws();
                        if (!cur.eof() && cur.peek_unchecked() == '{') [[likely]] {
                            if (idx_local < seq_sz) [[likely]] {
                                dialect::DirectSink<ElemT> esink(seq_data[idx_local], arr.forbid_views);
                                if (!parse_object(cur, esink, ae)) [[unlikely]] { arr.idx = idx_local; return false; }
                                ++idx_local;
                            } else {
                                arr.seq.emplace_back();
                                dialect::DirectSink<ElemT> esink(arr.seq.back(), arr.forbid_views);
                                if (!parse_object(cur, esink, ae)) [[unlikely]] { arr.seq.pop_back(); arr.idx = idx_local; return false; }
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
                    }
                    if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] {
                        cur.advance(1u);
                        continue;
                    }
                    if (!cur.eof() && cur.peek_unchecked() == ']') [[likely]] {
                        arr.idx = idx_local;
                        cur.advance(1u);
                        return true;
                    }
                    cur.skip_json_ws();
                    if (cur.consume_if(',')) continue;
                    if (cur.consume_if(']')) { arr.idx = idx_local; return true; }
                    arr.idx = idx_local;
                    return cur.fail(ae, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected ',' or ']' in JSON struct array");
                }
            } else {
                for (;;) {
                    if (!arr.next_element([&](auto& esink, Error& ee) __attribute__((always_inline)) {
                            return parse_value(cur, esink, ee);
                        }, ae)) {
                        return false;
                    }
                    if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] {
                        cur.advance(1u);
                        continue;
                    }
                    if (!cur.eof() && cur.peek_unchecked() == ']') [[likely]] {
                        cur.advance(1u);
                        return true;
                    }
                    cur.skip_json_ws();
                    if (cur.consume_if(',')) continue;
                    if (cur.consume_if(']')) return true;
                    return cur.fail(ae, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected ',' or ']' in JSON array");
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
            if constexpr (ScopeT::kIsStructScope) {
                const auto st = obj.template try_parse_ordered_fields<kFirstKeySpec, kNextKeySpec>(
                    [&]<size_t K, size_t /*I*/, auto ent, auto plain_ent>(Error& ke) __attribute__((always_inline))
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
                            cur.skip_json_ws();
                            if (cur.consume_if('}')) return dialect::OrderedFieldStep::EarlyEnd;
                            if (cur.eof()) {
                                ke = Error{ErrorCode::UnexpectedEof, cur.offset(), "unclosed JSON object"};
                                return dialect::OrderedFieldStep::Error;
                            }
                            if constexpr (plain_ent.len > 0u) {
                                if (cur.match_advance<plain_ent.len>(plain_ent.bytes.data())) [[likely]] {
                                    if (!cur.eof() && cur.peek_unchecked() == ' ') cur.advance(1u);
                                    return dialect::OrderedFieldStep::Matched;
                                }
                            }
                            return dialect::OrderedFieldStep::FallbackMidPair;
                        } else {
                            if constexpr (ent.len > 0u) {
                                if (cur.match_advance<ent.len>(ent.bytes.data())) [[likely]] {
                                    return dialect::OrderedFieldStep::Matched;
                                }
                            }
                            cur.skip_json_ws();
                            if (cur.consume_if('}')) return dialect::OrderedFieldStep::EarlyEnd;
                            if (!cur.consume_if(',')) {
                                ke = Error{cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                           cur.offset(), "expected ',' or '}' in JSON object"};
                                return dialect::OrderedFieldStep::Error;
                            }
                            cur.skip_json_ws();
                            if constexpr (plain_ent.len > 0u) {
                                if (cur.match_advance<plain_ent.len>(plain_ent.bytes.data())) [[likely]] {
                                    if (!cur.eof() && cur.peek_unchecked() == ' ') cur.advance(1u);
                                    return dialect::OrderedFieldStep::Matched;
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
                                    return dsl::scan_json_quoted(cur, fsink, fe);
                                }
                            } else if constexpr (std::is_arithmetic_v<FTarget> && !std::same_as<FTarget, bool>) {
                                if (fc == '-' || static_cast<uint8_t>(fc - '0') <= 9u) [[likely]] {
                                    return dsl::scan_json_number(cur, fsink, fe);
                                }
                            } else if constexpr (std::same_as<FTarget, bool>) {
                                if ((fc == 't' || fc == 'f') && cur.in_safe_zone()) [[likely]] {
                                    const char* const bp = cur.ptr();
                                    const bool is_t = (fc == 't');
                                    const uint64_t w = flexser::detail::load_u64_le(bp);
                                    const uint64_t exp_w = is_t ? 0x0000000065757274ULL : 0x00000065736C6166ULL;
                                    const uint64_t msk_w = is_t ? 0x00000000FFFFFFFFULL : 0x000000FFFFFFFFFFULL;
                                    const size_t adv = is_t ? 4u : 5u;
                                    if (((w ^ exp_w) & msk_w) == 0ULL && dsl::detail::kJsonStopLut[static_cast<uint8_t>(bp[adv])]) [[likely]] {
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
                    cur.skip_json_ws();
                    if (cur.consume_if('}')) return true;
                    if (!cur.consume_if(',')) {
                        return cur.fail(oe, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                        "expected ',' or '}' after JSON object fields");
                    }
                    cur.skip_json_ws();
                }
                return parse_general_members(cur, obj, oe);
            } else {
                if (!cur.eof() && cur.peek_unchecked() == '}') {
                    cur.advance(1u);
                    return true;
                }
                cur.skip_json_ws();
                if (cur.consume_if('}')) return true;
                return parse_general_members(cur, obj, oe);
            }
        }, err);

        cur.leave_depth();
        return ok;
    }

    template <typename ObjScope>
    [[nodiscard]] static bool parse_general_members(dsl::TextCursor& cur, ObjScope& obj, Error& err) {
        for (;;) {
            if (cur.eof() || cur.peek_unchecked() != '"') [[unlikely]] {
                return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected quoted key in JSON object");
            }
            cur.advance(1u);
            if (!scan_member_key_and_dispatch(cur, obj, err)) return false;

            if (!cur.eof() && cur.peek_unchecked() == ',') [[likely]] {
                cur.advance(1u);
                if (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked()) <= 0x20u) cur.skip_json_ws();
                continue;
            }
            if (!cur.eof() && cur.peek_unchecked() == '}') [[likely]] {
                cur.advance(1u);
                return true;
            }
            cur.skip_json_ws();
            if (cur.consume_if(',')) {
                cur.skip_json_ws();
                continue;
            }
            if (cur.consume_if('}')) return true;
            return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                            "expected ',' or '}' in JSON object");
        }
    }

    template <typename ObjScope>
    [[nodiscard]] static FLEXSER_AINLINE bool consume_colon_after_key(dsl::TextCursor& cur, Error& err) noexcept {
        if (!cur.eof() && cur.peek_unchecked() == ':') [[likely]] {
            cur.advance(1u);
            return true;
        }
        cur.skip_json_ws();
        if (cur.consume_if(':')) return true;
        return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                        "expected ':' after JSON object key");
    }

    template <typename ObjScope>
    [[nodiscard]] static bool scan_member_key_and_dispatch(dsl::TextCursor& cur, ObjScope& obj, Error& err) {
        const char* const start = cur.ptr();
        const size_t start_raw_off = cur.raw_offset();
        const char* const safe_end = cur.safe_end_ptr();
        const char* const end = cur.end_ptr();
        const char* resume = start;

        if (resume < safe_end) [[likely]] {
            const bool chk_u8 = cur.validate_utf8();
            for (int iter = 0; iter < 5 && resume < safe_end; ++iter) {
                const uint64_t w = flexser::detail::load_u64_le(resume);
                const uint64_t m = chk_u8 ? simd::quote_bs_ctrl_hi_mask_u64<'"'>(w)
                                          : simd::quote_bs_ctrl_mask_u64<'"'>(w);
                if (m == 0ULL) [[likely]] { resume += 8u; continue; }
                resume += static_cast<size_t>(std::countr_zero(m) >> 3);
                const uint8_t ch = static_cast<uint8_t>(*resume);
                if (ch == uint8_t('"')) [[likely]] {
                    const size_t len = static_cast<size_t>(resume - start);
                    cur.set_ptr(resume + 1u);
                    if (!consume_colon_after_key<ObjScope>(cur, err)) return false;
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
                                    "invalid UTF-8 in JSON object key"};
                        return false;
                    }
                    continue;
                }
                if (ch < 0x20u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax,
                                cur.bom_offset() + static_cast<size_t>(resume - cur.base_ptr()),
                                "unescaped ASCII control character in JSON object key"};
                    return false;
                }
                goto wide_key;
            }
        }

    wide_key:
        uint32_t dummy_aoff = 0;
        const char* out_data = nullptr;
        size_t out_len = 0;
        bool escaped = false;
        const char* after_q = nullptr;
        size_t eoff = 0;
        const ErrorCode ec = dsl::detail::scan_or_unescape_json_wide(
            start, resume, cur.end_ptr(), cur.validate_utf8(),
            false, true,
            nullptr, nullptr, dummy_aoff,
            out_data, out_len, escaped, after_q, eoff, cur.base_ptr());
        if (ec != ErrorCode::Ok) [[unlikely]] {
            err = Error{ec, cur.bom_offset() + eoff, "invalid JSON object key"};
            return false;
        }
        cur.set_ptr(after_q);
        if (!consume_colon_after_key<ObjScope>(cur, err)) return false;
        const dsl::StringToken ktok{std::string_view(out_data, out_len),
                                    escaped ? dsl::StringOrigin::ScratchUnescaped : dsl::StringOrigin::InputBorrowed,
                                    cur.bom_offset() + start_raw_off};
        return obj.on_key(ktok,
                          [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                          [&](Error& se) { return skip_value(cur, se); },
                          err);
    }
};

struct JsonEmitter {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = true;
    static constexpr bool kRawJsonNumbersOk = true;
    static constexpr bool kHasFastBatchEmit = true;
    static constexpr bool kSkipLeadingCommaOnFirstKey = true;
    static constexpr core::KeyFrameSpec kWriteKeySpec{",", ":", '"', nullptr, core::KeyLenMode::None};

    static FLEXSER_AINLINE void emit_null(flexser::detail::ByteSink& sink) { sink.put_raw("null", 4u); }
    static FLEXSER_AINLINE void emit_bool(flexser::detail::ByteSink& sink, bool v) { sink.put_bool(v); }
    static FLEXSER_AINLINE void emit_i64(flexser::detail::ByteSink& sink, int64_t v) { sink.put_i64(v); }
    static FLEXSER_AINLINE void emit_u64(flexser::detail::ByteSink& sink, uint64_t v) { sink.put_u64(v); }
    static FLEXSER_AINLINE void emit_f64(flexser::detail::ByteSink& sink, double v) {
        sink.put_f64<num::FloatStyle::Shortest>(v);
    }
    static FLEXSER_AINLINE void emit_string(flexser::detail::ByteSink& sink, std::string_view sv) {
        sink.put_double_quoted(sv);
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

    // Fast single-reservation hooks for `dialect::emit_reflected<JsonEmitter>`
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
            const size_t hit = simd::copy_json_escaped_fast(sv.data(), sv.size(), p);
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

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, ParseOptions opts = {}) {
        return detail::parse_dom_compiled(doc, input, opts);
    }
};

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, ParseOptions opts = {}) {
    return detail::parse_dom_compiled(doc, input, opts);
}

[[nodiscard]] inline Result<Document> parse(std::string_view input, ParseOptions opts = {}) {
    Document doc;
    auto r = detail::parse_dom_compiled(doc, input, opts);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, ParseOptions opts = {}) {
    return flexser::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return detail::parse_dom_compiled(d, sv, opts);
    });
}

[[nodiscard]] inline Result<Document> parse_inplace(char* buf, size_t len, ParseOptions opts = {}) {
    return parse(std::string_view(buf, len), opts);
}

[[nodiscard]] inline Result<void> validate(std::string_view input, ParseOptions opts = {}) {
    return detail::validate_compiled(input, opts);
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view input, T& out, ParseOptions opts = {}, bool forbid_views = false) {
    return dialect::read_direct_into<JsonDialect, T>(input, out, forbid_views, opts);
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view raw_input, ParseOptions opts = {}, bool forbid_views = false) {
    return dialect::read_direct<JsonDialect, T>(raw_input, forbid_views, opts);
}

void write_escaped_json_string(std::string& out, std::string_view s);

template <typename T>
void to_string_into(const T& val, std::string& out) {
    flexser::detail::ByteSink sink(out, 512u);
    dialect::emit_reflected<JsonEmitter>(sink, val);
    sink.finish_into_target();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(512u);
    dialect::emit_reflected<JsonEmitter>(sink, val);
    return sink.to_string();
}

void write_string_into(const Document& doc, std::string& out);
[[nodiscard]] std::string write_string(const Document& doc);

} // namespace flexser::json
