// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/properties.hpp — Java `.properties` Dialect & Emitter
// ============================================================================

#include "../core/dialect.hpp"
#include "../core/document.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace flexser::properties {

namespace detail {

[[nodiscard]] constexpr int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

[[nodiscard]] inline bool decode_u4(std::string_view sv, size_t& i, uint32_t& out) noexcept {
    if (i + 4u > sv.size()) return false;
    uint32_t v = 0;
    for (size_t k = 0; k < 4u; ++k) {
        const int h = hex_nibble(sv[i + k]);
        if (h < 0) return false;
        v = (v << 4u) | static_cast<uint32_t>(h);
    }
    i += 4u;
    out = v;
    return true;
}

[[nodiscard]] inline bool unescape_prop_token(
    std::string_view raw, std::string& out, size_t base_off, Error& err) {
    out.clear();
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size();) {
        const char c = raw[i++];
        if (c != '\\') { out.push_back(c); continue; }
        if (i >= raw.size()) { out.push_back('\\'); break; }
        const char e = raw[i++];
        switch (e) {
            case 't': out.push_back('\t'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 'f': out.push_back('\f'); break;
            case '\\': out.push_back('\\'); break;
            case 'u': {
                uint32_t u1 = 0;
                if (!decode_u4(raw, i, u1)) {
                    err = Error{ErrorCode::InvalidEscape, base_off + i - 2u, "invalid \\uXXXX in properties"};
                    return false;
                }
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    if (i + 2u <= raw.size() && raw[i] == '\\' && raw[i + 1u] == 'u') {
                        size_t j = i + 2u;
                        uint32_t u2 = 0;
                        if (decode_u4(raw, j, u2) && u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                            i = j;
                            const uint32_t cp = 0x10000u + (((u1 - 0xD800u) << 10u) | (u2 - 0xDC00u));
                            (void)dsl::append_utf8_codepoint(out, cp);
                            break;
                        }
                    }
                    err = Error{ErrorCode::InvalidEscape, base_off + i - 6u, "unpaired high surrogate"};
                    return false;
                }
                if (!dsl::append_utf8_codepoint(out, u1)) {
                    err = Error{ErrorCode::InvalidEscape, base_off + i - 6u, "invalid surrogate"};
                    return false;
                }
                break;
            }
            default: out.push_back(e); break;
        }
    }
    return true;
}

[[nodiscard]] inline bool has_trailing_continuation(std::string_view line) noexcept {
    size_t bs = 0, p = line.size();
    while (p > 0u && line[p - 1u] == '\\') { ++bs; --p; }
    return (bs & 1u) != 0u;
}

} // namespace detail

struct PropertiesDialect {
    static constexpr Format kFormat = Format::Properties;
    static constexpr bool kStripUtf8Bom = true;

    template <typename Sink>
    [[nodiscard]] static bool parse_root(std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (validate_utf8 && !utf8::validate(input)) {
            err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8 in properties"};
            return false;
        }
        return sink.enter_object(0u, bom, [&](auto& obj, Error& oe) -> bool {
            size_t pos = 0;
            const size_t n = input.size();
            std::string logical, kbuf, vbuf;

            auto next_raw_line = [&](std::string_view& out_line, size_t& line_off) -> bool {
                if (pos >= n) return false;
                line_off = bom + pos;
                const size_t nl = simd::find_byte_fast(input.data() + pos, n - pos, '\n');
                std::string_view ln = input.substr(pos, nl);
                if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1u);
                pos = (pos + nl < n) ? (pos + nl + 1u) : n;
                out_line = ln;
                return true;
            };

            std::string_view raw_ln;
            size_t ln_off = 0;
            while (next_raw_line(raw_ln, ln_off)) {
                size_t ws = 0;
                while (ws < raw_ln.size() && (raw_ln[ws] == ' ' || raw_ln[ws] == '\t' || raw_ln[ws] == '\f')) ++ws;
                const std::string_view trimmed = raw_ln.substr(ws);
                if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == '!') continue;

                const size_t entry_off = ln_off + ws;
                bool borrowed = true;
                bool continued = detail::has_trailing_continuation(trimmed);
                std::string_view active = trimmed;
                if (continued) {
                    logical.assign(trimmed.data(), trimmed.size() - 1u);
                    while (continued) {
                        std::string_view cont_ln;
                        size_t cont_off = 0;
                        if (!next_raw_line(cont_ln, cont_off)) break;
                        size_t cws = 0;
                        while (cws < cont_ln.size() && (cont_ln[cws] == ' ' || cont_ln[cws] == '\t' || cont_ln[cws] == '\f')) ++cws;
                        const std::string_view ctrim = cont_ln.substr(cws);
                        continued = detail::has_trailing_continuation(ctrim);
                        logical.append(ctrim.data(), continued ? (ctrim.size() - 1u) : ctrim.size());
                    }
                    active = logical;
                    borrowed = false;
                }

                size_t i = 0;
                bool key_has_bs = false;
                while (i < active.size()) {
                    const char c = active[i];
                    if (c == '\\') { key_has_bs = true; i += (i + 1u < active.size()) ? 2u : 1u; continue; }
                    if (c == '=' || c == ':' || c == ' ' || c == '\t' || c == '\f') break;
                    ++i;
                }
                const std::string_view raw_key = active.substr(0, i);
                while (i < active.size() && (active[i] == ' ' || active[i] == '\t' || active[i] == '\f')) ++i;
                if (i < active.size() && (active[i] == '=' || active[i] == ':')) {
                    ++i;
                    while (i < active.size() && (active[i] == ' ' || active[i] == '\t' || active[i] == '\f')) ++i;
                }
                const std::string_view raw_val = active.substr(i);
                const bool val_has_bs = raw_val.find('\\') != std::string_view::npos;

                dsl::StringToken ktok;
                if (!key_has_bs && borrowed) {
                    ktok = dsl::StringToken{raw_key, dsl::StringOrigin::InputBorrowed, entry_off};
                } else {
                    if (!detail::unescape_prop_token(raw_key, kbuf, entry_off, oe)) return false;
                    ktok = dsl::StringToken{kbuf, dsl::StringOrigin::ScratchUnescaped, entry_off};
                }

                const size_t val_off = entry_off + i;
                dsl::StringToken vtok;
                if (!val_has_bs && borrowed) {
                    vtok = dsl::StringToken{raw_val, dsl::StringOrigin::InputBorrowed, val_off};
                } else {
                    if (!detail::unescape_prop_token(raw_val, vbuf, val_off, oe)) return false;
                    vtok = dsl::StringToken{vbuf, dsl::StringOrigin::ScratchUnescaped, val_off};
                }

                if (!obj.on_key(
                        ktok,
                        [&](auto& fsink, Error& fe) -> bool {
                            using FT = typename std::remove_cvref_t<decltype(fsink)>::target_type;
                            if constexpr (std::same_as<FT, bool>) {
                                if (const auto b = num::parse_bool(vtok.bytes)) return fsink.on_bool(*b, val_off, fe);
                            } else if constexpr (std::is_arithmetic_v<FT> && !std::is_void_v<FT>) {
                                return fsink.on_number(dsl::NumberToken{vtok.bytes, val_off, NodeKind::Float}, fe);
                            }
                            return fsink.on_string(vtok, fe);
                        },
                        [](Error&) noexcept { return true; },
                        oe)) {
                    return false;
                }
            }
            return true;
        }, err);
    }
};

