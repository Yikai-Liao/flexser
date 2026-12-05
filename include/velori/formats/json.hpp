// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json.hpp — Pure Lexy-Inspired RFC 8259 JSON Dialect & Emitter
// ----------------------------------------------------------------------------
// Replaces the legacy 4-header Stage-1/Stage-2/FlatStructLayout/JsonWriter
// stack with ONE deterministic `JsonDialect` + `JsonEmitter` built directly on
// `velori::dsl::TextCursor` and `velori::dialect::ScopedValueSink`:
//   - `json::validate`          -> `JsonDialect` + `ValidateSink`
//   - `json::parse` / `Parser`  -> `JsonDialect` + `TapeValueSink` (compiled in `libvelori`)
//   - `from_json` / `_into`     -> `JsonDialect` + `DirectSink<T>`
//   - `to_json` / `_into`       -> `dialect::emit_reflected<JsonEmitter>`
//   - `json::write_string`      -> Linear preorder `TapeView` serializer (`libvelori`)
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

namespace velori::json {

struct ParseOptions {
    bool validate_utf8 = true;
    uint32_t max_depth = 512;
};

namespace detail {

// Compiled iterative `SmallStack` untyped engines in `src/formats/json.cpp`
[[nodiscard]] bool skip_json_subtree(dsl::TextCursor& cur, Error& err) noexcept;
[[nodiscard]] Result<void> validate_compiled(std::string_view input, ParseOptions opts) noexcept;
[[nodiscard]] Result<void> parse_dom_compiled(Document& doc, std::string_view input, ParseOptions opts);
void write_dom_linear_into(velori::detail::ByteSink& sink, const Document& doc);

} // namespace detail

struct JsonDialect {
    static constexpr Format kFormat = Format::Json;
    static constexpr bool kStripUtf8Bom = true;
    static constexpr bool allows_reopened_paths = false;

    static constexpr core::KeyFrameSpec kFirstKeySpec{"", ":", '"', nullptr, core::KeyLenMode::None};
    static constexpr core::KeyFrameSpec kNextKeySpec{",", ":", '"', nullptr, core::KeyLenMode::None};

    [[nodiscard]] static VELORI_AINLINE bool skip_value(dsl::TextCursor& cur, Error& err) noexcept {
        return detail::skip_json_subtree(cur, err);
    }

    template <typename Sink>
    [[nodiscard]] static VELORI_AINLINE bool parse_value(dsl::TextCursor& cur, Sink& sink, Error& err) {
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
            case 't': {
                const size_t off = cur.offset();
                if (!cur.match_advance<4u>("true") ||
                    (!cur.eof() && !dsl::detail::kJsonStopLut[static_cast<uint8_t>(cur.peek_unchecked())])) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, off, "invalid JSON true literal"};
                    return false;
                }
                return sink.on_bool(true, off, err);
            }
            case 'f': {
                const size_t off = cur.offset();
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
                return cur.fail(err, ErrorCode::InvalidSyntax, "unexpected character in JSON value");
        }
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, ParseOptions opts = {}) {
        std::string_view input = raw_input;
        const size_t bom = velori::detail::strip_utf8_bom(input);
        dsl::TextCursor cur(input, opts.max_depth, opts.validate_utf8, bom);
        if (!parse_value(cur, sink, err)) return false;
        cur.skip_json_ws();
        if (!cur.eof()) [[unlikely]] {
            return cur.fail(err, ErrorCode::InvalidSyntax, "trailing tokens after JSON root");
        }
        return true;
    }

