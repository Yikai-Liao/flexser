// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json5.hpp — ECMA-51 JSON5 Dialect & Canonical Emitter
// ============================================================================

#include "../core/dialect.hpp"
#include "../core/document.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace flexser::json5 {

namespace detail {

[[nodiscard]] constexpr int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

[[nodiscard]] constexpr bool is_ident_start_ascii(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

[[nodiscard]] constexpr bool is_ident_cont_ascii(char c) noexcept {
    return is_ident_start_ascii(c) || (c >= '0' && c <= '9');
}

[[nodiscard]] inline bool skip_ws_and_comments(dsl::TextCursor& cur, Error& err) noexcept {
    while (!cur.eof()) {
        const uint8_t b = static_cast<uint8_t>(cur.peek_unchecked());
        if (b == ' ' || b == '\t' || b == '\n' || b == '\r' || b == '\v' || b == '\f') {
            cur.advance();
            continue;
        }
        if (b == '/') {
            if (cur.remaining() >= 2u && cur.ptr()[1] == '/') {
                cur.advance(2u);
                while (!cur.eof()) {
                    const char c = cur.peek_unchecked();
                    if (c == '\n' || c == '\r') break;
                    if (static_cast<uint8_t>(c) == 0xE2u && cur.remaining() >= 3u &&
                        static_cast<uint8_t>(cur.ptr()[1]) == 0x80u &&
                        (static_cast<uint8_t>(cur.ptr()[2]) == 0xA8u || static_cast<uint8_t>(cur.ptr()[2]) == 0xA9u)) {
                        break;
                    }
                    cur.advance();
                }
                continue;
            }
            if (cur.remaining() >= 2u && cur.ptr()[1] == '*') {
                const size_t open_off = cur.offset();
                cur.advance(2u);
                bool closed = false;
                while (cur.remaining() >= 2u) {
                    if (cur.ptr()[0] == '*' && cur.ptr()[1] == '/') {
                        cur.advance(2u);
                        closed = true;
                        break;
                    }
                    cur.advance();
                }
                if (!closed) {
                    err = Error{ErrorCode::UnexpectedEof, open_off, "unterminated JSON5 block comment"};
                    return false;
                }
                continue;
            }
            break;
        }
        if (b == 0xC2u && cur.remaining() >= 2u && static_cast<uint8_t>(cur.ptr()[1]) == 0xA0u) {
            cur.advance(2u);
            continue;
        }
        if (b == 0xE2u && cur.remaining() >= 3u) {
            const uint8_t b1 = static_cast<uint8_t>(cur.ptr()[1]);
            const uint8_t b2 = static_cast<uint8_t>(cur.ptr()[2]);
            if ((b1 == 0x80u && ((b2 >= 0x80u && b2 <= 0x8Au) || b2 == 0xA8u || b2 == 0xA9u || b2 == 0xAFu)) ||
                (b1 == 0x81u && b2 == 0x9Fu)) {
                cur.advance(3u);
                continue;
            }
        }
        if (b == 0xE3u && cur.remaining() >= 3u &&
            static_cast<uint8_t>(cur.ptr()[1]) == 0x80u && static_cast<uint8_t>(cur.ptr()[2]) == 0x80u) {
            cur.advance(3u);
            continue;
        }
        if (b == 0xEFu && cur.remaining() >= 3u &&
            static_cast<uint8_t>(cur.ptr()[1]) == 0xBBu && static_cast<uint8_t>(cur.ptr()[2]) == 0xBFu) {
            cur.advance(3u);
            continue;
        }
        break;
    }
    return true;
}

[[nodiscard]] inline bool read_u4(dsl::TextCursor& cur, uint32_t& out) noexcept {
    if (cur.remaining() < 4u) return false;
    uint32_t acc = 0;
    for (size_t i = 0; i < 4u; ++i) {
        const int h = hex_val(cur.ptr()[i]);
        if (h < 0) return false;
        acc = (acc << 4u) | static_cast<uint32_t>(h);
    }
    cur.advance(4u);
    out = acc;
    return true;
}

[[nodiscard]] inline bool scan_quoted_token(
    dsl::TextCursor& cur, char quote, dsl::StringToken& out, std::string& scratch, Error& err) {
    const size_t open_off = cur.offset();
    cur.advance(); // consume opening quote
    const char* const start = cur.ptr();
    const size_t payload_off = cur.offset();

    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (c == quote) {
            const size_t len = static_cast<size_t>(cur.ptr() - start);
            cur.advance();
            out = dsl::StringToken{std::string_view(start, len), dsl::StringOrigin::InputBorrowed, payload_off};
            return true;
        }
        if (c == '\\') break;
        if (c == '\n' || c == '\r') {
            return cur.fail(err, ErrorCode::InvalidSyntax, "unescaped newline in JSON5 string");
        }
        cur.advance();
    }
    if (cur.eof()) {
        err = Error{ErrorCode::UnexpectedEof, open_off, "unterminated JSON5 string"};
        return false;
    }

    scratch.assign(start, static_cast<size_t>(cur.ptr() - start));
    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (c == quote) {
            cur.advance();
            out = dsl::StringToken{scratch, dsl::StringOrigin::ScratchUnescaped, payload_off};
            return true;
        }
        if (c == '\n' || c == '\r') {
            return cur.fail(err, ErrorCode::InvalidSyntax, "unescaped newline in JSON5 string");
        }
        if (c != '\\') {
            scratch.push_back(c);
            cur.advance();
            continue;
        }
        cur.advance(); // '\'
        if (cur.eof()) {
            err = Error{ErrorCode::UnexpectedEof, open_off, "unterminated escape in JSON5 string"};
            return false;
        }
        const char e = cur.peek_unchecked();
        if (e == '\n') { cur.advance(); continue; }
        if (e == '\r') {
            cur.advance();
            (void)cur.consume_if('\n');
            continue;
        }
        if (static_cast<uint8_t>(e) == 0xE2u && cur.remaining() >= 3u &&
            static_cast<uint8_t>(cur.ptr()[1]) == 0x80u &&
            (static_cast<uint8_t>(cur.ptr()[2]) == 0xA8u || static_cast<uint8_t>(cur.ptr()[2]) == 0xA9u)) {
            cur.advance(3u);
            continue;
        }
        cur.advance();
        switch (e) {
            case '\'': scratch.push_back('\''); break;
            case '"':  scratch.push_back('"'); break;
            case '\\': scratch.push_back('\\'); break;
            case 'b':  scratch.push_back('\b'); break;
            case 'f':  scratch.push_back('\f'); break;
            case 'n':  scratch.push_back('\n'); break;
            case 'r':  scratch.push_back('\r'); break;
            case 't':  scratch.push_back('\t'); break;
            case 'v':  scratch.push_back('\v'); break;
            case '0':
                if (!cur.eof() && cur.peek_unchecked() >= '0' && cur.peek_unchecked() <= '9') {
                    return cur.fail(err, ErrorCode::InvalidEscape, "octal escape forbidden in JSON5");
                }
                scratch.push_back('\0');
                break;
            case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9':
                return cur.fail(err, ErrorCode::InvalidEscape, "digit escape forbidden in JSON5");
            case 'x': {
                if (cur.remaining() < 2u) return cur.fail(err, ErrorCode::InvalidEscape, "truncated \\xHH escape");
                const int hi = hex_val(cur.ptr()[0]);
                const int lo = hex_val(cur.ptr()[1]);
                if (hi < 0 || lo < 0) return cur.fail(err, ErrorCode::InvalidEscape, "invalid \\xHH escape");
                cur.advance(2u);
                const uint32_t byte_cp = static_cast<uint32_t>((hi << 4) | lo);
                (void)dsl::append_utf8_codepoint(scratch, byte_cp);
                break;
            }
            case 'u': {
                uint32_t u1 = 0;
                if (!read_u4(cur, u1)) return cur.fail(err, ErrorCode::InvalidEscape, "invalid \\uXXXX escape");
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    if (cur.remaining() >= 6u && cur.ptr()[0] == '\\' && cur.ptr()[1] == 'u') {
                        cur.advance(2u);
                        uint32_t u2 = 0;
                        if (read_u4(cur, u2) && u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                            const uint32_t cp = 0x10000u + (((u1 - 0xD800u) << 10u) | (u2 - 0xDC00u));
                            (void)dsl::append_utf8_codepoint(scratch, cp);
                            break;
                        }
                    }
                    return cur.fail(err, ErrorCode::InvalidEscape, "unpaired surrogate in JSON5 string");
                }
                if (!dsl::append_utf8_codepoint(scratch, u1)) {
                    return cur.fail(err, ErrorCode::InvalidEscape, "unpaired low surrogate in JSON5 string");
                }
                break;
            }
            default:
                scratch.push_back(e);
                break;
        }
    }
    err = Error{ErrorCode::UnexpectedEof, open_off, "unterminated JSON5 string"};
    return false;
}

