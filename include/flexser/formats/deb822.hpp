// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/deb822.hpp — Debian RFC 822 Control Stanza Dialect & Emitter
// ============================================================================

#include "../core/dialect.hpp"
#include "../core/document.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace flexser::deb822 {

struct Deb822Dialect {
    static constexpr Format kFormat = Format::Deb822;
    static constexpr bool kStripUtf8Bom = true;

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (validate_utf8 && !utf8::validate(input)) {
            err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8 in deb822"};
            return false;
        }

        struct Field {
            std::string_view key;
            std::string_view borrowed_val;
            std::string owned_val;
            bool is_owned = false;
            size_t offset = 0;
        };
        struct Stanza {
            size_t offset = 0;
            std::vector<Field> fields;
        };
        std::vector<Stanza> stanzas;

        size_t pos = 0;
        const size_t n = input.size();
        Stanza cur_stanza{};
        bool in_stanza = false;

        while (pos < n) {
            const size_t line_off = bom + pos;
            const size_t nl = simd::find_byte_fast(input.data() + pos, n - pos, '\n');
            std::string_view ln = input.substr(pos, nl);
            if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1u);
            pos = (pos + nl < n) ? (pos + nl + 1u) : n;

            if (!ln.empty() && ln[0] == '#') continue;

            bool all_ws = true;
            for (char c : ln) {
                if (c != ' ' && c != '\t') { all_ws = false; break; }
            }
            if (ln.empty() || all_ws) {
                if (in_stanza) {
                    stanzas.push_back(std::move(cur_stanza));
                    cur_stanza = Stanza{};
                    in_stanza = false;
                }
                continue;
            }

            if (ln[0] == ' ' || ln[0] == '\t') {
                if (!in_stanza || cur_stanza.fields.empty()) {
                    err = Error{ErrorCode::InvalidSyntax, line_off, "orphaned continuation line in deb822"};
                    return false;
                }
                Field& prev = cur_stanza.fields.back();
                if (!prev.is_owned) {
                    prev.owned_val.assign(prev.borrowed_val);
                    prev.is_owned = true;
                }
                prev.owned_val.push_back('\n');
                prev.owned_val.append(ln);
                continue;
            }

            const size_t colon = ln.find(':');
            if (colon == std::string_view::npos || colon == 0u) {
                err = Error{ErrorCode::InvalidSyntax, line_off, "missing ':' in deb822 field"};
                return false;
            }
            const std::string_view fname = ln.substr(0, colon);
            for (char fc : fname) {
                const auto u = static_cast<uint8_t>(fc);
                if (u < 33u || u > 126u || fc == ':') {
                    err = Error{ErrorCode::InvalidSyntax, line_off, "invalid character in deb822 field name"};
                    return false;
                }
            }
            std::string_view fval = ln.substr(colon + 1u);
            while (!fval.empty() && (fval.front() == ' ' || fval.front() == '\t')) fval.remove_prefix(1u);
            while (!fval.empty() && (fval.back() == ' ' || fval.back() == '\t')) fval.remove_suffix(1u);

            if (!in_stanza) {
                in_stanza = true;
                cur_stanza.offset = line_off;
            }
            cur_stanza.fields.push_back(Field{fname, fval, {}, false, line_off});
        }
        if (in_stanza) stanzas.push_back(std::move(cur_stanza));

        return sink.enter_array(stanzas.size(), bom, [&](auto& arr, Error& ae) -> bool {
            for (const auto& st : stanzas) {
                if (!arr.next_element([&](auto& esink, Error& ee) -> bool {
                        return esink.enter_object(st.fields.size(), st.offset, [&](auto& obj, Error& oe) -> bool {
                            for (const auto& f : st.fields) {
                                const dsl::StringToken ktok{f.key, dsl::StringOrigin::InputBorrowed, f.offset};
                                const dsl::StringToken vtok = f.is_owned
                                    ? dsl::StringToken{f.owned_val, dsl::StringOrigin::ScratchUnescaped, f.offset}
                                    : dsl::StringToken{f.borrowed_val, dsl::StringOrigin::InputBorrowed, f.offset};
                                if (!obj.on_key(
                                        ktok,
                                        [&](auto& vsink, Error& ve) { return vsink.on_string(vtok, ve); },
                                        [](Error&) noexcept { return true; },
                                        oe)) {
                                    return false;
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

struct Deb822Emitter {
    static void write_stanza(flexser::detail::ByteSink& s, Node stanza) {
        for (Node f = stanza.first_child(); f; f = f.next_sibling()) {
            s.put_sv(f.name());
            s.put_char(':');
            const std::string_view v = f.text();
            if (!v.empty() && v[0] != '\n') s.put_char(' ');
            size_t p = 0;
            while (p < v.size()) {
                const size_t nl = v.find('\n', p);
                if (nl == std::string_view::npos) {
                    s.put_sv(v.substr(p));
                    break;
                }
                s.put_sv(v.substr(p, nl - p));
                s.put_char('\n');
                p = nl + 1u;
                if (p < v.size() && v[p] != ' ' && v[p] != '\t') s.put_char(' ');
            }
            s.put_char('\n');
        }
    }

    static void write_dom(flexser::detail::ByteSink& s, Node root) {
        if (root.is_object()) { write_stanza(s, root); return; }
        bool first = true;
        for (Node st = root.first_child(); st; st = st.next_sibling()) {
            if (!first) s.put_char('\n');
            first = false;
            write_stanza(s, st);
        }
    }
};

[[nodiscard]] inline Result<void> validate(std::string_view input, bool validate_utf8 = true) {
    return dialect::validate<Deb822Dialect>(input, validate_utf8);
}
[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
    return dialect::parse_dom_into<Deb822Dialect>(doc, input, validate_utf8);
}
[[nodiscard]] inline Result<Document> parse(std::string_view input, bool validate_utf8 = true) {
    Document doc;
    auto r = parse_into(doc, input, validate_utf8);
    if (!r) return r.error();
    return doc;
}
template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {
    return dialect::read_direct<Deb822Dialect, T>(input, forbid_views, true);
}
template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false) {
    return dialect::read_direct_into<Deb822Dialect, T>(input, out, forbid_views, true);
}
[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    Deb822Emitter::write_dom(sink, doc.root());
    return sink.to_string();
}

} // namespace flexser::deb822
