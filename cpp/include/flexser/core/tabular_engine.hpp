// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "dialect.hpp"
#include "facade.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace flexser::core {

struct TabularParseOptions {
    char delimiter = ',';
    bool has_header = true;
    bool validate_utf8 = true;
};

template <typename Spec>
struct TabularDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static bool finish_cell_tail(
        const char*& p, const char* end, const char* base, size_t bom, char delim, bool& row_ended, Error& err) noexcept {
        if (p >= end) { row_ended = true; return true; }
        if (*p == delim) { ++p; row_ended = false; return true; }
        if (*p == '\r') { if (++p < end && *p == '\n') ++p; row_ended = true; return true; }
        if (*p == '\n') { ++p; row_ended = true; return true; }
        err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base), "unexpected char after cell"};
        return false;
    }

    [[nodiscard]] static bool scan_cell(
        const char*& p, const char* end, const char* base, size_t bom,
        char delim, std::string& scratch, dsl::StringToken& out_tok, bool& row_ended, Error& err) {
        constexpr char Q = Spec::kQuoteChar;
        const size_t cell_off = bom + static_cast<size_t>(p - base);
        if (p < end && *p == Q) {
            const char* const s0 = ++p;
            const size_t qhit = simd::find_byte_inline(p, static_cast<size_t>(end - p), Q);
            if (p + qhit >= end) { err = Error{ErrorCode::UnclosedQuote, cell_off, "unclosed quoted cell"}; return false; }
            p += qhit;
            if (p + 1 >= end || p[1] != Q) {
                const size_t clen = static_cast<size_t>(p++ - s0);
                out_tok = {std::string_view(s0, clen), dsl::StringOrigin::InputBorrowed, cell_off + 1u};
                return finish_cell_tail(p, end, base, bom, delim, row_ended, err);
            }
            scratch.assign(s0, static_cast<size_t>(p - s0));
            for (;;) {
                if (p >= end) { err = Error{ErrorCode::UnclosedQuote, cell_off, "unclosed escaped quote"}; return false; }
                if (*p == Q) {
                    if (p + 1 < end && p[1] == Q) { scratch.push_back(Q); p += 2; continue; }
                    ++p; break;
                }
                scratch.push_back(*p++);
            }
            out_tok = {scratch, dsl::StringOrigin::ScratchUnescaped, cell_off + 1u};
            return finish_cell_tail(p, end, base, bom, delim, row_ended, err);
        }
        const char* const s0 = p;
        p += simd::find_byte4(p, static_cast<size_t>(end - p), delim, '\n', '\r', Q);
        if (p < end && *p == Q) {
            err = Error{ErrorCode::InvalidSyntax, bom + static_cast<size_t>(p - base), "unescaped quote inside bare cell"};
            return false;
        }
        out_tok = {std::string_view(s0, static_cast<size_t>(p - s0)), dsl::StringOrigin::InputBorrowed, cell_off};
        return finish_cell_tail(p, end, base, bom, delim, row_ended, err);
    }

    template <typename Sink>
    [[nodiscard]] static FLEXSER_AINLINE bool dispatch_cell(Sink& fsink, const dsl::StringToken& tok, Error& err) {
        using FT = typename std::remove_cvref_t<Sink>::target_type;
        if constexpr (reflect::is_optional_v<FT>) { if (tok.bytes.empty()) return fsink.on_null(tok.offset, err); }
        if constexpr (std::same_as<FT, bool>) {
            if (const auto b = num::parse_bool(tok.bytes)) return fsink.on_bool(*b, tok.offset, err);
            err = Error{ErrorCode::TypeMismatch, tok.offset, "invalid boolean cell"};
            return false;
        } else if constexpr (std::is_arithmetic_v<FT> && !std::is_void_v<FT>) {
            return fsink.on_number(dsl::NumberToken{tok.bytes, tok.offset, std::is_integral_v<FT> ? NodeKind::Int : NodeKind::Float}, err);
        } else return fsink.on_string(tok, err);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, TabularParseOptions opts = {Spec::kDefaultDelim, true, true}) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (opts.validate_utf8 && !utf8::validate(input)) {
            err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8"};
            return false;
        }
        const char* p = input.data();
        const char* const base = p;
        const char* const end = p + input.size();
        std::string scratch;

        if (!opts.has_header) {
            return sink.enter_array(0u, bom, [&](auto& arr, Error& ae) -> bool {
                while (p < end) {
                    const size_t row_off = bom + static_cast<size_t>(p - base);
                    if (!arr.next_element([&](auto& esink, Error& ee) {
                        return esink.enter_array(0u, row_off, [&](auto& rarr, Error& re) {
                            bool row_done = false;
                            while (!row_done) {
                                dsl::StringToken ctok;
                                if (!scan_cell(p, end, base, bom, opts.delimiter, scratch, ctok, row_done, re) ||
                                    !rarr.next_element([&](auto& cs, Error& ce) { return dispatch_cell(cs, ctok, ce); }, re)) return false;
                                if (!row_done && p == end) {
                                    const dsl::StringToken emp{"", dsl::StringOrigin::InputBorrowed, bom + input.size()};
                                    return rarr.next_element([&](auto& cs, Error& ce) { return dispatch_cell(cs, emp, ce); }, re);
                                }
                            }
                            return true;
                        }, ee);
                    }, ae)) return false;
                }
                return true;
            }, err);
        }

        std::deque<std::string> owned_headers;
        std::vector<dsl::StringToken> headers;
        if (p < end) {
            bool row_done = false;
            while (!row_done) {
                dsl::StringToken htok;
                if (!scan_cell(p, end, base, bom, opts.delimiter, scratch, htok, row_done, err)) return false;
                if (htok.origin == dsl::StringOrigin::ScratchUnescaped) {
                    owned_headers.emplace_back(htok.bytes);
                    headers.push_back({owned_headers.back(), dsl::StringOrigin::ScratchUnescaped, htok.offset});
                } else headers.push_back(htok);
                if (!row_done && p == end) {
                    headers.push_back({"", dsl::StringOrigin::InputBorrowed, bom + input.size()});
                    break;
                }
            }
        }
        return sink.enter_array(0u, bom, [&](auto& arr, Error& ae) -> bool {
            while (p < end) {
                const size_t row_off = bom + static_cast<size_t>(p - base);
                if (!arr.next_element([&](auto& esink, Error& ee) {
                    return esink.enter_object(headers.size(), row_off, [&](auto& obj, Error& oe) {
                        size_t col = 0; bool row_done = false;
                        while (!row_done) {
                            dsl::StringToken ctok;
                            if (!scan_cell(p, end, base, bom, opts.delimiter, scratch, ctok, row_done, oe)) return false;
                            if (col < headers.size() && !obj.on_key(headers[col],
                                    [&](auto& vs, Error& ve) { return dispatch_cell(vs, ctok, ve); },
                                    [](Error&) noexcept { return true; }, oe)) return false;
                            ++col;
                            if (!row_done && p == end) {
                                if (col < headers.size()) {
                                    const dsl::StringToken emp{"", dsl::StringOrigin::InputBorrowed, bom + input.size()};
                                    if (!obj.on_key(headers[col], [&](auto& vs, Error& ve) { return dispatch_cell(vs, emp, ve); },
                                                    [](Error&) noexcept { return true; }, oe)) return false;
                                }
                                break;
                            }
                        }
                        return true;
                    }, ee);
                }, ae)) return false;
            }
            return true;
        }, err);
    }
};

