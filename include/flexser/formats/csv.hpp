// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/csv.hpp — RFC 4180 CSV Dialect, Emitter & Compiled SIMD Fast Path
// ============================================================================

#include "../core/dialect.hpp"
#include "../core/document.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace flexser::csv {

struct ParseOptions {
    char delimiter = ',';
    bool has_header = true;
    bool validate_utf8 = true;
};

namespace detail {
// Compiled 64-byte Highway SIMD CSV cell scanner (`src/formats/csv_simd.cpp`)
[[nodiscard]] size_t find_csv_special_simd(const char* buf, size_t len, char delimiter) noexcept;
} // namespace detail

struct CsvDialect {
    static constexpr Format kFormat = Format::Csv;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static bool scan_cell(
        const char*& p, const char* const end, const char* const base, size_t bom,
        char delim, std::string& scratch, dsl::StringToken& out_tok, bool& row_ended, Error& err) {
        const size_t cell_off = bom + static_cast<size_t>(p - base);
        if (p < end && *p == '"') {
            ++p;
            const char* const s0 = p;
            const size_t qhit = simd::find_byte_fast(p, static_cast<size_t>(end - p), '"');
            if (p + qhit >= end) {
                err = Error{ErrorCode::UnclosedQuote, cell_off, "unclosed quoted field in CSV"};
                return false;
            }
            p += qhit;
            if (p + 1 >= end || p[1] != '"') {
                const size_t clen = static_cast<size_t>(p - s0);
                ++p;
                if (p < end && *p == delim) { ++p; row_ended = false; }
                else if (p < end && *p == '\r') { ++p; if (p < end && *p == '\n') ++p; row_ended = true; }
                else if (p < end && *p == '\n') { ++p; row_ended = true; }
                else if (p >= end) { row_ended = true; }
                else {
                    err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base),
                                "unexpected character after closing quote in CSV"};
                    return false;
                }
                out_tok = dsl::StringToken{std::string_view(s0, clen), dsl::StringOrigin::InputBorrowed, cell_off + 1u};
                return true;
            }
            scratch.assign(s0, static_cast<size_t>(p - s0));
            for (;;) {
                if (p >= end) {
                    err = Error{ErrorCode::UnclosedQuote, cell_off, "unclosed escaped quote in CSV"};
                    return false;
                }
                if (*p == '"') {
                    if (p + 1 < end && p[1] == '"') { scratch.push_back('"'); p += 2; continue; }
                    ++p;
                    break;
                }
                scratch.push_back(*p++);
            }
            if (p < end && *p == delim) { ++p; row_ended = false; }
            else if (p < end && *p == '\r') { ++p; if (p < end && *p == '\n') ++p; row_ended = true; }
            else if (p < end && *p == '\n') { ++p; row_ended = true; }
            else if (p >= end) { row_ended = true; }
            else {
                err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base),
                            "unexpected character after escaped CSV quote"};
                return false;
            }
            out_tok = dsl::StringToken{scratch, dsl::StringOrigin::ScratchUnescaped, cell_off + 1u};
            return true;
        }

        const char* const s0 = p;
        const size_t hit = detail::find_csv_special_simd(p, static_cast<size_t>(end - p), delim);
        p += hit;
        if (p < end && *p == '"') {
            err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base),
                        "unescaped quote inside unquoted CSV field"};
            return false;
        }
        const size_t clen = static_cast<size_t>(p - s0);
        if (p < end && *p == delim) { ++p; row_ended = false; }
        else if (p < end && *p == '\r') { ++p; if (p < end && *p == '\n') ++p; row_ended = true; }
        else if (p < end && *p == '\n') { ++p; row_ended = true; }
        else { row_ended = true; }
        out_tok = dsl::StringToken{std::string_view(s0, clen), dsl::StringOrigin::InputBorrowed, cell_off};
        return true;
    }

    template <typename Sink>
    [[nodiscard]] static FLEXSER_AINLINE bool dispatch_cell_value(Sink& fsink, const dsl::StringToken& tok, Error& err) {
        using FT = typename std::remove_cvref_t<Sink>::target_type;
        if constexpr (reflect::is_optional_v<FT>) {
            if (tok.bytes.empty()) return fsink.on_null(tok.offset, err);
        }
        if constexpr (std::same_as<FT, bool>) {
            if (const auto b = num::parse_bool(tok.bytes)) return fsink.on_bool(*b, tok.offset, err);
            err = Error{ErrorCode::TypeMismatch, tok.offset, "invalid boolean in CSV cell"};
            return false;
        } else if constexpr (std::is_arithmetic_v<FT> && !std::is_void_v<FT>) {
            return fsink.on_number(dsl::NumberToken{tok.bytes, tok.offset, NodeKind::Float}, err);
        } else {
            return fsink.on_string(tok, err);
        }
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, ParseOptions opts = {}) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (opts.validate_utf8 && !utf8::validate(input)) {
            err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8 in CSV"};
            return false;
        }
        const char* p = input.data();
        const char* const base = p;
        const char* const end = p + input.size();
        std::string scratch;

        if (opts.has_header) {
            std::vector<std::string> owned_headers;
            std::vector<dsl::StringToken> headers;
            if (p < end) {
                bool row_done = false;
                while (!row_done) {
                    dsl::StringToken htok;
                    if (!scan_cell(p, end, base, bom, opts.delimiter, scratch, htok, row_done, err)) return false;
                    if (htok.origin == dsl::StringOrigin::ScratchUnescaped) {
                        owned_headers.emplace_back(htok.bytes);
                        headers.push_back(dsl::StringToken{owned_headers.back(), dsl::StringOrigin::ScratchUnescaped, htok.offset});
                    } else {
                        headers.push_back(htok);
                    }
                    if (!row_done && p == end) {
                        headers.push_back(dsl::StringToken{"", dsl::StringOrigin::InputBorrowed, bom + input.size()});
                        break;
                    }
                }
            }
            return sink.enter_array(0u, bom, [&](auto& arr, Error& ae) -> bool {
                while (p < end) {
                    const size_t row_off = bom + static_cast<size_t>(p - base);
                    if (!arr.next_element([&](auto& esink, Error& ee) -> bool {
                            return esink.enter_object(headers.size(), row_off, [&](auto& obj, Error& oe) -> bool {
                                size_t col = 0;
                                bool row_done = false;
                                while (!row_done) {
                                    dsl::StringToken ctok;
                                    if (!scan_cell(p, end, base, bom, opts.delimiter, scratch, ctok, row_done, oe))
                                        return false;
                                    if (col < headers.size()) {
                                        if (!obj.on_key(
                                                headers[col],
                                                [&](auto& vsink, Error& ve) { return dispatch_cell_value(vsink, ctok, ve); },
                                                [](Error&) noexcept { return true; },
                                                oe)) {
                                            return false;
                                        }
                                    }
                                    ++col;
                                    if (!row_done && p == end) {
                                        if (col < headers.size()) {
                                            const dsl::StringToken empty_tok{"", dsl::StringOrigin::InputBorrowed, bom + input.size()};
                                            if (!obj.on_key(
                                                    headers[col],
                                                    [&](auto& vsink, Error& ve) { return dispatch_cell_value(vsink, empty_tok, ve); },
                                                    [](Error&) noexcept { return true; },
                                                    oe)) {
                                                return false;
                                            }
                                        }
                                        break;
                                    }
                                }
                                return true;
                            }, ee);
                        }, ae)) {
                        return false;
                    }
                }
                return true;
            }, err);
        }

        return sink.enter_array(0u, bom, [&](auto& arr, Error& ae) -> bool {
            while (p < end) {
                const size_t row_off = bom + static_cast<size_t>(p - base);
                if (!arr.next_element([&](auto& esink, Error& ee) -> bool {
                        return esink.enter_array(0u, row_off, [&](auto& rarr, Error& re) -> bool {
                            bool row_done = false;
                            while (!row_done) {
                                dsl::StringToken ctok;
                                if (!scan_cell(p, end, base, bom, opts.delimiter, scratch, ctok, row_done, re))
                                    return false;
                                if (!rarr.next_element([&](auto& csink, Error& ce) {
                                        return dispatch_cell_value(csink, ctok, ce);
                                    }, re)) {
                                    return false;
                                }
                                if (!row_done && p == end) {
                                    const dsl::StringToken empty_tok{"", dsl::StringOrigin::InputBorrowed, bom + input.size()};
                                    if (!rarr.next_element([&](auto& csink, Error& ce) {
                                            return dispatch_cell_value(csink, empty_tok, ce);
                                        }, re)) {
                                        return false;
                                    }
                                    break;
                                }
                            }
                            return true;
                        }, ee);
                    }, ae)) {
                    return false;
                }
            }
            return true;
        }, err);
    }
};

