// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/hjson.hpp — Hjson Human JSON Dialect (Braceless, '''Multiline''', Quoteless)
// ============================================================================

#include "../core/dialect.hpp"
#include "../core/document.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace flexser::hjson {

namespace detail {

[[nodiscard]] constexpr int hex_nib(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

// Skips whitespace & Hjson comments (`#`, `//`, `/* ... */`), tracking whether `\n` was crossed.
[[nodiscard]] inline bool skip_ws_comments(dsl::TextCursor& cur, bool& saw_nl, Error& err) noexcept {
    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (c == ' ' || c == '\t' || c == '\r') { cur.advance(); continue; }
        if (c == '\n') { saw_nl = true; cur.advance(); continue; }
        if (c == '#') {
            cur.advance();
            while (!cur.eof() && cur.peek_unchecked() != '\n') cur.advance();
            continue;
        }
        if (c == '/' && cur.remaining() >= 2u) {
            if (cur.ptr()[1] == '/') {
                cur.advance(2u);
                while (!cur.eof() && cur.peek_unchecked() != '\n') cur.advance();
                continue;
            }
            if (cur.ptr()[1] == '*') {
                const size_t open_off = cur.offset();
                cur.advance(2u);
                bool closed = false;
                while (cur.remaining() >= 2u) {
                    if (cur.ptr()[0] == '\n') saw_nl = true;
                    if (cur.ptr()[0] == '*' && cur.ptr()[1] == '/') {
                        cur.advance(2u);
                        closed = true;
                        break;
                    }
                    cur.advance();
                }
                if (!closed) {
                    err = Error{ErrorCode::UnexpectedEof, open_off, "unterminated Hjson block comment"};
                    return false;
                }
                continue;
            }
        }
        break;
    }
    return true;
}

[[nodiscard]] inline size_t current_column(const dsl::TextCursor& cur) noexcept {
    const char* const base = cur.base_ptr();
    const char* p = cur.ptr();
    while (p > base && p[-1] != '\n') --p;
    return static_cast<size_t>(cur.ptr() - p);
}

[[nodiscard]] inline bool scan_multiline_str(
    dsl::TextCursor& cur, dsl::StringToken& out, std::string& scratch, Error& err) {
    const size_t open_off = cur.offset();
    const size_t indent_col = current_column(cur);
    cur.advance(3u); // consume '''
    scratch.clear();

    // Skip optional spaces/tabs on opening line; if followed by newline, consume first newline
    const char* line_ws = cur.ptr();
    while (!cur.eof() && (cur.peek_unchecked() == ' ' || cur.peek_unchecked() == '\t')) cur.advance();
    if (cur.consume_if('\r')) (void)cur.consume_if('\n');
    else if (!cur.consume_if('\n')) cur.set_ptr(line_ws);

    bool at_line_start = (cur.ptr() != line_ws || (cur.ptr() > cur.base_ptr() && cur.ptr()[-1] == '\n'));
    while (cur.remaining() >= 3u) {
        if (cur.ptr()[0] == '\'' && cur.ptr()[1] == '\'' && cur.ptr()[2] == '\'') {
            cur.advance(3u);
            // Strip trailing horizontal whitespace and final newline before closing '''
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
    err = Error{ErrorCode::UnexpectedEof, open_off, "unterminated Hjson ''' multiline string"};
    return false;
}

[[nodiscard]] inline bool scan_quoted_str(
    dsl::TextCursor& cur, char quote, dsl::StringToken& out, std::string& scratch, Error& err) {
    const size_t open_off = cur.offset();
    cur.advance();
    const char* const start = cur.ptr();
    const size_t pay_off = cur.offset();
    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (c == quote) {
            const size_t len = static_cast<size_t>(cur.ptr() - start);
            cur.advance();
            out = dsl::StringToken{std::string_view(start, len), dsl::StringOrigin::InputBorrowed, pay_off};
            return true;
        }
        if (c == '\\') break;
        if (static_cast<uint8_t>(c) < 0x20u && c != '\t') {
            return cur.fail(err, ErrorCode::InvalidSyntax, "control character in Hjson quoted string");
        }
        cur.advance();
    }
    if (cur.eof()) { err = Error{ErrorCode::UnexpectedEof, open_off, "unterminated Hjson string"}; return false; }

    scratch.assign(start, static_cast<size_t>(cur.ptr() - start));
    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (c == quote) {
            cur.advance();
            out = dsl::StringToken{scratch, dsl::StringOrigin::ScratchUnescaped, pay_off};
            return true;
        }
        if (static_cast<uint8_t>(c) < 0x20u && c != '\t') {
            return cur.fail(err, ErrorCode::InvalidSyntax, "control character in Hjson quoted string");
        }
        if (c != '\\') { scratch.push_back(c); cur.advance(); continue; }
        cur.advance();
        if (cur.eof()) { err = Error{ErrorCode::UnexpectedEof, open_off, "truncated escape"}; return false; }
        const char e = cur.peek_unchecked();
        cur.advance();
        switch (e) {
            case '"':  scratch.push_back('"'); break;
            case '\'': scratch.push_back('\''); break;
            case '\\': scratch.push_back('\\'); break;
            case '/':  scratch.push_back('/'); break;
            case 'b':  scratch.push_back('\b'); break;
            case 'f':  scratch.push_back('\f'); break;
            case 'n':  scratch.push_back('\n'); break;
            case 'r':  scratch.push_back('\r'); break;
            case 't':  scratch.push_back('\t'); break;
            case 'u': {
                auto u4 = [&](uint32_t& u) -> bool {
                    if (cur.remaining() < 4u) return false;
                    uint32_t v = 0;
                    for (size_t i = 0; i < 4u; ++i) {
                        const int h = hex_nib(cur.ptr()[i]);
                        if (h < 0) return false;
                        v = (v << 4u) | static_cast<uint32_t>(h);
                    }
                    cur.advance(4u);
                    u = v;
                    return true;
                };
                uint32_t u1 = 0;
                if (!u4(u1)) return cur.fail(err, ErrorCode::InvalidEscape, "invalid \\uXXXX in Hjson");
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    if (cur.remaining() >= 6u && cur.ptr()[0] == '\\' && cur.ptr()[1] == 'u') {
                        cur.advance(2u);
                        uint32_t u2 = 0;
                        if (u4(u2) && u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                            const uint32_t cp = 0x10000u + (((u1 - 0xD800u) << 10u) | (u2 - 0xDC00u));
                            (void)dsl::append_utf8_codepoint(scratch, cp);
                            break;
                        }
                    }
                    return cur.fail(err, ErrorCode::InvalidEscape, "unpaired surrogate in Hjson");
                }
                if (!dsl::append_utf8_codepoint(scratch, u1)) {
                    return cur.fail(err, ErrorCode::InvalidEscape, "invalid surrogate in Hjson");
                }
                break;
            }
            default: return cur.fail(err, ErrorCode::InvalidEscape, "unknown escape in Hjson string");
        }
    }
    err = Error{ErrorCode::UnexpectedEof, open_off, "unterminated Hjson string"};
    return false;
}

