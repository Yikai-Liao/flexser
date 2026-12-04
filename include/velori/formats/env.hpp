// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/env.hpp — Highway Pre-Indexed `.env` Parser & Direct `ByteSink` Writer
// ============================================================================

#include "../core/document.hpp"
#include "../core/simd_scan.hpp"
#include "../core/utf8_dfa.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::env {

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;

    std::string_view sv = raw_input;
    const size_t bom_off = velori::detail::strip_utf8_bom(sv);

    size_t bad = 0;
    if (validate_utf8 && !utf8::validate(sv, &bad))
        return Error{ErrorCode::InvalidUtf8, bom_off + bad, "invalid UTF-8 in .env"};

    using namespace velori::detail::cfg;
    const char* const base = sv.data();
    TapeBuilder tb(doc, Format::Env, base, sv.size());
    const uint32_t root_obj = tb.open_container(NodeKind::Object, 0u);
    size_t pos = 0;
    auto peek = [&]() { return pos < sv.size() ? sv[pos] : '\0'; };
    auto spaces = [&]() {
        while (peek() == ' ' || peek() == '\t' || peek() == '\r') ++pos;
    };
    auto fail = [&](const char* msg) { return Error{ErrorCode::InvalidSyntax, bom_off + pos, msg}; };
    while (pos < sv.size()) {
        spaces();
        if (pos == sv.size()) break;
        if (peek() == '\n') { ++pos; continue; }
        if (peek() == '#') {
            const auto nl = sv.find('\n', pos);
            pos = nl == std::string_view::npos ? sv.size() : nl + 1;
            continue;
        }
        if (sv.substr(pos).starts_with("export") &&
            pos + 6 < sv.size() && (sv[pos + 6] == ' ' || sv[pos + 6] == '\t')) {
            const auto saved = pos;
            pos += 6;
            spaces();
            if (peek() == '=') pos = saved;
        }

        ConfigKey key{};
        if (peek() == '"') {
            // Quoted names extend dotenvy for keys that cannot be exported to a shell.
            const auto first = ++pos;
            while (pos < sv.size() && peek() != '"' && peek() != '\n') {
                if (peek() == '\\' && pos + 1 < sv.size()) ++pos;
                ++pos;
            }
            if (peek() != '"') return fail("unclosed quoted .env key");
            const auto raw = sv.substr(first, pos++ - first);
            auto token = config_key(tb, base, raw, '"');
            if (!token) return token.error();
            key = *token;
        } else {
            const auto first = pos;
            if (!env_key_char(peek(), true)) return fail("invalid dotenvy variable name");
            ++pos;
            while (env_key_char(peek(), false) || peek() == '-') ++pos;
            key = {static_cast<uint32_t>(first), static_cast<uint32_t>(pos - first), false};
        }
        spaces();
        if (peek() != '=') return fail("expected '=' in .env assignment");
        ++pos;
        spaces();

        const size_t first = pos;
        std::string value;
        char quote = '\0';
        bool modified = false;
        while (pos < sv.size()) {
            const char c = peek();
            if (!quote && (c == '\n' || c == ' ' || c == '\t' || c == '\r' || (c == '#' && pos == first))) break;
            if (c == '\0') return fail("NUL in .env value");
            ++pos;
            if (quote && c == quote) {
                quote = '\0';
            } else if (!quote && (c == '\'' || c == '"')) {
                quote = c;
                if (!modified) value.assign(sv.substr(first, pos - first - 1));
                modified = true;
            } else if (c == '\\' && quote != '\'') {
                if (!modified) value.assign(sv.substr(first, pos - first - 1));
                modified = true;
                const char escaped = peek();
                if (escaped != 'n' && escaped != '\\' && escaped != '\'' && escaped != '"' &&
                    escaped != '$' && escaped != ' ') return fail("invalid dotenvy escape");
                ++pos;
                value.push_back(escaped == 'n' ? '\n' : escaped);
            } else if (modified) {
                value.push_back(c);
            }
        }
        if (quote) return fail("unclosed .env quote");
        const size_t last = pos;
        spaces();
        if (peek() == '#') {
            const auto nl = sv.find('\n', pos);
            pos = nl == std::string_view::npos ? sv.size() : nl;
        }
        if (pos != sv.size() && peek() != '\n') return fail("trailing data in dotenvy assignment");
        if (pos < sv.size()) ++pos;

        if (modified) {
            const auto offset = tb.arena().append(value);
            tb.emit_leaf(NodeKind::String, root_obj, key.offset, key.size, key.arena, offset,
                         static_cast<uint32_t>(value.size()), true);
        } else {
            auto r = emit_config_scalar(tb, base, root_obj, key, sv.substr(first, last - first));
            if (!r) return r;
        }
    }

    tb.close_container(root_obj);
    tb.finish();
    return Result<void>{};
}

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
        return env::parse_into(doc, input, validate_utf8);
    }
};

[[nodiscard]] inline Result<Document> parse(std::string_view input, bool validate_utf8 = true) {
    Document doc;
    auto r = parse_into(doc, input, validate_utf8);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, bool validate_utf8 = true) {
    return velori::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return parse_into(d, sv, validate_utf8);
    });
}

[[nodiscard]] inline std::string write_string(const Document& doc) {
    velori::detail::ByteSink sink(doc.raw_input().size() + 64u);
    for (Node c = doc.root().first_child(); c; c = c.next_sibling()) {
        if (c.is_container() || c.is_null()) continue;
        velori::detail::cfg::put_env_key(sink, c.name());
        sink.put_char('=');
        if (c.is_string()) velori::detail::cfg::put_env_string(sink, c.text());
        else velori::detail::cfg::write_dom_scalar_cfg(sink, c, false, true);
        sink.put_char('\n');
    }
    return sink.to_string();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    velori::detail::ByteSink sink(256u);
    velori::detail::cfg::encode_env_obj(sink, val);
    return sink.to_string();
}

} // namespace velori::env
