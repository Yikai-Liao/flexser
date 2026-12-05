// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/gitconfig.hpp — Git Config Dialect & Emitter
// ============================================================================

#include "../core/dialect.hpp"
#include "../core/document.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace flexser::gitconfig {

namespace detail {

[[nodiscard]] inline std::string ascii_lower(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    }
    return out;
}

} // namespace detail

struct GitConfigDialect {
    static constexpr Format kFormat = Format::GitConfig;
    static constexpr bool kStripUtf8Bom = true;

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (validate_utf8 && !utf8::validate(input)) {
            err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8 in gitconfig"};
            return false;
        }

        struct KvEntry {
            std::string key;
            std::string val;
            bool is_bare_bool = false;
            size_t offset = 0;
        };
        struct SectionBlock {
            std::string header_key;
            size_t offset = 0;
            std::vector<KvEntry> entries;
        };
        std::vector<SectionBlock> sections;

        auto get_or_open_section = [&](const std::string& hkey, size_t off) -> SectionBlock& {
            for (auto& s : sections) {
                if (s.header_key == hkey) return s;
            }
            sections.push_back(SectionBlock{hkey, off, {}});
            return sections.back();
        };

        size_t pos = 0;
        const size_t n = input.size();
        SectionBlock* cur_sec = nullptr;

        while (pos < n) {
            while (pos < n && (input[pos] == ' ' || input[pos] == '\t' || input[pos] == '\r' || input[pos] == '\n')) ++pos;
            if (pos >= n) break;
            const char c = input[pos];
            if (c == '#' || c == ';') {
                while (pos < n && input[pos] != '\n') ++pos;
                continue;
            }
            if (c == '[') {
                const size_t sec_off = bom + pos;
                ++pos;
                while (pos < n && (input[pos] == ' ' || input[pos] == '\t')) ++pos;
                const size_t s0 = pos;
                while (pos < n && (simd::is_ident_char(input[pos]) || input[pos] == '.')) ++pos;
                if (pos == s0) {
                    err = Error{ErrorCode::InvalidSyntax, sec_off, "empty section name in gitconfig"};
                    return false;
                }
                std::string sec_name = detail::ascii_lower(input.substr(s0, pos - s0));
                while (pos < n && (input[pos] == ' ' || input[pos] == '\t')) ++pos;
                if (pos < n && input[pos] == '"') {
                    ++pos;
                    std::string sub;
                    while (pos < n && input[pos] != '"') {
                        if (input[pos] == '\n') {
                            err = Error{ErrorCode::UnclosedQuote, bom + pos, "newline in gitconfig subsection"};
                            return false;
                        }
                        if (input[pos] == '\\' && pos + 1u < n) { ++pos; sub.push_back(input[pos++]); }
                        else { sub.push_back(input[pos++]); }
                    }
                    if (pos >= n || input[pos] != '"') {
                        err = Error{ErrorCode::UnclosedQuote, sec_off, "unclosed subsection quote in gitconfig"};
                        return false;
                    }
                    ++pos;
                    sec_name.push_back('.');
                    sec_name.append(sub);
                }
                while (pos < n && (input[pos] == ' ' || input[pos] == '\t')) ++pos;
                if (pos >= n || input[pos] != ']') {
                    err = Error{ErrorCode::InvalidSyntax, bom + pos, "expected ']' in gitconfig section"};
                    return false;
                }
                ++pos;
                cur_sec = &get_or_open_section(sec_name, sec_off);
                continue;
            }

            if (cur_sec == nullptr) {
                err = Error{ErrorCode::InvalidSyntax, bom + pos, "key-value outside section in gitconfig"};
                return false;
            }
            const size_t kv_off = bom + pos;
            const size_t k0 = pos;
            while (pos < n && simd::is_ident_char(input[pos])) ++pos;
            if (pos == k0 || !((input[k0] >= 'A' && input[k0] <= 'Z') || (input[k0] >= 'a' && input[k0] <= 'z'))) {
                err = Error{ErrorCode::InvalidSyntax, kv_off, "invalid variable name in gitconfig"};
                return false;
            }
            std::string key = detail::ascii_lower(input.substr(k0, pos - k0));
            while (pos < n && (input[pos] == ' ' || input[pos] == '\t')) ++pos;
            if (pos >= n || input[pos] == '\n' || input[pos] == '\r' || input[pos] == '#' || input[pos] == ';') {
                if (pos < n && (input[pos] == '#' || input[pos] == ';')) {
                    while (pos < n && input[pos] != '\n') ++pos;
                }
                cur_sec->entries.push_back(KvEntry{std::move(key), "true", true, kv_off});
                continue;
            }
            if (input[pos] != '=') {
                err = Error{ErrorCode::InvalidSyntax, bom + pos, "expected '=' after gitconfig key"};
                return false;
            }
            ++pos;
            std::string val;
            bool in_quote = false;
            size_t unquoted_trim_end = 0;
            while (pos < n) {
                const char vc = input[pos];
                if (!in_quote && (vc == '\n' || vc == '\r')) break;
                if (!in_quote && (vc == '#' || vc == ';')) {
                    while (pos < n && input[pos] != '\n') ++pos;
                    break;
                }
                if (vc == '"') {
                    in_quote = !in_quote;
                    ++pos;
                    unquoted_trim_end = val.size();
                    continue;
                }
                if (vc == '\\') {
                    if (pos + 1u < n && input[pos + 1u] == '\n') { pos += 2u; continue; }
                    if (pos + 2u < n && input[pos + 1u] == '\r' && input[pos + 2u] == '\n') { pos += 3u; continue; }
                    if (pos + 1u >= n) {
                        err = Error{ErrorCode::InvalidEscape, bom + pos, "dangling backslash in gitconfig"};
                        return false;
                    }
                    ++pos;
                    const char ec = input[pos++];
                    switch (ec) {
                        case 'n': val.push_back('\n'); break;
                        case 't': val.push_back('\t'); break;
                        case 'b': val.push_back('\b'); break;
                        case '"': val.push_back('"'); break;
                        case '\\': val.push_back('\\'); break;
                        default:
                            err = Error{ErrorCode::InvalidEscape, bom + pos - 2u, "unknown escape in gitconfig"};
                            return false;
                    }
                    unquoted_trim_end = val.size();
                    continue;
                }
                if (!in_quote && val.empty() && (vc == ' ' || vc == '\t')) { ++pos; continue; }
                val.push_back(vc);
                if (in_quote || (vc != ' ' && vc != '\t')) unquoted_trim_end = val.size();
                ++pos;
            }
            if (in_quote) {
                err = Error{ErrorCode::UnclosedQuote, kv_off, "unclosed quote in gitconfig value"};
                return false;
            }
            val.resize(unquoted_trim_end);
            cur_sec->entries.push_back(KvEntry{std::move(key), std::move(val), false, kv_off});
        }