struct PropertiesEmitter {
    static constexpr bool kNeedsExactContainerCount = false;
    static constexpr bool kSortObjectKeys = false;
    static constexpr bool kOmitNullOptionalFields = true;

    static void put_escaped(flexser::detail::ByteSink& s, std::string_view sv, bool is_key) {
        for (size_t i = 0; i < sv.size(); ++i) {
            const char c = sv[i];
            switch (c) {
                case '\\': s.put_raw("\\\\", 2u); break;
                case '\n': s.put_raw("\\n", 2u); break;
                case '\r': s.put_raw("\\r", 2u); break;
                case '\t': s.put_raw("\\t", 2u); break;
                case '\f': s.put_raw("\\f", 2u); break;
                case '=': case ':': case '#': case '!': case ' ':
                    if (is_key || i == 0u) s.put_char('\\');
                    s.put_char(c);
                    break;
                default: s.put_char(c); break;
            }
        }
    }

    static void emit_null(flexser::detail::ByteSink&) {}
    static void emit_bool(flexser::detail::ByteSink& s, bool v) { s.put_bool(v); }
    static void emit_i64(flexser::detail::ByteSink& s, int64_t v) { s.put_i64(v); }
    static void emit_u64(flexser::detail::ByteSink& s, uint64_t v) { s.put_u64(v); }
    static void emit_f64(flexser::detail::ByteSink& s, double v) { s.put_f64<num::FloatStyle::Shortest>(v); }
    static void emit_string(flexser::detail::ByteSink& s, std::string_view sv) { put_escaped(s, sv, false); }
    static void emit_bytes(flexser::detail::ByteSink& s, std::span<const std::byte> b) {
        put_escaped(s, std::string_view(reinterpret_cast<const char*>(b.data()), b.size()), false);
    }
    static void begin_array(flexser::detail::ByteSink&, size_t) {}
    static void before_element(flexser::detail::ByteSink& s, size_t idx) { if (idx > 0u) s.put_char(','); }
    static void end_array(flexser::detail::ByteSink&) {}
    static void begin_object(flexser::detail::ByteSink&, size_t) {}
    static void emit_key(flexser::detail::ByteSink& s, std::string_view k, size_t idx) {
        if (idx > 0u) s.put_char('\n');
        put_escaped(s, k, true);
        s.put_char('=');
    }
    static void end_object(flexser::detail::ByteSink& s) { s.put_char('\n'); }
};

[[nodiscard]] inline Result<void> validate(std::string_view input, bool validate_utf8 = true) {
    return dialect::validate<PropertiesDialect>(input, validate_utf8);
}
[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
    return dialect::parse_dom_into<PropertiesDialect>(doc, input, validate_utf8);
}
[[nodiscard]] inline Result<Document> parse(std::string_view input, bool validate_utf8 = true) {
    Document doc;
    auto r = parse_into(doc, input, validate_utf8);
    if (!r) return r.error();
    return doc;
}
template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, bool forbid_views = false) {
    return dialect::read_direct<PropertiesDialect, T>(input, forbid_views, true);
}
template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, bool forbid_views = false) {
    return dialect::read_direct_into<PropertiesDialect, T>(input, out, forbid_views, true);
}
template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    dialect::emit_reflected<PropertiesEmitter>(sink, val);
    return sink.to_string();
}
[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    dialect::emit_dom_node<PropertiesEmitter>(sink, doc.root());
    return sink.to_string();
}

} // namespace flexser::properties