[[nodiscard]] inline bool scan_quoteless_key(dsl::TextCursor& cur, dsl::StringToken& out, Error& err) noexcept {
    const size_t start_off = cur.offset();
    const char* const start = cur.ptr();
    while (!cur.eof()) {
        const char c = cur.peek_unchecked();
        if (c == ':') break;
        if (c == ',' || c == '[' || c == ']' || c == '{' || c == '}' || c == '\n' || c == '\r' ||
            static_cast<uint8_t>(c) < 0x20u) {
            return cur.fail(err, ErrorCode::InvalidSyntax, "invalid character in Hjson quoteless key");
        }
        cur.advance();
    }
    if (cur.eof() || cur.peek_unchecked() != ':') {
        err = Error{ErrorCode::InvalidSyntax, start_off, "expected ':' after Hjson key"};
        return false;
    }
    size_t len = static_cast<size_t>(cur.ptr() - start);
    while (len > 0u && (start[len - 1u] == ' ' || start[len - 1u] == '\t')) --len;
    if (len == 0u) {
        err = Error{ErrorCode::InvalidSyntax, start_off, "empty Hjson key"};
        return false;
    }
    out = dsl::StringToken{std::string_view(start, len), dsl::StringOrigin::InputBorrowed, start_off};
    return true;
}