        return sink.enter_object(sections.size(), bom, [&](auto& root, Error& re) -> bool {
            for (const auto& sec : sections) {
                const dsl::StringToken skey{sec.header_key, dsl::StringOrigin::ScratchUnescaped, sec.offset};
                if (!root.on_key(
                        skey,
                        [&](auto& ssink, Error& se) -> bool {
                            return ssink.enter_object(sec.entries.size(), sec.offset, [&](auto& sobj, Error& soe) -> bool {
                                for (const auto& e : sec.entries) {
                                    const dsl::StringToken ktok{e.key, dsl::StringOrigin::ScratchUnescaped, e.offset};
                                    if (!sobj.on_key(
                                            ktok,
                                            [&](auto& vsink, Error& ve) -> bool {
                                                using VT = typename std::remove_cvref_t<decltype(vsink)>::target_type;
                                                if (e.is_bare_bool) return vsink.on_bool(true, e.offset, ve);
                                                if constexpr (std::same_as<VT, bool>) {
                                                    if (e.val == "true" || e.val == "yes" || e.val == "on" || e.val == "1")
                                                        return vsink.on_bool(true, e.offset, ve);
                                                    if (e.val == "false" || e.val == "no" || e.val == "off" || e.val == "0" || e.val.empty())
                                                        return vsink.on_bool(false, e.offset, ve);
                                                } else if constexpr (std::is_arithmetic_v<VT> && !std::is_void_v<VT>) {
                                                    return vsink.on_number(dsl::NumberToken{e.val, e.offset, NodeKind::Int}, ve);
                                                } else if constexpr (std::is_void_v<VT>) {
                                                    if (e.val == "true" || e.val == "false")
                                                        return vsink.on_bool(e.val == "true", e.offset, ve);
                                                    int64_t iv = 0;
                                                    if (!e.val.empty() && num::detail::read_strict_number<int64_t>(e.val, iv))
                                                        return vsink.on_i64(iv, e.offset, ve);
                                                }
                                                return vsink.on_string(
                                                    dsl::StringToken{e.val, dsl::StringOrigin::ScratchUnescaped, e.offset}, ve);
                                            },
                                            [](Error&) noexcept { return true; },
                                            soe)) {
                                        return false;
                                    }
                                }
                                return true;
                            }, se);
                        },
                        [](Error&) noexcept { return true; },
                        re)) {
                    return false;
                }
            }
            return true;
        }, err);
    }
};

struct GitConfigEmitter {
    static void write_dom(flexser::detail::ByteSink& s, Node root) {
        for (Node sec = root.first_child(); sec; sec = sec.next_sibling()) {
            const std::string_view h = sec.name();
            const size_t dot = h.find('.');
            s.put_char('[');
            if (dot == std::string_view::npos) {
                s.put_sv(h);
            } else {
                s.put_sv(h.substr(0, dot));
                s.put_raw(" \"", 2u);
                for (char c : h.substr(dot + 1u)) {
                    if (c == '"' || c == '\\') s.put_char('\\');
                    s.put_char(c);
                }
                s.put_char('"');
            }
            s.put_raw("]\n", 2u);
            for (Node kv = sec.first_child(); kv; kv = kv.next_sibling()) {
                s.put_char('\t');
                s.put_sv(kv.name());
                s.put_raw(" = ", 3u);
                if (kv.is_bool() || kv.is_number()) {
                    s.put_sv(kv.text());
                } else {
                    const std::string_view v = kv.text();
                    if (v.find_first_of(" \t#;\"\\\n") != std::string_view::npos) s.put_double_quoted(v);
                    else s.put_sv(v);
                }
                s.put_char('\n');
            }
        }
    }
};

[[nodiscard]] inline Result<void> validate(std::string_view input, bool validate_utf8 = true) {
    return dialect::validate<GitConfigDialect>(input, validate_utf8);
}
[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
    return dialect::parse_dom_into<GitConfigDialect>(doc, input, validate_utf8);
}
[[nodiscard]] inline Result<Document> parse(std::string_view input, bool validate_utf8 = true) {
    Document doc;
    auto r = parse_into(doc, input, validate_utf8);
    if (!r) return r.error();
    return doc;
}
template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {
    return dialect::read_direct<GitConfigDialect, T>(input, forbid_views, true);
}
template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false) {
    return dialect::read_direct_into<GitConfigDialect, T>(input, out, forbid_views, true);
}
[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    GitConfigEmitter::write_dom(sink, doc.root());
    return sink.to_string();
}

} // namespace flexser::gitconfig