struct CsvEmitter {
    static void put_csv_cell(flexser::detail::ByteSink& s, std::string_view sv, char delim = ',') {
        bool need_quote = false;
        for (char c : sv) {
            if (c == delim || c == '"' || c == '\n' || c == '\r') { need_quote = true; break; }
        }
        if (!need_quote) { s.put_sv(sv); return; }
        s.put_char('"');
        for (char c : sv) {
            if (c == '"') s.put_raw("\"\"", 2u);
            else s.put_char(c);
        }
        s.put_char('"');
    }

    template <reflect::ReflectableAggregate RowT>
    static void write_rows(flexser::detail::ByteSink& s, std::span<const RowT> rows, char delim = ',') {
        constexpr size_t N = reflect::field_count_v<RowT>;
        constexpr auto& names = reflect::field_names_v<RowT>;
        for (size_t i = 0; i < N; ++i) {
            if (i > 0u) s.put_char(delim);
            put_csv_cell(s, names[i], delim);
        }
        s.put_char('\n');
        for (const auto& r : rows) {
            size_t col = 0;
            reflect::for_each_field(r, [&](std::string_view, const auto& f, auto) {
                if (col++ > 0u) s.put_char(delim);
                const auto& uf = serde::detail::unwrap_all(f);
                using Clean = std::remove_cvref_t<decltype(uf)>;
                if constexpr (reflect::is_optional_v<Clean>) {
                    if (!uf.has_value()) return;
                    const auto& iv = *uf;
                    using IC = std::remove_cvref_t<decltype(iv)>;
                    if constexpr (std::same_as<IC, bool>) s.put_bool(iv);
                    else if constexpr (std::is_integral_v<IC> && std::is_signed_v<IC>) s.put_i64(iv);
                    else if constexpr (std::is_integral_v<IC> && std::is_unsigned_v<IC>) s.put_u64(iv);
                    else if constexpr (std::is_floating_point_v<IC>) s.put_f64<num::FloatStyle::Shortest>(iv);
                    else if constexpr (std::is_convertible_v<IC, std::string_view>) put_csv_cell(s, std::string_view(iv), delim);
                } else if constexpr (std::same_as<Clean, bool>) s.put_bool(uf);
                else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) s.put_i64(uf);
                else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) s.put_u64(uf);
                else if constexpr (std::is_floating_point_v<Clean>) s.put_f64<num::FloatStyle::Shortest>(uf);
                else if constexpr (std::is_convertible_v<Clean, std::string_view>) put_csv_cell(s, std::string_view(uf), delim);
            });
            s.put_char('\n');
        }
    }

    static void write_dom(flexser::detail::ByteSink& s, Node root, char delim = ',') {
        Node first_row = root.first_child();
        if (!first_row) return;
        if (first_row.is_object()) {
            size_t col = 0;
            for (Node f = first_row.first_child(); f; f = f.next_sibling()) {
                if (col++ > 0u) s.put_char(delim);
                put_csv_cell(s, f.name(), delim);
            }
            s.put_char('\n');
        }
        for (Node row = first_row; row; row = row.next_sibling()) {
            size_t c = 0;
            for (Node f = row.first_child(); f; f = f.next_sibling()) {
                if (c++ > 0u) s.put_char(delim);
                put_csv_cell(s, f.text(), delim);
            }
            s.put_char('\n');
        }
    }
};