[[nodiscard]] inline bool followed_by_scalar_end(const char* p, const char* end) noexcept {
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    if (p >= end) return true;
    const char c = *p;
    if (c == ',' || c == ']' || c == '}' || c == '\n' || c == '\r' || c == '#') return true;
    if (c == '/' && (p + 1 < end) && (p[1] == '/' || p[1] == '*')) return true;
    return false;
}

[[nodiscard]] inline bool match_strict_json_num_span(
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
    if (!followed_by_scalar_end(p, end)) return false;
    out_after = p;
    return true;
}

template <typename Sink>
[[nodiscard]] bool parse_value(dsl::TextCursor& cur, Sink& sink, Error& err);

template <typename ObjScope>
[[nodiscard]] bool parse_object_members(
    dsl::TextCursor& cur, ObjScope& obj, bool braceless, size_t open_off, Error& err) {
    std::string kscratch;
    bool saw_nl = true;
    for (;;) {
        if (!skip_ws_comments(cur, saw_nl, err)) return false;
        if (braceless) {
            if (cur.eof()) return true;
        } else {
            if (cur.consume_if('}')) return true;
            if (cur.eof()) {
                err = Error{ErrorCode::UnexpectedEof, open_off, "unterminated Hjson object"};
                return false;
            }
        }
        if (!saw_nl) {
            return cur.fail(err, ErrorCode::InvalidSyntax, "expected ',' or newline between Hjson members");
        }
        dsl::StringToken ktok;
        const char kc = cur.peek_unchecked();
        if (kc == '"' || kc == '\'') {
            if (!scan_quoted_str(cur, kc, ktok, kscratch, err)) return false;
        } else {
            if (!scan_quoteless_key(cur, ktok, err)) return false;
        }
        bool dummy_nl = false;
        if (!skip_ws_comments(cur, dummy_nl, err)) return false;
        if (!cur.consume_if(':')) {
            return cur.fail(err, cur.eof() ? ErrorCode::UnexpectedEof : ErrorCode::InvalidSyntax,
                            "expected ':' after Hjson key");
        }
        if (!obj.on_key(
                ktok,
                [&](auto& fsink, Error& fe) { return parse_value(cur, fsink, fe); },
                [&](Error& se) {
                    dialect::ValidateSink skip{};
                    return parse_value(cur, skip, se);
                },
                err)) {
            return false;
        }
        saw_nl = false;
        if (!skip_ws_comments(cur, saw_nl, err)) return false;
        if (cur.consume_if(',')) {
            saw_nl = true;
            continue;
        }
    }
}