[[nodiscard]] inline bool scan_ident_key(
    dsl::TextCursor& cur, dsl::StringToken& out, std::string& scratch, Error& err) {
    const size_t start_off = cur.offset();
    const char* const start = cur.ptr();
    if (cur.eof()) return cur.fail(err, ErrorCode::InvalidSyntax, "expected JSON5 object key");

    const char c0 = cur.peek_unchecked();
    if (c0 != '\\' && !is_ident_start_ascii(c0) && static_cast<uint8_t>(c0) < 0x80u) {
        return cur.fail(err, ErrorCode::InvalidSyntax, "invalid unquoted JSON5 key start");
    }

    bool has_escape = false;
    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (is_ident_cont_ascii(c) || (static_cast<uint8_t>(c) >= 0x80u &&
            !(static_cast<uint8_t>(c) == 0xC2u && cur.remaining() >= 2u && static_cast<uint8_t>(cur.ptr()[1]) == 0xA0u))) {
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
                return cur.fail(err, ErrorCode::InvalidEscape, "only \\uXXXX escapes allowed in JSON5 identifier");
            }
            cur.advance(2u);
            uint32_t u = 0;
            if (!read_u4(cur, u) || !dsl::append_utf8_codepoint(scratch, u)) {
                return cur.fail(err, ErrorCode::InvalidEscape, "invalid \\uXXXX in JSON5 identifier");
            }
            continue;
        }
        break;
    }

    if (!has_escape) {
        const size_t len = static_cast<size_t>(cur.ptr() - start);
        if (len == 0u) return cur.fail(err, ErrorCode::InvalidSyntax, "empty JSON5 identifier key");
        out = dsl::StringToken{std::string_view(start, len), dsl::StringOrigin::InputBorrowed, start_off};
    } else {
        if (scratch.empty()) return cur.fail(err, ErrorCode::InvalidSyntax, "empty JSON5 identifier key");
        out = dsl::StringToken{scratch, dsl::StringOrigin::ScratchUnescaped, start_off};
    }
    return true;
}