[[nodiscard]] inline Result<void> validate(std::string_view input, ParseOptions opts = {}) {
    return dialect::validate<CsvDialect>(input, opts);
}
[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, ParseOptions opts = {}) {
    return dialect::parse_dom_into<CsvDialect>(doc, input, opts);
}
[[nodiscard]] inline Result<Document> parse(std::string_view input, ParseOptions opts = {}) {
    Document doc;
    auto r = parse_into(doc, input, opts);
    if (!r) return r.error();
    return doc;
}
template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, ParseOptions opts = {}, bool forbid_views = false) {
    return dialect::read_direct<CsvDialect, T>(input, forbid_views, opts);
}
template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, ParseOptions opts = {}, bool forbid_views = false) {
    return dialect::read_direct_into<CsvDialect, T>(input, out, forbid_views, opts);
}
template <reflect::ReflectableAggregate RowT>
[[nodiscard]] std::string to_string(const std::vector<RowT>& rows, char delimiter = ',') {
    flexser::detail::ByteSink sink(rows.size() * 64u + 64u);
    CsvEmitter::write_rows<RowT>(sink, std::span<const RowT>(rows), delimiter);
    return sink.to_string();
}
[[nodiscard]] inline std::string write_string(const Document& doc, char delimiter = ',') {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    CsvEmitter::write_dom(sink, doc.root(), delimiter);
    return sink.to_string();
}

} // namespace flexser::csv