template <typename Sink>
[[nodiscard]] bool parse_value(dsl::TextCursor& cur, Sink& sink, Error& err) {
    bool dummy_nl = false;
    if (!skip_ws_comments(cur, dummy_nl, err)) return false;
    if (cur.eof()) return cur.fail(err, ErrorCode::UnexpectedEof, "unexpected EOF expecting Hjson value");

    const char c = cur.peek_unchecked();
    if (c == '\'' && cur.remaining() >= 3u && cur.ptr()[1] == '\'' && cur.ptr()[2] == '\'') {
        std::string scratch;
        dsl::StringToken tok;
        if (!scan_multiline_str(cur, tok, scratch, err)) return false;
        return sink.on_string(tok, err);
    }
    if (c == '"' || c == '\'') {
        std::string scratch;
        dsl::StringToken tok;
        if (!scan_quoted_str(cur, c, tok, scratch, err)) return false;
        return sink.on_string(tok, err);
    }
    if (c == '{') {
        if (!cur.enter_depth(err)) return false;
        const size_t open_off = cur.offset();
        cur.advance();
        const bool ok = sink.enter_object(
            0u, open_off, [&](auto& obj, Error& oe) { return parse_object_members(cur, obj, false, open_off, oe); }, err);
        cur.leave_depth();
        return ok;
    }
    if (c == '[') {
        if (!cur.enter_depth(err)) return false;
        const size_t open_off = cur.offset();
        cur.advance();
        const bool ok = sink.enter_array(0u, open_off, [&](auto& arr, Error& ae) -> bool {
            bool saw_nl = true;
            for (;;) {
                if (!skip_ws_comments(cur, saw_nl, ae)) return false;
                if (cur.consume_if(']')) return true;
                if (cur.eof()) {
                    ae = Error{ErrorCode::UnexpectedEof, open_off, "unterminated Hjson array"};
                    return false;
                }
                if (!saw_nl) {
                    return cur.fail(ae, ErrorCode::InvalidSyntax, "expected ',' or newline between Hjson array items");
                }
                if (!arr.next_element([&](auto& esink, Error& ee) { return parse_value(cur, esink, ee); }, ae)) {
                    return false;
                }
                saw_nl = false;
                if (!skip_ws_comments(cur, saw_nl, ae)) return false;
                if (cur.consume_if(',')) {
                    saw_nl = true;
                    continue;
                }
            }
        }, err);
        cur.leave_depth();
        return ok;
    }
    if (c == ',' || c == ':' || c == ']' || c == '}') {
        return cur.fail(err, ErrorCode::InvalidSyntax, "unexpected punctuation in Hjson value");
    }

    const size_t start_off = cur.offset();
    const char* const p = cur.ptr();
    const char* const end = cur.end_ptr();
    if (cur.remaining() >= 4u && std::memcmp(p, "null", 4u) == 0 && followed_by_scalar_end(p + 4u, end)) {
        cur.advance(4u);
        return sink.on_null(start_off, err);
    }
    if (cur.remaining() >= 4u && std::memcmp(p, "true", 4u) == 0 && followed_by_scalar_end(p + 4u, end)) {
        cur.advance(4u);
        return sink.on_bool(true, start_off, err);
    }
    if (cur.remaining() >= 5u && std::memcmp(p, "false", 5u) == 0 && followed_by_scalar_end(p + 5u, end)) {
        cur.advance(5u);
        return sink.on_bool(false, start_off, err);
    }
    const char* num_end = nullptr;
    NodeKind nkind = NodeKind::Int;
    if (match_strict_json_num_span(p, end, num_end, nkind)) {
        const size_t nlen = static_cast<size_t>(num_end - p);
        cur.set_ptr(num_end);
        return sink.on_number(dsl::NumberToken{std::string_view(p, nlen), start_off, nkind}, err);
    }

    // Quoteless string: runs to end of line (`\n` or `\r` or EOF), trimming trailing spaces/tabs
    while (!cur.eof() && cur.peek_unchecked() != '\n' && cur.peek_unchecked() != '\r') cur.advance();
    size_t slen = static_cast<size_t>(cur.ptr() - p);
    while (slen > 0u && (p[slen - 1u] == ' ' || p[slen - 1u] == '\t')) --slen;
    return sink.on_string(dsl::StringToken{std::string_view(p, slen), dsl::StringOrigin::InputBorrowed, start_off}, err);
}

[[nodiscard]] inline bool looks_like_braceless_root(dsl::TextCursor probe) noexcept {
    if (probe.eof()) return false;
    const char c = probe.peek_unchecked();
    if (c == '{' || c == '[') return false;
    if (c == '\'' && probe.remaining() >= 3u && probe.ptr()[1] == '\'' && probe.ptr()[2] == '\'') return false;
    Error dummy{};
    std::string scratch;
    dsl::StringToken ktok;
    if (c == '"' || c == '\'') {
        if (!scan_quoted_str(probe, c, ktok, scratch, dummy)) return false;
    } else {
        if (!scan_quoteless_key(probe, ktok, dummy)) return false;
    }
    bool saw_nl = false;
    if (!skip_ws_comments(probe, saw_nl, dummy)) return false;
    return probe.consume_if(':');
}

} // namespace detail