[[nodiscard]] constexpr bool is_json5_delim(char c) noexcept {
    return c == ',' || c == '}' || c == ']' || c == ':' || c == '/' ||
           c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

template <typename Sink>
[[nodiscard]] bool parse_value(dsl::TextCursor& cur, Sink& sink, Error& err);

template <typename Sink>
[[nodiscard]] bool parse_number_or_lit(dsl::TextCursor& cur, Sink& sink, Error& err) {
    const size_t start_off = cur.offset();
    const char c0 = cur.peek_unchecked();

    if (c0 == 'n' && cur.match_advance<4>("null") && (cur.eof() || is_json5_delim(cur.peek_unchecked()))) {
        return sink.on_null(start_off, err);
    }
    if (c0 == 't' && cur.match_advance<4>("true") && (cur.eof() || is_json5_delim(cur.peek_unchecked()))) {
        return sink.on_bool(true, start_off, err);
    }
    if (c0 == 'f' && cur.match_advance<5>("false") && (cur.eof() || is_json5_delim(cur.peek_unchecked()))) {
        return sink.on_bool(false, start_off, err);
    }
    if (c0 == 'I' && cur.match_advance<8>("Infinity") && (cur.eof() || is_json5_delim(cur.peek_unchecked()))) {
        return sink.on_f64(std::numeric_limits<double>::infinity(), start_off, err);
    }
    if (c0 == 'N' && cur.match_advance<3>("NaN") && (cur.eof() || is_json5_delim(cur.peek_unchecked()))) {
        return sink.on_f64(std::numeric_limits<double>::quiet_NaN(), start_off, err);
    }

    const char* const raw_start = cur.ptr();
    bool neg = false;
    bool has_plus = false;
    if (c0 == '-' || c0 == '+') {
        neg = (c0 == '-');
        has_plus = (c0 == '+');
        cur.advance();
        if (cur.eof()) return cur.fail_at(err, ErrorCode::InvalidNumber, start_off - cur.bom_offset(), "lone sign in JSON5");
        if (cur.match_advance<8>("Infinity") && (cur.eof() || is_json5_delim(cur.peek_unchecked()))) {
            return sink.on_f64(neg ? -std::numeric_limits<double>::infinity()
                                   : std::numeric_limits<double>::infinity(), start_off, err);
        }
        if (cur.match_advance<3>("NaN") && (cur.eof() || is_json5_delim(cur.peek_unchecked()))) {
            return sink.on_f64(std::numeric_limits<double>::quiet_NaN(), start_off, err);
        }
    }

    // Hexadecimal integer: [+-]? 0[xX][0-9a-fA-F]+
    if (cur.remaining() >= 2u && cur.ptr()[0] == '0' && (cur.ptr()[1] == 'x' || cur.ptr()[1] == 'X')) {
        cur.advance(2u);
        if (cur.eof() || hex_val(cur.peek_unchecked()) < 0) {
            err = Error{ErrorCode::InvalidNumber, start_off, "missing hex digits after 0x"};
            return false;
        }
        uint64_t acc = 0;
        while (!cur.eof()) {
            const int h = hex_val(cur.peek_unchecked());
            if (h < 0) break;
            if (acc > (std::numeric_limits<uint64_t>::max() >> 4u)) {
                err = Error{ErrorCode::InvalidNumber, start_off, "JSON5 hex integer overflow"};
                return false;
            }
            acc = (acc << 4u) | static_cast<uint64_t>(h);
            cur.advance();
        }
        if (!cur.eof() && !is_json5_delim(cur.peek_unchecked()) && static_cast<uint8_t>(cur.peek_unchecked()) < 0x80u) {
            err = Error{ErrorCode::InvalidNumber, start_off, "invalid trailing character in JSON5 hex integer"};
            return false;
        }
        if (neg) {
            constexpr uint64_t kMaxNeg = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
            if (acc > kMaxNeg) {
                err = Error{ErrorCode::InvalidNumber, start_off, "negative JSON5 hex overflow"};
                return false;
            }
            const int64_t iv = (acc == kMaxNeg) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(acc);
            return sink.on_i64(iv, start_off, err);
        }
        if (acc <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return sink.on_i64(static_cast<int64_t>(acc), start_off, err);
        }
        return sink.on_u64(acc, start_off, err);
    }

    // Decimal integer or float (supporting leading `.5`, trailing `5.`, `+` sign)
    const char* const digits_start = cur.ptr();
    bool leading_dot = false;
    bool trailing_dot = false;
    bool is_float = false;

    if (cur.peek() == '.') {
        leading_dot = true;
        is_float = true;
        cur.advance();
        if (cur.eof() || static_cast<uint8_t>(cur.peek_unchecked() - '0') > 9u) {
            err = Error{ErrorCode::InvalidNumber, start_off, "expected digit after leading '.'"};
            return false;
        }
        while (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked() - '0') <= 9u) cur.advance();
    } else {
        const uint8_t d0 = static_cast<uint8_t>(cur.peek() - '0');
        if (d0 > 9u) {
            err = Error{ErrorCode::InvalidSyntax, start_off, "unexpected token in JSON5"};
            return false;
        }
        cur.advance();
        if (d0 == 0u) {
            if (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked() - '0') <= 9u) {
                err = Error{ErrorCode::InvalidNumber, start_off, "leading zero forbidden in JSON5"};
                return false;
            }
        } else {
            while (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked() - '0') <= 9u) cur.advance();
        }
        if (!cur.eof() && cur.peek_unchecked() == '.') {
            is_float = true;
            cur.advance();
            if (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked() - '0') <= 9u) {
                while (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked() - '0') <= 9u) cur.advance();
            } else {
                trailing_dot = true;
            }
        }
    }

    const char* const before_exp = cur.ptr();
    if (!cur.eof() && (cur.peek_unchecked() == 'e' || cur.peek_unchecked() == 'E')) {
        is_float = true;
        cur.advance();
        if (!cur.eof() && (cur.peek_unchecked() == '+' || cur.peek_unchecked() == '-')) cur.advance();
        if (cur.eof() || static_cast<uint8_t>(cur.peek_unchecked() - '0') > 9u) {
            err = Error{ErrorCode::InvalidNumber, start_off, "missing exponent digits in JSON5 number"};
            return false;
        }
        while (!cur.eof() && static_cast<uint8_t>(cur.peek_unchecked() - '0') <= 9u) cur.advance();
    }

    if (!cur.eof() && !is_json5_delim(cur.peek_unchecked()) && static_cast<uint8_t>(cur.peek_unchecked()) < 0x80u) {
        err = Error{ErrorCode::InvalidNumber, start_off, "invalid trailing character in JSON5 number"};
        return false;
    }

    if (!has_plus && !leading_dot && !trailing_dot) {
        const std::string_view canonical(raw_start, static_cast<size_t>(cur.ptr() - raw_start));
        return sink.on_number(dsl::NumberToken{canonical, start_off, is_float ? NodeKind::Float : NodeKind::Int}, err);
    }

    if (!is_float) {
        const std::string_view unsigned_digits(digits_start, static_cast<size_t>(cur.ptr() - digits_start));
        return sink.on_number(dsl::NumberToken{unsigned_digits, start_off, NodeKind::Int}, err);
    }

    std::string norm;
    norm.reserve(static_cast<size_t>(cur.ptr() - raw_start) + 2u);
    if (neg) norm.push_back('-');
    if (leading_dot) norm.push_back('0');
    norm.append(digits_start, static_cast<size_t>(before_exp - digits_start));
    if (trailing_dot) norm.push_back('0');
    norm.append(before_exp, static_cast<size_t>(cur.ptr() - before_exp));

    double dv = 0.0;
    if (!num::detail::read_strict_number<double>(norm, dv)) {
        err = Error{ErrorCode::InvalidNumber, start_off, "JSON5 floating-point overflow"};
        return false;
    }
    return sink.on_f64(dv, start_off, err);
}