private:
    template <typename Sink>
    [[nodiscard]] static VELORI_AINLINE bool parse_array(dsl::TextCursor& cur, Sink& sink, Error& err) {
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
    [[nodiscard]] static VELORI_AINLINE bool parse_object(dsl::TextCursor& cur, Sink& sink, Error& err) {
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
                                    return dialect::OrderedFieldStep::Matched;
                                }
                            }
                            return dialect::OrderedFieldStep::FallbackMidPair;
                        }
                    },
                    [&](auto& fsink, Error& fe) __attribute__((always_inline)) -> bool {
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
    [[nodiscard]] static VELORI_AINLINE bool consume_colon_after_key(dsl::TextCursor& cur, Error& err) noexcept {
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
        const char* resume = start;
        uint64_t hi_acc = 0ULL;

        if (cur.in_safe_zone()) [[likely]] {
            for (size_t off = 0; off < 32u; off += 8u) {
                const uint64_t w = velori::detail::load_u64_le(start + off);
                const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                if (m == 0ULL) [[likely]] {
                    hi_acc |= w;
                    continue;
                }
                const size_t rel = static_cast<size_t>(std::countr_zero(m) >> 3);
                const size_t hit = off + rel;
                if (rel > 0u) hi_acc |= (w << ((8u - rel) * 8u));
                const char ch = start[hit];
                if (ch == '"') [[likely]] {
                    if (cur.validate_utf8() && (hi_acc & 0x8080808080808080ULL) != 0ULL) {
                        const size_t ok_len = utf8::valid_up_to(std::string_view(start, hit));
                        if (ok_len != hit) [[unlikely]] {
                            err = Error{ErrorCode::InvalidUtf8, cur.bom_offset() + start_raw_off + ok_len,
                                        "invalid UTF-8 in JSON object key"};
                            return false;
                        }
                    }
                    cur.set_ptr(start + hit + 1u);
                    if (!consume_colon_after_key<ObjScope>(cur, err)) return false;
                    const dsl::StringToken ktok{std::string_view(start, hit), dsl::StringOrigin::InputBorrowed,
                                                cur.bom_offset() + start_raw_off};
                    return obj.on_key(ktok,
                                      [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                                      [&](Error& se) { return skip_value(cur, se); },
                                      err);
                }
                if (static_cast<uint8_t>(ch) < 0x20u) [[unlikely]] {
                    err = Error{ErrorCode::InvalidSyntax, cur.bom_offset() + start_raw_off + hit,
                                "unescaped ASCII control character in JSON object key"};
                    return false;
                }
                resume = start + hit;
                goto wide_key;
            }
            resume = start + 32u;
        }

    wide_key:
        char stack_buf[512];
        std::string overflow_str;
        const char* out_data = nullptr;
        size_t out_len = 0;
        bool escaped = false;
        const char* after_q = nullptr;
        size_t eoff = 0;
        const ErrorCode ec = dsl::detail::scan_or_unescape_json_wide(
            start, resume, cur.end_ptr(), cur.validate_utf8(),
            (hi_acc & 0x8080808080808080ULL) != 0ULL, true,
            stack_buf, sizeof(stack_buf), overflow_str,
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

    static VELORI_AINLINE void emit_null(velori::detail::ByteSink& sink) { sink.put_raw("null", 4u); }
    static VELORI_AINLINE void emit_bool(velori::detail::ByteSink& sink, bool v) { sink.put_bool(v); }
    static VELORI_AINLINE void emit_i64(velori::detail::ByteSink& sink, int64_t v) { sink.put_i64(v); }
    static VELORI_AINLINE void emit_u64(velori::detail::ByteSink& sink, uint64_t v) { sink.put_u64(v); }
    static VELORI_AINLINE void emit_f64(velori::detail::ByteSink& sink, double v) {
        sink.put_f64<num::FloatStyle::Shortest>(v);
    }
    static VELORI_AINLINE void emit_string(velori::detail::ByteSink& sink, std::string_view sv) {
        sink.put_double_quoted(sv);
    }
    static VELORI_AINLINE void emit_bytes(velori::detail::ByteSink& sink, std::span<const std::byte> b) {
        sink.put_char('[');
        for (size_t i = 0; i < b.size(); ++i) {
            if (i > 0u) sink.put_char(',');
            sink.put_u64(static_cast<uint8_t>(b[i]));
        }
        sink.put_char(']');
    }

    static VELORI_AINLINE void begin_array(velori::detail::ByteSink& sink, size_t) { sink.put_char('['); }
    static VELORI_AINLINE void before_element(velori::detail::ByteSink& sink, size_t idx) {
        if (idx > 0u) sink.put_char(',');
    }
    static VELORI_AINLINE void end_array(velori::detail::ByteSink& sink) { sink.put_char(']'); }

    static VELORI_AINLINE void begin_object(velori::detail::ByteSink& sink, size_t) { sink.put_char('{'); }
    static VELORI_AINLINE void emit_key(velori::detail::ByteSink& sink, std::string_view k, size_t idx) {
        if (idx > 0u) sink.put_char(',');
        sink.put_double_quoted(k);
        sink.put_char(':');
    }
    static VELORI_AINLINE void end_object(velori::detail::ByteSink& sink) { sink.put_char('}'); }

    // Fast single-reservation hooks for `dialect::emit_reflected<JsonEmitter>`
    template <typename F>
    static VELORI_AINLINE size_t fast_field_max_bytes(const F& v) noexcept {
        using Clean = std::remove_cvref_t<F>;
        if constexpr (std::same_as<Clean, bool>) return 5u;
        else if constexpr (std::is_integral_v<Clean>) return 24u;
        else if constexpr (std::is_floating_point_v<Clean>) return 40u;
        else if constexpr (reflect::is_byte_span_v<Clean> || reflect::is_byte_vector_v<Clean>) return v.size() * 4u + 4u;
        else return std::string_view(v).size() + 4u;
    }

    static VELORI_AINLINE void write_begin_object_unchecked(char*& __restrict p, size_t) noexcept { *p++ = '{'; }
    static VELORI_AINLINE void write_end_object_unchecked(char*& __restrict p) noexcept { *p++ = '}'; }
    static VELORI_AINLINE void write_elem_sep_unchecked(char*& __restrict p) noexcept { *p++ = ','; }

    template <typename F>
    static VELORI_AINLINE void write_fast_scalar_unchecked(
        velori::detail::ByteSink& sink, char*& __restrict p, const F& v, size_t remaining_bound) {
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
    return velori::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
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
    velori::detail::ByteSink sink(out, 512u);
    dialect::emit_reflected<JsonEmitter>(sink, val);
    sink.finish_into_target();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    velori::detail::ByteSink sink(512u);
    dialect::emit_reflected<JsonEmitter>(sink, val);
    return sink.to_string();
}

void write_string_into(const Document& doc, std::string& out);
[[nodiscard]] std::string write_string(const Document& doc);

} // namespace velori::json
