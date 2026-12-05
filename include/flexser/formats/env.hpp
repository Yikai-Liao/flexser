// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/env.hpp — Declarative `.env` Specification & Facade
// ============================================================================

#include "../core/line_engine.hpp"

#include <string>
#include <string_view>

namespace flexser::env {

struct EnvSpec {
    static constexpr Format kFormat = Format::Env;

    template <typename ObjScope>
    [[nodiscard]] static bool scan_entries(std::string_view sv, size_t bom, ObjScope& obj, Error& oe) {
        using namespace flexser::detail::cfg;
        const char* const base = sv.data();
        size_t pos = 0; std::string kbuf, vbuf;
        auto peek = [&]() noexcept { return pos < sv.size() ? sv[pos] : '\0'; };
        auto spaces = [&]() noexcept { while (peek() == ' ' || peek() == '\t' || peek() == '\r') ++pos; };
        auto fail = [&](ErrorCode c, size_t off, const char* msg) noexcept { oe = Error{c, off, msg}; return false; };

        while (pos < sv.size()) {
            spaces(); if (pos == sv.size()) break;
            if (peek() == '\n') { ++pos; continue; }
            if (peek() == '#') { const size_t r = simd::find_byte(base + pos, sv.size() - pos, '\n'); pos = (pos + r >= sv.size()) ? sv.size() : (pos + r + 1u); continue; }
            if (sv.substr(pos).starts_with("export") && pos + 6u < sv.size() && (sv[pos + 6u] == ' ' || sv[pos + 6u] == '\t')) {
                const size_t saved = pos; pos += 6u; spaces(); if (peek() == '=') pos = saved;
            }
            const size_t koff = pos; dsl::StringToken ktok{};
            if (peek() == '"') {
                const size_t f = ++pos;
                while (pos < sv.size() && peek() != '"' && peek() != '\n') { if (peek() == '\\' && pos + 1u < sv.size()) ++pos; ++pos; }
                if (peek() != '"') return fail(ErrorCode::InvalidSyntax, bom + pos, "unclosed .env key");
                const std::string_view raw = sv.substr(f, pos++ - f);
                if (raw.find('\\') != std::string_view::npos) {
                    kbuf.resize(raw.size()); size_t ulen = 0;
                    if (!escape::unescape_backslash_into(raw.data(), raw.size(), kbuf.data(), ulen, true))
                        return fail(ErrorCode::InvalidEscape, bom + f, "invalid .env key escape");
                    kbuf.resize(ulen); ktok = {kbuf, dsl::StringOrigin::ScratchUnescaped, bom + f};
                } else ktok = {raw, dsl::StringOrigin::InputBorrowed, bom + f};
            } else {
                if (!env_key_char(peek(), true)) return fail(ErrorCode::InvalidSyntax, bom + pos, "invalid .env variable");
                ++pos; while (env_key_char(peek(), false) || peek() == '-') ++pos;
                ktok = {sv.substr(koff, pos - koff), dsl::StringOrigin::InputBorrowed, bom + koff};
            }
            spaces(); if (peek() != '=') return fail(ErrorCode::InvalidSyntax, bom + pos, "expected '='");
            ++pos; spaces();
            const size_t first = pos; vbuf.clear(); char quote = '\0'; bool mod = false;
            while (pos < sv.size()) {
                const char c = peek();
                if (!quote && (c == '\n' || c == ' ' || c == '\t' || c == '\r' || (c == '#' && pos == first))) break;
                if (c == '\0') return fail(ErrorCode::InvalidSyntax, bom + pos, "NUL in .env");
                ++pos;
                if (quote && c == quote) quote = '\0';
                else if (!quote && (c == '\'' || c == '"')) { quote = c; if (!mod) vbuf.assign(sv.substr(first, pos - first - 1u)); mod = true; }
                else if (c == '\\' && quote != '\'') {
                    if (!mod) vbuf.assign(sv.substr(first, pos - first - 1u)); mod = true;
                    const char ec = peek();
                    if (ec != 'n' && ec != '\\' && ec != '\'' && ec != '"' && ec != '$' && ec != ' ')
                        return fail(ErrorCode::InvalidEscape, bom + pos, "invalid .env escape");
                    ++pos; vbuf.push_back(ec == 'n' ? '\n' : ec);
                } else if (mod) vbuf.push_back(c);
            }
            if (quote) return fail(ErrorCode::InvalidSyntax, bom + pos, "unclosed .env quote");
            const size_t last = pos; spaces();
            if (peek() == '#') pos += simd::find_byte(base + pos, sv.size() - pos, '\n');
            if (pos != sv.size() && peek() != '\n') return fail(ErrorCode::InvalidSyntax, bom + pos, "trailing .env data");
            if (pos < sv.size()) ++pos;

            const size_t voff = bom + first;
            if (!obj.on_key(ktok, [&](auto& vsink, Error& ve) -> bool {
                    using VT = typename std::remove_cvref_t<decltype(vsink)>::target_type;
                    if (mod) return core::line_detail::dispatch_coerced_string(vsink, {vbuf, dsl::StringOrigin::ScratchUnescaped, voff}, false, ve);
                    const std::string_view rv = num::trim_ascii(sv.substr(first, last - first));
                    const size_t roff = rv.empty() ? voff : (bom + static_cast<size_t>(rv.data() - base));
                    if constexpr (std::is_void_v<VT>) {
                        const NodeKind k = rv.empty() ? NodeKind::String : bare_config_kind(rv);
                        if (k == NodeKind::Bool) return vsink.on_bool(!rv.empty() && rv[0] == 't', roff, ve);
                        if (k == NodeKind::Int || k == NodeKind::Float) return vsink.on_number({rv, roff, k}, ve);
                    }
                    return core::line_detail::dispatch_coerced_string(vsink, {rv, dsl::StringOrigin::InputBorrowed, roff}, false, ve);
                }, [](Error&) noexcept { return true; }, oe)) return false;
        }
        return true;
    }
};

using EnvDialect = core::FlatLineKvDialect<EnvSpec>;

FLEXSER_DEFINE_DIALECT_API_OPTS(EnvDialect, bool, true)

inline void write_string_into(const Document& doc, std::string& out) {
    flexser::detail::ByteSink sink(out, doc.raw_input().size() + 64u);
    for (Node c = doc.root().first_child(); c; c = c.next_sibling()) {
        if (c.is_container() || c.is_null()) continue;
        flexser::detail::cfg::put_env_key(sink, c.name()); sink.put_char('=');
        if (c.is_string()) flexser::detail::cfg::put_env_string(sink, c.text());
        else flexser::detail::cfg::write_dom_scalar_cfg(sink, c, false, true);
        sink.put_char('\n');
    }
    sink.finish_into_target();
}
[[nodiscard]] inline std::string write_string(const Document& doc) { std::string out; write_string_into(doc, out); return out; }
template <typename T>
inline void to_string_into(const T& val, std::string& out) {
    flexser::detail::ByteSink sink(out, 256u); flexser::detail::cfg::encode_env_obj(sink, val); sink.finish_into_target();
}
template <typename T>
[[nodiscard]] inline std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u); flexser::detail::cfg::encode_env_obj(sink, val); return sink.to_string();
}

} // namespace flexser::env