template <typename Sink>
[[nodiscard]] bool parse_value(dsl::TextCursor& cur, Sink& sink, Error& err) {
    if (!skip_ws_and_comments(cur, err)) return false;
    if (cur.eof()) return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF expecting JSON5 value");

    const char c = cur.peek_unchecked();
    if (c == '"' || c == '\'') {
        std::string scratch;
        dsl::StringToken tok;
        if (!scan_quoted_token(cur, c, tok, scratch, err)) return false;
        return sink.on_string(tok, err);
    }
    if (c == '{') {
        if (!cur.enter_depth(err)) return false;
        const size_t open_off = cur.offset();
        cur.advance();
        const bool ok = sink.enter_object(0u, open_off, [&](auto& obj, Error& oe) -> bool {
            std::string kscratch;
            if (!skip_ws_and_comments(cur, oe)) return false;
            if (cur.consume_if('}')) return true;
            for (;;) {
                if (!skip_ws_and_comments(cur, oe)) return false;
                if (cur.consume_if('}')) return true; // trailing comma allowed!
                if (cur.eof()) {
                    oe = Error{ErrorCode::UnexpectedEof, open_off, "unterminated JSON5 object"};
                    return false;
                }
                dsl::StringToken ktok;
                const char kc = cur.peek_unchecked();
                if (kc == '"' || kc == '\'') {
                    if (!scan_quoted_token(cur, kc, ktok, kscratch, oe)) return false;
                } else {
                    if (!scan_ident_key(cur, ktok, kscratch, oe)) return false;
                }
                if (!skip_ws_and_comments(cur, oe)) return false;
                if (!cur.consume_if(':')) {
                    return cur.fail(oe, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                    "expected ':' after JSON5 key");
                }
                if (!obj.on_key(
                        ktok,
                        [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                        [&](Error& se) {
                            dialect::ValidateSink skip{};
                            return parse_value(cur, skip, se);
                        },
                        oe)) {
                    return false;
                }
                if (!skip_ws_and_comments(cur, oe)) return false;
                if (cur.consume_if(',')) continue;
                if (cur.consume_if('}')) return true;
                return cur.fail(oe, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected ',' or '}' in JSON5 object");
            }
        }, err);
        cur.leave_depth();
        return ok;
    }
    if (c == '[') {
        if (!cur.enter_depth(err)) return false;
        const size_t open_off = cur.offset();
        cur.advance();
        const bool ok = sink.enter_array(0u, open_off, [&](auto& arr, Error& ae) -> bool {
            if (!skip_ws_and_comments(cur, ae)) return false;
            if (cur.consume_if(']')) return true;
            for (;;) {
                if (!skip_ws_and_comments(cur, ae)) return false;
                if (cur.consume_if(']')) return true; // trailing comma allowed!
                if (cur.eof()) {
                    ae = Error{ErrorCode::UnexpectedEof, open_off, "unterminated JSON5 array"};
                    return false;
                }
                if (!arr.next_element([&](auto& esink, Error& ee) { return parse_value(cur, esink, ee); }, ae)) {
                    return false;
                }
                if (!skip_ws_and_comments(cur, ae)) return false;
                if (cur.consume_if(',')) continue;
                if (cur.consume_if(']')) return true;
                return cur.fail(ae, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                                "expected ',' or ']' in JSON5 array");
            }
        }, err);
        cur.leave_depth();
        return ok;
    }
    return parse_number_or_lit(cur, sink, err);
}

} // namespace detail

struct Json5Dialect {
    static constexpr Format kFormat = Format::Json5;
    static constexpr bool kStripUtf8Bom = true;

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (validate_utf8 && !utf8::validate(input)) {
            err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8 in JSON5"};
            return false;
        }
        dsl::TextCursor cur(input, 512u, validate_utf8, bom);
        if (!detail::parse_value(cur, sink, err)) return false;
        if (!detail::skip_ws_and_comments(cur, err)) return false;
        if (!cur.eof()) return cur.fail(err, ErrorCode::TrailingContent, "trailing content after JSON5 value");
        return true;
    }
};