struct HjsonDialect {
    static constexpr Format kFormat = Format::Hjson;
    static constexpr bool kStripUtf8Bom = true;

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (validate_utf8 && !utf8::validate(input)) {
            err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8 in Hjson"};
            return false;
        }
        dsl::TextCursor cur(input, 512u, validate_utf8, bom);
        bool saw_nl = false;
        if (!detail::skip_ws_comments(cur, saw_nl, err)) return false;
        if (detail::looks_like_braceless_root(cur)) {
            const size_t open_off = cur.offset();
            if (!sink.enter_object(
                    0u, open_off, [&](auto& obj, Error& oe) { return detail::parse_object_members(cur, obj, true, open_off, oe); }, err)) {
                return false;
            }
        } else {
            if (!detail::parse_value(cur, sink, err)) return false;
            if (!detail::skip_ws_comments(cur, saw_nl, err)) return false;
            if (!cur.eof()) return cur.fail(err, ErrorCode::TrailingContent, "trailing content after Hjson value");
        }
        return true;
    }
};

struct HjsonEmitter {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = false;

    [[nodiscard]] static constexpr bool is_simple_key(std::string_view k) noexcept {
        if (k.empty() || k[0] == ' ' || k[0] == '\t' || k.back() == ' ' || k.back() == '\t') return false;
        for (char c : k) {
            if (static_cast<uint8_t>(c) <= 0x20u || c == ',' || c == ':' || c == '[' || c == ']' ||
                c == '{' || c == '}' || c == '#' || c == '/' || c == '"' || c == '\'') {
                return false;
            }
        }
        return true;
    }

    static void emit_null(flexser::detail::ByteSink& s) { s.put_raw("null", 4u); }
    static void emit_bool(flexser::detail::ByteSink& s, bool v) { s.put_bool(v); }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { s.put_i64(v); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { s.put_u64(v); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) { s.put_f64<num::FloatStyle::Shortest>(v); }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) {
        s.put_char('"');
        esc::put_json_escaped(s, sv);
        s.put_char('"');
    }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) {
        emit_string(s, std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
    }
    static void begin_array(flexser::detail::ByteSink& s, size_t) { s.put_char('['); }
    static void before_element(flexser::detail::ByteSink& s, size_t idx) { if (idx > 0u) s.put_char('\n'); }
    static void end_array(flexser::detail::ByteSink& s) { s.put_char(']'); }
    static void begin_object(flexser::detail::ByteSink& s, size_t) { s.put_raw("{\n", 2u); }
    static void emit_key(flexser::detail::ByteSink& s, std::string_view k, size_t idx) {
        if (idx > 0u) s.put_char('\n');
        if (is_simple_key(k)) s.put_sv(k);
        else emit_string(s, k);
        s.put_raw(": ", 2u);
    }
    static void end_object(flexser::detail::ByteSink& s) { s.put_raw("\n}", 2u); }
};

[[nodiscard]] inline Result<void> validate(std::string_view input, bool validate_utf8 = true) {
    return dialect::validate<HjsonDialect>(input, validate_utf8);
}
[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
    return dialect::parse_dom_into<HjsonDialect>(doc, input, validate_utf8);
}
[[nodiscard]] inline Result<Document> parse(std::string_view input, bool validate_utf8 = true) {
    Document doc;
    auto r = parse_into(doc, input, validate_utf8);
    if (!r) return r.error();
    return doc;
}
template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {
    return dialect::read_direct<HjsonDialect, T>(input, forbid_views, true);
}
template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false) {
    return dialect::read_direct_into<HjsonDialect, T>(input, out, forbid_views, true);
}
template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    dialect::emit_reflected<HjsonEmitter>(sink, val);
    return sink.to_string();
}
[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    dialect::emit_dom_node<HjsonEmitter>(sink, doc.root());
    return sink.to_string();
}

} // namespace flexser::hjson