template <typename Spec>
struct TabularEmitter {
    static constexpr char Q = Spec::kQuoteChar;

    static void put_cell(flexser::detail::ByteSink& s, std::string_view sv, char delim = Spec::kDefaultDelim) {
        const char sep4[4] = {delim, Q, '\n', '\r'};
        if (sv.find_first_of(std::string_view(sep4, 4u)) == std::string_view::npos) {
            s.put_sv(sv); return;
        }
        s.put_char(Q);
        for (char c : sv) { if (c == Q) s.put_2chars(Q, Q); else s.put_char(c); }
        s.put_char(Q);
    }

    template <reflect::ReflectableAggregate RowT>
    static void write_rows(flexser::detail::ByteSink& s, std::span<const RowT> rows, char delim = Spec::kDefaultDelim) {
        constexpr size_t N = reflect::field_count_v<RowT>;
        constexpr auto& names = reflect::field_names_v<RowT>;
        for (size_t i = 0; i < N; ++i) { if (i > 0u) s.put_char(delim); put_cell(s, names[i], delim); }
        s.put_char('\n');
        for (const auto& r : rows) {
            size_t col = 0;
            reflect::for_each_field(r, [&](std::string_view, const auto& f, auto) {
                if (col++ > 0u) s.put_char(delim);
                const auto& uf = serde::detail::unwrap_all(f);
                using Clean = std::remove_cvref_t<decltype(uf)>;
                auto emit_v = [&](const auto& lv) { s.put_scalar_or_str(lv, [&](std::string_view sv) { put_cell(s, sv, delim); }); };
                if constexpr (reflect::is_optional_v<Clean>) { if (uf.has_value()) emit_v(*uf); }
                else emit_v(uf);
            });
            s.put_char('\n');
        }
    }

    static void write_dom(flexser::detail::ByteSink& s, Node root, char delim = Spec::kDefaultDelim) {
        Node first_row = root.first_child();
        if (!first_row) return;
        if (first_row.is_object()) {
            size_t col = 0;
            for (Node f = first_row.first_child(); f; f = f.next_sibling()) { if (col++ > 0u) s.put_char(delim); put_cell(s, f.name(), delim); }
            s.put_char('\n');
        }
        for (Node row = first_row; row; row = row.next_sibling()) {
            size_t c = 0;
            for (Node f = row.first_child(); f; f = f.next_sibling()) { if (c++ > 0u) s.put_char(delim); put_cell(s, f.text(), delim); }
            s.put_char('\n');
        }
    }
};

} // namespace flexser::core