struct Json5Emitter {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = false;

    [[nodiscard]] static constexpr bool is_bare_key(std::string_view k) noexcept {
        if (k.empty() || !detail::is_ident_start_ascii(k[0])) return false;
        for (size_t i = 1u; i < k.size(); ++i) {
            if (!detail::is_ident_cont_ascii(k[i])) return false;
        }
        return true;
    }

    static void emit_null(flexser::detail::ByteSink& s) { s.put_raw("null", 4u); }
    static void emit_bool(flexser::detail::ByteSink& s, bool v) { s.put_bool(v); }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { s.put_i64(v); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { s.put_u64(v); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) {
        if (std::isnan(v)) { s.put_raw("NaN", 3u); return; }
        if (std::isinf(v)) {
            if (v < 0) s.put_raw("-Infinity", 9u);
            else s.put_raw("Infinity", 8u);
            return;
        }
        s.put_f64<num::FloatStyle::Shortest>(v);
    }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) {
        s.put_char('"');
        esc::put_json_escaped(s, sv);
        s.put_char('"');
    }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) {
        emit_string(s, std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
    }
    static void begin_array(flexser::detail::ByteSink& s, size_t) { s.put_char('['); }
    static void before_element(flexser::detail::ByteSink& s, size_t idx) { if (idx > 0u) s.put_char(','); }
    static void end_array(flexser::detail::ByteSink& s) { s.put_char(']'); }
    static void begin_object(flexser::detail::ByteSink& s, size_t) { s.put_char('{'); }
    static void emit_key(flexser::detail::ByteSink& s, std::string_view k, size_t idx) {
        if (idx > 0u) s.put_char(',');
        if (is_bare_key(k)) s.put_sv(k);
        else emit_string(s, k);
        s.put_char(':');
    }
    static void end_object(flexser::detail::ByteSink& s) { s.put_char('}'); }
};

[[nodiscard]] inline Result<void> validate(std::string_view input, bool validate_utf8 = true) {
    return dialect::validate<Json5Dialect>(input, validate_utf8);
}
[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
    return dialect::parse_dom_into<Json5Dialect>(doc, input, validate_utf8);
}
[[nodiscard]] inline Result<Document> parse(std::string_view input, bool validate_utf8 = true) {
    Document doc;
    auto r = parse_into(doc, input, validate_utf8);
    if (!r) return r.error();
    return doc;
}
template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {
    return dialect::read_direct<Json5Dialect, T>(input, forbid_views, true);
}
template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false) {
    return dialect::read_direct_into<Json5Dialect, T>(input, out, forbid_views, true);
}
template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    dialect::emit_reflected<Json5Emitter>(sink, val);
    return sink.to_string();
}
[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    dialect::emit_dom_node<Json5Emitter>(sink, doc.root());
    return sink.to_string();
}

} // namespace flexser::json5
