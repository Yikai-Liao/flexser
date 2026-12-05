// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/env.hpp — Single-Pass `.env` Lexer + Zero-Tape `EnvValueCursor`
// ============================================================================

#include "../core/document.hpp"
#include "../core/escape.hpp"
#include "../core/serde.hpp"
#include "../core/simd_scan.hpp"
#include "../core/utf8_dfa.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::env {

namespace detail {

template <typename EmitFn>
[[nodiscard]] Result<void> scan_env_entries(
    std::string_view sv, size_t bom_off, StringArena& arena, bool validate_utf8, EmitFn&& emit) {
    size_t bad = 0;
    if (validate_utf8 && !utf8::validate(sv, &bad))
        return Error{ErrorCode::InvalidUtf8, bom_off + bad, "invalid UTF-8 in .env"};

    using namespace flexser::detail::cfg;
    const char* const base = sv.data();
    size_t pos = 0;
    auto peek = [&]() noexcept { return pos < sv.size() ? sv[pos] : '\0'; };
    auto spaces = [&]() noexcept { while (peek() == ' ' || peek() == '\t' || peek() == '\r') ++pos; };
    auto fail = [&](const char* msg) noexcept { return Error{ErrorCode::InvalidSyntax, bom_off + pos, msg}; };

    while (pos < sv.size()) {
        spaces();
        if (pos == sv.size()) break;
        if (peek() == '\n') { ++pos; continue; }
        if (peek() == '#') {
            const size_t rel = simd::find_byte(base + pos, sv.size() - pos, '\n');
            pos = (pos + rel >= sv.size()) ? sv.size() : (pos + rel + 1u);
            continue;
        }
        if (sv.substr(pos).starts_with("export") &&
            pos + 6u < sv.size() && (sv[pos + 6u] == ' ' || sv[pos + 6u] == '\t')) {
            const size_t saved = pos;
            pos += 6u;
            spaces();
            if (peek() == '=') pos = saved;
        }

        const size_t key_off = pos;
        std::string_view key_sv{};
        uint32_t k_raw_off = static_cast<uint32_t>(pos);
        bool key_arena = false;
        if (peek() == '"') {
            const size_t first = ++pos;
            while (pos < sv.size() && peek() != '"' && peek() != '\n') {
                if (peek() == '\\' && pos + 1u < sv.size()) ++pos;
                ++pos;
            }
            if (peek() != '"') return fail("unclosed quoted .env key");
            const std::string_view raw = sv.substr(first, pos++ - first);
            if (raw.find('\\') != std::string_view::npos) {
                char* dst = arena.alloc_raw(raw.size(), k_raw_off);
                size_t ulen = 0;
                if (!escape::unescape_backslash_into(raw.data(), raw.size(), dst, ulen, true))
                    return Error{ErrorCode::InvalidEscape, bom_off + first, "invalid quoted .env key escape"};
                arena.commit_used(k_raw_off, ulen);
                key_sv = arena.view(k_raw_off, static_cast<uint32_t>(ulen));
                key_arena = true;
            } else {
                k_raw_off = static_cast<uint32_t>(first);
                key_sv = raw;
            }
        } else {
            if (!env_key_char(peek(), true)) return fail("invalid dotenvy variable name");
            ++pos;
            while (env_key_char(peek(), false) || peek() == '-') ++pos;
            key_sv = sv.substr(key_off, pos - key_off);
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
                if (!modified) value.assign(sv.substr(first, pos - first - 1u));
                modified = true;
            } else if (c == '\\' && quote != '\'') {
                if (!modified) value.assign(sv.substr(first, pos - first - 1u));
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
        if (peek() == '#') pos += simd::find_byte(base + pos, sv.size() - pos, '\n');
        if (pos != sv.size() && peek() != '\n') return fail("trailing data in dotenvy assignment");
        if (pos < sv.size()) ++pos;

        if (modified) {
            const uint32_t aoff = arena.append(value);
            if (auto r = emit(NodeKind::String, key_sv, k_raw_off, key_arena,
                              arena.view(aoff, static_cast<uint32_t>(value.size())), aoff, true, bom_off + first); !r)
                return r;
        } else {
            const std::string_view raw_v = num::trim_ascii(sv.substr(first, last - first));
            const NodeKind kind = raw_v.empty() ? NodeKind::String : bare_config_kind(raw_v);
            const uint32_t voff = raw_v.empty() ? 0u : static_cast<uint32_t>(raw_v.data() - base);
            if (auto r = emit(kind, key_sv, k_raw_off, key_arena, raw_v, voff, false, bom_off + first); !r)
                return r;
        }
    }
    return {};
}

struct EnvLeafCursor {
    static constexpr bool kHasAttributes = false;
    static constexpr bool kPluralizeTags = false;
    NodeKind kind = NodeKind::String;
    std::string_view sv{};
    bool temp = false;
    size_t off = 0;

    [[nodiscard]] size_t offset() const noexcept { return off; }
    [[nodiscard]] constexpr bool is_null() const noexcept { return false; }
    void consume_null() noexcept {}
    [[nodiscard]] constexpr bool strict_types() const noexcept { return false; }
    [[nodiscard]] constexpr bool allow_singular_tags() const noexcept { return false; }
    [[nodiscard]] constexpr bool skip(Error&) noexcept { return true; }
    [[nodiscard]] bool check_sequence(Error& e) const noexcept { e = Error{ErrorCode::TypeMismatch, off, "expected sequence"}; return false; }
    [[nodiscard]] bool check_mapping(Error& e) const noexcept { e = Error{ErrorCode::TypeMismatch, off, "expected mapping"}; return false; }
    template <typename Fn> bool for_each_element(Error&, Fn&&) { return false; }
    template <typename MFn, typename TFn> bool for_each_member(Error&, MFn&&, TFn&&) { return false; }
    [[nodiscard]] bool read_scalar(NodeKind& k, std::string_view& s, bool& t, size_t& o, Error&) const noexcept {
        k = kind; s = sv; t = temp; o = off; return true;
    }
};

struct EnvRootCursor {
    static constexpr bool kHasAttributes = false;
    static constexpr bool kPluralizeTags = false;
    std::string_view sv;
    size_t bom;
    StringArena& arena;
    bool validate_utf8;

    [[nodiscard]] size_t offset() const noexcept { return bom; }
    [[nodiscard]] constexpr bool is_null() const noexcept { return false; }
    void consume_null() noexcept {}
    [[nodiscard]] constexpr bool strict_types() const noexcept { return false; }
    [[nodiscard]] constexpr bool allow_singular_tags() const noexcept { return false; }
    [[nodiscard]] constexpr bool skip(Error&) noexcept { return true; }
    [[nodiscard]] bool check_sequence(Error& e) const noexcept { e = Error{ErrorCode::TypeMismatch, bom, "expected sequence"}; return false; }
    [[nodiscard]] constexpr bool check_mapping(Error&) const noexcept { return true; }
    template <typename Fn> bool for_each_element(Error&, Fn&&) { return false; }

    template <typename MemberFn, typename TextFn>
    [[nodiscard]] bool for_each_member(Error& err, MemberFn&& on_member, TextFn&&) {
        auto r = scan_env_entries(sv, bom, arena, validate_utf8,
            [&](NodeKind kind, std::string_view k, uint32_t, bool k_arena,
                std::string_view v, uint32_t, bool v_arena, size_t voff) -> Result<void> {
                EnvLeafCursor leaf{kind, v, v_arena, voff};
                if (!on_member(k, k_arena, voff, leaf)) return err;
                return {};
            });
        if (!r) { err = r.error(); return false; }
        return true;
    }

    [[nodiscard]] bool read_scalar(NodeKind&, std::string_view&, bool&, size_t&, Error& e) const noexcept {
        e = Error{ErrorCode::TypeMismatch, bom, "expected scalar, got .env object"};
        return false;
    }
};

} // namespace detail

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    TapeBuilder tb(doc, Format::Env, sv.data(), sv.size(), (sv.size() / 24u) + 16u);
    const uint32_t root = tb.open_container(NodeKind::Object, 0u);
    auto r = detail::scan_env_entries(sv, bom, tb.arena(), validate_utf8,
        [&](NodeKind kind, std::string_view k, uint32_t koff, bool k_arena,
            std::string_view v, uint32_t voff, bool v_arena, size_t) -> Result<void> {
            tb.emit_leaf(kind, root, koff, static_cast<uint32_t>(k.size()), k_arena,
                         voff, static_cast<uint32_t>(v.size()), v_arena,
                         kind == NodeKind::Bool && !v.empty() && v[0] == 't');
            return {};
        });
    if (!r) return r;
    tb.close_container(root);
    tb.finish();
    return {};
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view raw_input, T& out, bool validate_utf8 = true, bool forbid_views = false) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    StringArena scratch;
    serde::detail::ViewLifetime life{forbid_views ? std::string_view{} : sv};
    Error err{};
    detail::EnvRootCursor cur{sv, bom, scratch, validate_utf8};
    if (!serde::detail::decode_cursor(cur, out, life, err)) return err;
    return {};
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view raw_input, bool validate_utf8 = true, bool forbid_views = false) {
    T out{};
    auto r = read_direct_into<T>(raw_input, out, validate_utf8, forbid_views);
    if (!r) return r.error();
    return out;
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
    return flexser::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return parse_into(d, sv, validate_utf8);
    });
}

[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    for (Node c = doc.root().first_child(); c; c = c.next_sibling()) {
        if (c.is_container() || c.is_null()) continue;
        flexser::detail::cfg::put_env_key(sink, c.name());
        sink.put_char('=');
        if (c.is_string()) flexser::detail::cfg::put_env_string(sink, c.text());
        else flexser::detail::cfg::write_dom_scalar_cfg(sink, c, false, true);
        sink.put_char('\n');
    }
    return sink.to_string();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    flexser::detail::cfg::encode_env_obj(sink, val);
    return sink.to_string();
}

} // namespace flexser::env
