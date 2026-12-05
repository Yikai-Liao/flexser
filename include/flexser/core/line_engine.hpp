// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/line_engine.hpp — Shared Line, Section & Stanza Key-Value Engines
// ============================================================================

#include "byte_sink.hpp"
#include "dialect.hpp"
#include "document.hpp"
#include "escape.hpp"
#include "facade.hpp"
#include "numbers.hpp"
#include "reflect.hpp"
#include "serde.hpp"
#include "simd_scan.hpp"
#include "staging.hpp"
#include "struct_writer.hpp"
#include "utf8_dfa.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::detail::cfg {

[[nodiscard]] constexpr bool env_key_char(char c, bool first) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
           (!first && ((c >= '0' && c <= '9') || c == '.'));
}

[[nodiscard]] inline NodeKind bare_config_kind(std::string_view value) noexcept {
    if (value == "true" || value == "false") return NodeKind::Bool;
    switch (num::classify_relaxed_number(value)) {
        case num::NumLexKind::Int:   return NodeKind::Int;
        case num::NumLexKind::Float: return NodeKind::Float;
        default:                     return NodeKind::String;
    }
}

} // namespace flexser::detail::cfg

namespace flexser::detail::cfg {

[[nodiscard]] constexpr bool accept_bare_ident(char c) noexcept {
    return simd::is_ident_char(c);
}

[[nodiscard]] constexpr bool accept_yaml_bare_key(char c) noexcept {
    return simd::is_ident_char(c) && static_cast<uint8_t>(c - '0') > 9u && c != '-';
}

[[nodiscard]] constexpr bool accept_env_bare_key(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

inline constexpr core::KeyFrameSpec kTomlKeySpec{"", " = ", '\0', &accept_bare_ident};
inline constexpr core::KeyFrameSpec kYamlKeySpec{"", ": ",  '\0', &accept_yaml_bare_key};
inline constexpr core::KeyFrameSpec kIniKeySpec {"", " = ", '\0', &accept_bare_ident};
inline constexpr core::KeyFrameSpec kEnvKeySpec {"", "=",   '\0', &accept_env_bare_key};

inline constexpr std::array<uint8_t, 256> kIniSpecialLut = []() consteval {
    std::array<uint8_t, 256> t{};
    for (char c : std::string_view(";#=\"'\\\n\r")) t[static_cast<uint8_t>(c)] = 1u;
    return t;
}();

inline constexpr std::array<uint8_t, 256> kYamlSpecialLut = []() consteval {
    std::array<uint8_t, 256> t{};
    for (char c : std::string_view(":#\"'\n\r")) t[static_cast<uint8_t>(c)] = 1u;
    return t;
}();

[[nodiscard]] inline bool needs_ini_quotes(std::string_view sv) noexcept {
    if (sv.empty() || static_cast<uint8_t>(sv.front()) <= 0x20u || static_cast<uint8_t>(sv.back()) <= 0x20u)
        return true;
    for (char c : sv) {
        const auto byte = static_cast<uint8_t>(c);
        if (byte < 0x20 || byte == 0x7F || kIniSpecialLut[byte] != 0u) return true;
    }
    return false;
}

[[nodiscard]] inline bool needs_yaml_quotes(std::string_view text) noexcept {
    if (text.empty() || text == "<<" || text == "null" || text == "Null" || text == "NULL" ||
        text == "true" || text == "True" || text == "TRUE" ||
        text == "false" || text == "False" || text == "FALSE") return true;
    const auto first = static_cast<uint8_t>(text.front());
    if (first <= 0x20 || static_cast<uint8_t>(text.back()) <= 0x20 ||
        std::string_view(R"yaml(!&*{}[],#|>@`%:"'?-+~.0123456789)yaml").find(text.front()) != std::string_view::npos)
        return true;
    for (char c : text) {
        const auto byte = static_cast<uint8_t>(c);
        if (byte < 0x20 || byte == 0x7f || kYamlSpecialLut[byte] != 0u) return true;
    }
    return false;
}

inline void put_escaped_with_7f(ByteSink& sink, std::string_view text, std::string_view del_seq) {
    sink.put_char('"');
    for (size_t start = 0;;) {
        const auto del = text.find('\x7f', start);
        if (del == std::string_view::npos) {
            sink.put_backslash_escaped(text.substr(start));
            break;
        }
        sink.put_backslash_escaped(text.substr(start, del - start));
        sink.put_sv(del_seq);
        start = del + 1u;
    }
    sink.put_char('"');
}

inline void put_yaml_scalar(ByteSink& sink, std::string_view text) {
    if (!needs_yaml_quotes(text)) { sink.put_sv(text); return; }
    put_escaped_with_7f(sink, text, "\\x7f");
}

inline void put_toml_quoted(ByteSink& sink, std::string_view text) {
    put_escaped_with_7f(sink, text, "\\u007f");
}

[[nodiscard]] inline std::string toml_key(std::string_view text) {
    if (!text.empty() && simd::ident_prefix(text) == text.size()) return std::string(text);
    ByteSink sink(128);
    put_toml_quoted(sink, text);
    return sink.to_string();
}

inline void put_ini_key(ByteSink& sink, std::string_view key) {
    if (needs_ini_quotes(key) || key.find_first_of(":[]") != std::string_view::npos)
        sink.put_double_quoted(key);
    else sink.put_sv(key);
}

inline void put_env_key(ByteSink& sink, std::string_view name) {
    if (!name.empty() && env_key_char(name.front(), true) &&
        std::all_of(name.begin() + 1, name.end(), [](char c) { return env_key_char(c, false); }))
        sink.put_sv(name);
    else sink.put_double_quoted(name);
}

inline void put_env_string(ByteSink& sink, std::string_view value) {
    if (!needs_ini_quotes(value) && value.find_first_of(" $\t") == std::string_view::npos &&
        bare_config_kind(value) == NodeKind::String) {
        sink.put_sv(value);
        return;
    }
    sink.put_char('"');
    for (char c : value) {
        switch (c) {
            case '\n': sink.put_sv("\\n"); break;
            case '"': case '\\': case '$': sink.put_2chars('\\', c); break;
            default: sink.put_char(c); break;
        }
    }
    sink.put_char('"');
}

template <typename T>
constexpr bool is_table_like() noexcept {
    using Clean = std::remove_cvref_t<T>;
    if constexpr (reflect::is_rename_v<Clean> || reflect::is_optional_v<Clean>)
        return is_table_like<typename Clean::value_type>();
    else
        return reflect::ReflectableAggregate<Clean> || reflect::is_string_map_v<Clean>;
}

template <typename T>
constexpr bool is_array_of_tables() noexcept {
    using Clean = std::remove_cvref_t<T>;
    if constexpr (reflect::is_rename_v<Clean>) return is_array_of_tables<typename Clean::value_type>();
    else if constexpr (reflect::is_vector_v<Clean>) return reflect::ReflectableAggregate<typename Clean::value_type>;
    else return false;
}

template <typename T>
void encode_toml_val(ByteSink& sink, const T& raw_v) {
    const auto& v = serde::detail::unwrap_all(raw_v);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (std::is_same_v<Clean, bool>) sink.put_bool(v);
    else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) sink.put_i64(static_cast<int64_t>(v));
    else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) sink.put_u64(static_cast<uint64_t>(v));
    else if constexpr (std::is_floating_point_v<Clean>) sink.put_f64<num::FloatStyle::ForceDecimal, num::NonFiniteStyle::LowerInfNan>(v);
    else if constexpr (std::is_convertible_v<Clean, std::string_view>) put_toml_quoted(sink, std::string_view(v));
    else if constexpr (reflect::is_vector_v<Clean>) {
        sink.put_char('[');
        bool first = true;
        for (const typename Clean::value_type& item : v) {
            if (!first) sink.put_2chars(',', ' ');
            first = false;
            encode_toml_val(sink, item);
        }
        sink.put_char(']');
    }
}

template <typename T>
void encode_toml_table(ByteSink& sink, const T& raw_obj, std::string_view prefix) {
    const auto& obj = serde::detail::unwrap_rename(raw_obj);
    using Clean = std::remove_cvref_t<decltype(obj)>;
    if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, v] : obj) {
            if constexpr (!is_table_like<decltype(v)>() && !is_array_of_tables<decltype(v)>()) {
                sink.put_sv(toml_key(k)); sink.put_raw(" = ", 3); encode_toml_val(sink, v); sink.put_char('\n');
            }
        }
        for (const auto& [k, v] : obj) {
            if constexpr (is_table_like<decltype(v)>()) {
                const std::string sub = prefix.empty() ? toml_key(k) : (std::string(prefix) + "." + toml_key(k));
                if (sink.size() > 0) sink.put_char('\n');
                sink.put_char('['); sink.put_sv(sub); sink.put_2chars(']', '\n');
                encode_toml_table(sink, v, sub);
            }
        }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto ic) {
            const auto& f = serde::detail::unwrap_all(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (!is_table_like<FC>() && !is_array_of_tables<FC>()) {
                constexpr auto& ent = core::PreFormattedKeys<Clean, kTomlKeySpec>::kEntries[decltype(ic)::value];
                auto emit_k = [&]() {
                    if constexpr (ent.len > 0) sink.put_raw(ent.bytes.data(), ent.len);
                    else { sink.put_sv(toml_key(fn)); sink.put_raw(" = ", 3); }
                };
                if constexpr (reflect::is_optional_v<FC>) {
                    if (f.has_value()) { emit_k(); encode_toml_val(sink, *f); sink.put_char('\n'); }
                } else {
                    emit_k(); encode_toml_val(sink, f); sink.put_char('\n');
                }
            }
        });
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto) {
            const auto& f = serde::detail::unwrap_rename(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (is_table_like<FC>()) {
                const std::string sub = prefix.empty() ? toml_key(fn) : (std::string(prefix) + "." + toml_key(fn));
                if constexpr (reflect::is_optional_v<FC>) {
                    if (!f.has_value()) return;
                    if (sink.size() > 0) sink.put_char('\n');
                    sink.put_char('['); sink.put_sv(sub); sink.put_2chars(']', '\n');
                    encode_toml_table(sink, *f, sub);
                } else {
                    if (sink.size() > 0) sink.put_char('\n');
                    sink.put_char('['); sink.put_sv(sub); sink.put_2chars(']', '\n');
                    encode_toml_table(sink, f, sub);
                }
            } else if constexpr (is_array_of_tables<FC>()) {
                const std::string sub = prefix.empty() ? toml_key(fn) : (std::string(prefix) + "." + toml_key(fn));
                for (const auto& item : f) {
                    if (sink.size() > 0) sink.put_char('\n');
                    sink.put_raw("[[", 2); sink.put_sv(sub); sink.put_raw("]]\n", 3);
                    encode_toml_table(sink, item, sub);
                }
            }
        });
    }
}

template <typename T>
void encode_yaml_value(ByteSink& sink, const T& raw_v, size_t indent);

template <typename F>
void emit_yaml_kv(ByteSink& sink, std::string_view fname, const char* pre_lit, uint8_t pre_len,
                  const F& raw_f, size_t indent, bool& first_in_seq, bool in_seq) {
    const auto& f = serde::detail::unwrap_all(raw_f);
    using FC = std::remove_cvref_t<decltype(f)>;
    if constexpr (reflect::is_optional_v<FC>) {
        if (!f.has_value()) {
            if (!in_seq || !first_in_seq) sink.put_spaces(indent);
            first_in_seq = false;
            if (pre_len > 0 && fname.front() != '\0') { sink.put_raw(pre_lit, pre_len); sink.put_raw("null\n", 5); }
            else { put_yaml_scalar(sink, fname); sink.put_raw(": null\n", 7); }
            return;
        }
        emit_yaml_kv(sink, fname, pre_lit, pre_len, *f, indent, first_in_seq, in_seq);
    } else {
        if (!in_seq || !first_in_seq) sink.put_spaces(indent);
        first_in_seq = false;
        auto emit_key_colon = [&](bool with_space) {
            if (pre_len > 0) {
                sink.put_raw(pre_lit, with_space ? pre_len : (pre_len - 1u));
            } else {
                put_yaml_scalar(sink, fname);
                if (with_space) sink.put_2chars(':', ' ');
                else sink.put_char(':');
            }
        };
        if constexpr (reflect::ReflectableAggregate<FC> || reflect::is_string_map_v<FC>) {
            emit_key_colon(false); sink.put_char('\n'); encode_yaml_value(sink, f, indent + 2u);
        } else if constexpr (reflect::is_vector_v<FC>) {
            if (f.size() == 0) { emit_key_colon(true); sink.put_raw("[]\n", 3); }
            else { emit_key_colon(false); sink.put_char('\n'); encode_yaml_value(sink, f, indent + 2u); }
        } else {
            emit_key_colon(true); encode_yaml_value(sink, f, indent); sink.put_char('\n');
        }
    }
}

template <typename T>
void encode_yaml_value(ByteSink& sink, const T& raw_v, size_t indent) {
    const auto& v = serde::detail::unwrap_all(raw_v);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (reflect::is_optional_v<Clean>) {
        if (v.has_value()) encode_yaml_value(sink, *v, indent);
        else sink.put_raw("null", 4);
    } else if constexpr (std::is_same_v<Clean, bool>) sink.put_bool(v);
    else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) sink.put_i64(static_cast<int64_t>(v));
    else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) sink.put_u64(static_cast<uint64_t>(v));
    else if constexpr (std::is_floating_point_v<Clean>) {
        if (std::isnan(v)) sink.put_sv(".nan");
        else if (std::isinf(v)) sink.put_sv(v < 0 ? "-.inf" : ".inf");
        else sink.put_f64(v);
    } else if constexpr (std::is_convertible_v<Clean, std::string_view>) {
        put_yaml_scalar(sink, std::string_view(v));
    } else if constexpr (reflect::is_vector_v<Clean>) {
        if (v.size() == 0) { sink.put_sv("[]"); return; }
        using ElemT = typename Clean::value_type;
        for (const auto& item : v) {
            sink.put_spaces(indent);
            sink.put_2chars('-', ' ');
            if constexpr (reflect::ReflectableAggregate<ElemT>) {
                bool first = true;
                reflect::for_each_field(item, [&](std::string_view fn, const auto& f, auto ic) {
                    constexpr auto& ent = core::PreFormattedKeys<ElemT, kYamlKeySpec>::kEntries[decltype(ic)::value];
                    emit_yaml_kv(sink, fn, ent.bytes.data(), ent.len, f, indent + 2u, first, true);
                });
            } else if constexpr (reflect::is_vector_v<ElemT> || reflect::is_string_map_v<ElemT>) {
                sink.put_char('\n'); encode_yaml_value(sink, item, indent + 2u);
            } else {
                encode_yaml_value(sink, static_cast<const ElemT&>(item), indent + 2u); sink.put_char('\n');
            }
        }
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, val] : v) {
            bool first = false;
            emit_yaml_kv(sink, k, nullptr, 0, val, indent, first, false);
        }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(v, [&](std::string_view fn, const auto& f, auto ic) {
            bool first = false;
            constexpr auto& ent = core::PreFormattedKeys<Clean, kYamlKeySpec>::kEntries[decltype(ic)::value];
            emit_yaml_kv(sink, fn, ent.bytes.data(), ent.len, f, indent, first, false);
        });
    }
}

template <typename T>
void encode_ini_scalar(ByteSink& sink, const T& raw_v, bool env = false) {
    const auto& v = serde::detail::unwrap_all(raw_v);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (std::is_same_v<Clean, bool>) sink.put_bool(v);
    else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) sink.put_i64(static_cast<int64_t>(v));
    else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) sink.put_u64(static_cast<uint64_t>(v));
    else if constexpr (std::is_floating_point_v<Clean>) sink.put_f64(v);
    else if constexpr (std::is_convertible_v<Clean, std::string_view>) {
        const std::string_view sv(v);
        if (env) put_env_string(sink, sv);
        else if (needs_ini_quotes(sv) || bare_config_kind(sv) != NodeKind::String) put_escaped_with_7f(sink, sv, "\\u007f");
        else sink.put_sv(sv);
    }
}

template <typename T>
void encode_ini_obj(ByteSink& sink, const T& raw_obj, std::string_view section) {
    const auto& obj = serde::detail::unwrap_rename(raw_obj);
    using Clean = std::remove_cvref_t<decltype(obj)>;
    if (!section.empty() && (reflect::is_string_map_v<Clean> || reflect::ReflectableAggregate<Clean>)) {
        if (sink.size() > 0) sink.put_char('\n');
        sink.put_char('['); sink.put_sv(section); sink.put_2chars(']', '\n');
    }
    if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, v] : obj) {
            if constexpr (!is_table_like<decltype(v)>()) {
                put_ini_key(sink, k); sink.put_raw(" = ", 3); encode_ini_scalar(sink, v); sink.put_char('\n');
            }
        }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto ic) {
            const auto& f = serde::detail::unwrap_all(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (!is_table_like<FC>() && !reflect::is_vector_v<FC>) {
                constexpr auto& ent = core::PreFormattedKeys<Clean, kIniKeySpec>::kEntries[decltype(ic)::value];
                auto emit_hdr = [&]() {
                    if constexpr (ent.len > 0) sink.put_raw(ent.bytes.data(), ent.len);
                    else { put_ini_key(sink, fn); sink.put_raw(" = ", 3); }
                };
                if constexpr (reflect::is_optional_v<FC>) {
                    if (f.has_value()) { emit_hdr(); encode_ini_scalar(sink, *f); sink.put_char('\n'); }
                } else {
                    emit_hdr(); encode_ini_scalar(sink, f); sink.put_char('\n');
                }
            }
        });
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto) {
            const auto& f = serde::detail::unwrap_rename(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            if constexpr (is_table_like<FC>()) {
                const std::string sub = section.empty() ? std::string(fn) : (std::string(section) + "." + std::string(fn));
                if constexpr (reflect::is_optional_v<FC>) { if (f.has_value()) encode_ini_obj(sink, *f, sub); }
                else encode_ini_obj(sink, f, sub);
            }
        });
    }
}

template <typename T>
void encode_env_obj(ByteSink& sink, const T& raw_obj) {
    const auto& obj = serde::detail::unwrap_rename(raw_obj);
    using Clean = std::remove_cvref_t<decltype(obj)>;
    if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, v] : obj) {
            put_env_key(sink, k); sink.put_char('='); encode_ini_scalar(sink, v, true); sink.put_char('\n');
        }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(obj, [&](std::string_view fn, const auto& raw_f, auto ic) {
            const auto& f = serde::detail::unwrap_all(raw_f);
            using FC = std::remove_cvref_t<decltype(f)>;
            constexpr auto& ent = core::PreFormattedKeys<Clean, kEnvKeySpec>::kEntries[decltype(ic)::value];
            auto emit_hdr = [&]() {
                if constexpr (ent.len > 0) sink.put_raw(ent.bytes.data(), ent.len);
                else { put_env_key(sink, fn); sink.put_char('='); }
            };
            if constexpr (reflect::is_optional_v<FC>) {
                if (f.has_value()) { emit_hdr(); encode_ini_scalar(sink, *f, true); sink.put_char('\n'); }
            } else if constexpr (!is_table_like<FC>() && !reflect::is_vector_v<FC>) {
                emit_hdr(); encode_ini_scalar(sink, f, true); sink.put_char('\n');
            }
        });
    }
}

inline void write_dom_scalar_cfg(ByteSink& sink, Node n, bool is_yaml, bool is_ini) {
    if (!n || n.is_null()) {
        if (is_yaml) sink.put_raw("null", 4);
        return;
    }
    switch (n.kind()) {
        case NodeKind::Bool:  sink.put_bool(n.as<bool>()); break;
        case NodeKind::Int:
        case NodeKind::Float:
        case NodeKind::Date:
        case NodeKind::Time:
        case NodeKind::LocalDateTime:
        case NodeKind::OffsetDateTime: sink.put_sv(n.text()); break;
        default: {
            const std::string_view sv = n.text();
            if (is_yaml) put_yaml_scalar(sink, sv);
            else if (is_ini) encode_ini_scalar(sink, sv);
            else put_toml_quoted(sink, sv);
            break;
        }
    }
}

inline void write_toml_value(ByteSink& sink, Node node) {
    if (!node.is_container()) { write_dom_scalar_cfg(sink, node, false, false); return; }
    const bool table = node.is_object() || node.is_element();
    sink.put_char(table ? '{' : '[');
    bool first = true;
    for (Node child : node.all_children()) {
        if (child.is_null()) continue;
        if (!first) sink.put_2chars(',', ' ');
        first = false;
        if (table) { sink.put_sv(toml_key(child.name())); sink.put_sv(" = "); }
        write_toml_value(sink, child);
    }
    sink.put_char(table ? '}' : ']');
}

inline void write_dom_toml(ByteSink& sink, Node obj, std::string prefix) {
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (c.is_object() || c.is_null()) continue;
        sink.put_sv(toml_key(c.name())); sink.put_sv(" = "); write_toml_value(sink, c); sink.put_char('\n');
    }
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (!c.is_object()) continue;
        const std::string sub = prefix.empty() ? toml_key(c.name()) : (prefix + "." + toml_key(c.name()));
        if (sink.size() > 0) sink.put_char('\n');
        sink.put_char('['); sink.put_sv(sub); sink.put_2chars(']', '\n');
        write_dom_toml(sink, c, sub);
    }
}

inline void write_dom_yaml_kv(ByteSink& sink, Node c, size_t indent, bool omit_leading_spaces);

inline void write_dom_yaml(ByteSink& sink, Node node, size_t indent) {
    if (!node.first_child()) {
        sink.put_spaces(indent);
        if (node.is_object() || node.is_element()) sink.put_sv("{}");
        else if (node.is_array()) sink.put_sv("[]");
        else write_dom_scalar_cfg(sink, node, true, false);
        sink.put_char('\n');
        return;
    }
    if (node.is_object() || node.is_element()) {
        for (Node child : node.all_children()) write_dom_yaml_kv(sink, child, indent, false);
        return;
    }
    if (node.is_array()) {
        for (Node child : node.all_children()) {
            sink.put_spaces(indent);
            sink.put_char('-');
            if (child.is_container() && child.first_child()) {
                sink.put_char('\n'); write_dom_yaml(sink, child, indent + 2);
            } else {
                sink.put_char(' '); write_dom_yaml(sink, child, 0);
            }
        }
    }
}

inline void write_dom_yaml_kv(ByteSink& sink, Node c, size_t indent, bool omit_leading_spaces) {
    if (!omit_leading_spaces) sink.put_spaces(indent);
    put_yaml_scalar(sink, c.name());
    if (c.is_null()) sink.put_raw(": null\n", 7);
    else if (c.is_container()) {
        if (!c.first_child()) sink.put_raw(c.is_array() ? ": []\n" : ": {}\n", 5);
        else { sink.put_2chars(':', '\n'); write_dom_yaml(sink, c, indent + 2u); }
    } else {
        sink.put_2chars(':', ' '); write_dom_scalar_cfg(sink, c, true, false); sink.put_char('\n');
    }
}

inline void write_dom_ini(ByteSink& sink, Node obj, std::string prefix) {
    if (!prefix.empty()) {
        if (sink.size() > 0) sink.put_char('\n');
        sink.put_char('['); sink.put_sv(prefix); sink.put_2chars(']', '\n');
    }
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (c.is_container() || c.is_null()) continue;
        put_ini_key(sink, c.name()); sink.put_raw(" = ", 3); write_dom_scalar_cfg(sink, c, false, true); sink.put_char('\n');
    }
    for (Node c = obj.first_child(); c; c = c.next_sibling()) {
        if (c.is_object()) {
            const std::string sub = prefix.empty() ? std::string(c.name()) : (prefix + "." + std::string(c.name()));
            write_dom_ini(sink, c, sub);
        }
    }
}

} // namespace flexser::detail::cfg


namespace flexser::core {

namespace line_detail {

[[nodiscard]] Result<void> build_ini_staging_tree(
    std::string_view sv, size_t bom_off, CoreStagingTree& tree, bool validate_utf8);
[[nodiscard]] Result<void> parse_ini_dom_compiled(
    Document& doc, std::string_view raw_input, bool validate_utf8);

template <typename Sink>
[[nodiscard]] FLEXSER_AINLINE bool dispatch_coerced_string(
    Sink& vsink, const dsl::StringToken& vtok, bool allow_ext_bool, Error& ve) {
    using VT = typename std::remove_cvref_t<Sink>::target_type;
    if constexpr (std::same_as<VT, bool>) {
        if (const auto b = num::parse_bool(vtok.bytes)) return vsink.on_bool(*b, vtok.offset, ve);
        if (allow_ext_bool) {
            const auto s = vtok.bytes;
            if (s == "yes" || s == "on" || s == "1") return vsink.on_bool(true, vtok.offset, ve);
            if (s == "no" || s == "off" || s == "0" || s.empty()) return vsink.on_bool(false, vtok.offset, ve);
        }
    } else if constexpr (std::is_arithmetic_v<VT> && !std::is_void_v<VT>) {
        return vsink.on_number(dsl::NumberToken{vtok.bytes, vtok.offset, NodeKind::Float}, ve);
    }
    return vsink.on_string(vtok, ve);
}

} // namespace line_detail

// 1. Flat Line Key-Value Engine (`.env`, `.properties`)
template <typename Spec>
struct FlatLineKvDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool kStripUtf8Bom = true;

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        size_t bad = 0;
        if (validate_utf8 && !utf8::validate(input, &bad)) {
            err = Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8"};
            return false;
        }
        return sink.enter_object(0u, bom, [&](auto& obj, Error& oe) -> bool {
            return Spec::scan_entries(input, bom, obj, oe);
        }, err);
    }
};

// 2. Sectioned Key-Value Engine (`gitconfig`, INI-family with reopened `[section]` merging)
template <typename Spec>
struct SectionKvDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        Error err{};
        if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (validate_utf8 && !utf8::validate(input)) {
            return Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8"};
        }
        TapeBuilder tb(doc, kFormat, input.data(), input.size(), (input.size() / 24u) + 32u);
        auto& scratch = CoreStagingTree::tls_scratch();
        CoreStagingTree tree(input, tb.arena(), scratch, NodeKind::Object);

        auto to_tok = [&](const dsl::StringToken& tok) -> StagingToken {
            if (tok.origin == dsl::StringOrigin::InputBorrowed && !tok.bytes.empty()) {
                return StagingToken{static_cast<uint32_t>(tok.bytes.data() - input.data()),
                                    static_cast<uint32_t>(tok.bytes.size()), false};
            }
            const uint32_t aoff = tree.arena().append(tok.bytes);
            return StagingToken{aoff, static_cast<uint32_t>(tok.bytes.size()), true};
        };

        size_t pos = 0;
        uint32_t cur_sec = 0u;
        std::string sbuf, kbuf, vbuf;
        while (pos < input.size()) {
            Spec::skip_trivia(input, pos);
            if (pos >= input.size()) break;
            if (input[pos] == '[') {
                dsl::StringToken stok{};
                if (!Spec::scan_section(input, pos, bom, sbuf, stok, err)) { scratch.trim_if_huge(); return err; }
                const auto tk = to_tok(stok);
                const auto pr = tree.probe_key(0u, tk);
                cur_sec = pr.child ? pr.child : tree.append_child(0u, tk, NodeKind::Object);
                continue;
            }
            if (cur_sec == 0u) {
                scratch.trim_if_huge();
                return Error{ErrorCode::InvalidSyntax, bom + pos, "key-value outside section"};
            }
            dsl::StringToken ktok{}, vtok{};
            bool bare_bool = false;
            if (!Spec::scan_kv(input, pos, bom, kbuf, vbuf, ktok, vtok, bare_bool, err)) { scratch.trim_if_huge(); return err; }
            NodeKind kind = NodeKind::String;
            if (bare_bool || vtok.bytes == "true" || vtok.bytes == "false") kind = NodeKind::Bool;
            else { int64_t iv = 0; if (num::parse_decimal_i64(vtok.bytes, iv)) kind = NodeKind::Int; }
            const auto tk = to_tok(ktok);
            const auto tv = to_tok(vtok);
            const auto pr = tree.probe_key(cur_sec, tk);
            const uint32_t nid = pr.child ? pr.child : tree.append_child(cur_sec, tk, kind);
            auto& node = tree.nodes()[nid];
            node.kind = kind; node.value = tv.offset; node.value_size = tv.size;
            if (tv.arena) node.flags |= StagingNode::ValueInArena;
            else node.flags &= static_cast<uint8_t>(~StagingNode::ValueInArena);
        }
        tree.emit_tape(tb, 0u);
        scratch.trim_if_huge();
        return {};
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (validate_utf8 && !utf8::validate(input)) {
            err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8"}; return false;
        }
        return sink.enter_object(0u, bom, [&](auto& root, Error& re) -> bool {
            size_t pos = 0;
            std::string sbuf, kbuf, vbuf;
            while (pos < input.size()) {
                Spec::skip_trivia(input, pos);
                if (pos >= input.size()) break;
                if (input[pos] != '[') { re = Error{ErrorCode::InvalidSyntax, bom + pos, "key-value outside section"}; return false; }
                dsl::StringToken stok{};
                if (!Spec::scan_section(input, pos, bom, sbuf, stok, re)) return false;
                if (!root.on_key(
                        stok,
                        [&](auto& ssink, Error& se) {
                            return ssink.template enter_object<true>(0u, stok.offset, [&](auto& sobj, Error& soe) {
                                while (pos < input.size()) {
                                    Spec::skip_trivia(input, pos);
                                    if (pos >= input.size() || input[pos] == '[') break;
                                    dsl::StringToken ktok{}, vtok{}; bool bare_bool = false;
                                    if (!Spec::scan_kv(input, pos, bom, kbuf, vbuf, ktok, vtok, bare_bool, soe)) return false;
                                    if (!sobj.on_key(ktok, [&](auto& vsink, Error& ve) {
                                            if (bare_bool) return vsink.on_bool(true, ktok.offset, ve);
                                            return line_detail::dispatch_coerced_string(vsink, vtok, true, ve);
                                        }, [](Error&) noexcept { return true; }, soe)) return false;
                                }
                                return true;
                            }, se);
                        },
                        [&](Error& se) {
                            while (pos < input.size()) {
                                Spec::skip_trivia(input, pos);
                                if (pos >= input.size() || input[pos] == '[') break;
                                dsl::StringToken ktok{}, vtok{}; bool bb = false;
                                if (!Spec::scan_kv(input, pos, bom, kbuf, vbuf, ktok, vtok, bb, se)) return false;
                            }
                            return true;
                        }, re)) return false;
            }
            return true;
        }, err);
    }
};

template <typename Spec>
struct SectionKvEmitter {
    static void write_dom(flexser::detail::ByteSink& s, Node root) {
        for (Node sec = root.first_child(); sec; sec = sec.next_sibling()) {
            Spec::put_section_header(s, sec.name());
            for (Node kv = sec.first_child(); kv; kv = kv.next_sibling()) {
                Spec::put_kv_prefix(s, kv.name());
                if (kv.is_bool() || kv.is_number()) s.put_sv(kv.text());
                else Spec::put_value(s, kv.text());
                s.put_char('\n');
            }
        }
    }

    template <typename SecT>
    static void write_section_fields(flexser::detail::ByteSink& s, const SecT& sec) {
        using Clean = std::remove_cvref_t<SecT>;
        if constexpr (reflect::ReflectableAggregate<Clean>) {
            reflect::for_each_field(sec, [&](std::string_view fn, const auto& f, auto) {
                const auto& uf = serde::detail::unwrap_all(f);
                using FC = std::remove_cvref_t<decltype(uf)>;
                if constexpr (reflect::is_optional_v<FC>) { if (!uf.has_value()) return; }
                Spec::put_kv_prefix(s, fn);
                const auto emit_leaf = [&](const auto& lv) {
                    using LC = std::remove_cvref_t<decltype(lv)>;
                    if constexpr (std::same_as<LC, bool>) s.put_bool(lv);
                    else if constexpr (std::is_integral_v<LC> && std::is_signed_v<LC>) s.put_i64(lv);
                    else if constexpr (std::is_integral_v<LC> && std::is_unsigned_v<LC>) s.put_u64(lv);
                    else if constexpr (std::is_floating_point_v<LC>) s.put_f64<num::FloatStyle::Shortest>(lv);
                    else if constexpr (std::is_convertible_v<LC, std::string_view>) Spec::put_value(s, std::string_view(lv));
                };
                if constexpr (reflect::is_optional_v<FC>) emit_leaf(*uf);
                else emit_leaf(uf);
                s.put_char('\n');
            });
        } else if constexpr (reflect::StringMapLike<Clean>) {
            for (const auto& [k, v] : sec) {
                Spec::put_kv_prefix(s, std::string_view(k));
                Spec::put_value(s, std::string_view(v));
                s.put_char('\n');
            }
        }
    }

    template <typename T>
    static void write_reflected(flexser::detail::ByteSink& sink, const T& val) {
        using Clean = std::remove_cvref_t<T>;
        if constexpr (reflect::ReflectableAggregate<Clean>) {
            reflect::for_each_field(val, [&](std::string_view sec_name, const auto& sec_val, auto) {
                Spec::put_section_header(sink, sec_name);
                write_section_fields(sink, serde::detail::unwrap_all(sec_val));
            });
        } else if constexpr (reflect::StringMapLike<Clean>) {
            for (const auto& [sec_name, sec_val] : val) {
                Spec::put_section_header(sink, std::string_view(sec_name));
                write_section_fields(sink, sec_val);
            }
        }
    }
};

// 3. Stanza Array Key-Value Engine (`deb822`, RFC 822 control stanzas)
template <typename Spec>
struct StanzaKvDialect {
    static constexpr Format kFormat = Spec::kFormat;
    static constexpr bool kStripUtf8Bom = true;

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink& sink, Error& err, bool validate_utf8 = true) {
        std::string_view input = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(input);
        if (validate_utf8 && !utf8::validate(input)) {
            err = Error{ErrorCode::InvalidUtf8, bom + utf8::valid_up_to(input), "invalid UTF-8"}; return false;
        }
        return sink.enter_array(0u, bom, [&](auto& arr, Error& ae) -> bool {
            const size_t n = input.size();
            size_t pos = 0;
            std::string val_scratch;
            auto is_blank = [](std::string_view ln) noexcept {
                for (char c : ln) { if (c != ' ' && c != '\t') return false; }
                return true;
            };
            auto peek_ln = [&](size_t at, std::string_view& out_ln, size_t& next_pos) noexcept -> bool {
                if (at >= n) return false;
                const size_t nl = simd::find_byte_fast(input.data() + at, n - at, '\n');
                std::string_view ln = input.substr(at, nl);
                if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1u);
                next_pos = (at + nl < n) ? (at + nl + 1u) : n;
                out_ln = ln;
                return true;
            };
            while (pos < n) {
                std::string_view ln; size_t next_pos = 0;
                const size_t line_off = bom + pos;
                if (!peek_ln(pos, ln, next_pos)) break;
                if ((!ln.empty() && ln[0] == Spec::kCommentChar) || is_blank(ln)) { pos = next_pos; continue; }
                if (ln[0] == ' ' || ln[0] == '\t') { ae = Error{ErrorCode::InvalidSyntax, line_off, "orphaned continuation line"}; return false; }
                if (!arr.next_element([&](auto& esink, Error& ee) {
                        return esink.enter_object(0u, line_off, [&](auto& obj, Error& oe) {
                            while (pos < n) {
                                std::string_view fln; size_t fnext = 0; const size_t foff = bom + pos;
                                if (!peek_ln(pos, fln, fnext)) break;
                                if (!fln.empty() && fln[0] == Spec::kCommentChar) { pos = fnext; continue; }
                                if (is_blank(fln)) { pos = fnext; break; }
                                if (fln[0] == ' ' || fln[0] == '\t') { oe = Error{ErrorCode::InvalidSyntax, foff, "orphaned continuation line"}; return false; }
                                pos = fnext;
                                const size_t sep = fln.find(Spec::kSepChar);
                                if (sep == std::string_view::npos || sep == 0u || !Spec::valid_field_name(fln.substr(0, sep))) {
                                    oe = Error{ErrorCode::InvalidSyntax, foff, "invalid stanza field header"}; return false;
                                }
                                const std::string_view fname = fln.substr(0, sep);
                                const std::string_view fval = num::trim_ascii(fln.substr(sep + 1u));
                                const size_t voff = fval.empty() ? (foff + sep + 1u) : (bom + static_cast<size_t>(fval.data() - input.data()));
                                bool folded = false;
                                while (pos < n) {
                                    std::string_view cln; size_t cnext = 0;
                                    if (!peek_ln(pos, cln, cnext)) break;
                                    if (!cln.empty() && cln[0] == Spec::kCommentChar) { pos = cnext; continue; }
                                    if (cln.empty() || is_blank(cln) || (cln[0] != ' ' && cln[0] != '\t')) break;
                                    if (!folded) { val_scratch.assign(fval); folded = true; }
                                    val_scratch.push_back('\n'); val_scratch.append(cln); pos = cnext;
                                }
                                const dsl::StringToken ktok{fname, dsl::StringOrigin::InputBorrowed, foff};
                                const dsl::StringToken vtok = folded
                                    ? dsl::StringToken{val_scratch, dsl::StringOrigin::ScratchUnescaped, voff}
                                    : dsl::StringToken{fval, dsl::StringOrigin::InputBorrowed, voff};
                                if (!obj.on_key(ktok, [&](auto& vsink, Error& ve) {
                                        return line_detail::dispatch_coerced_string(vsink, vtok, false, ve);
                                    }, [](Error&) noexcept { return true; }, oe)) return false;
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
struct StanzaKvEmitter {
    static void put_folded(flexser::detail::ByteSink& s, std::string_view v) {
        if (!v.empty() && v[0] != '\n') s.put_char(' ');
        size_t p = 0;
        while (p < v.size()) {
            const size_t nl = v.find('\n', p);
            if (nl == std::string_view::npos) { s.put_sv(v.substr(p)); break; }
            s.put_sv(v.substr(p, nl - p)); s.put_char('\n'); p = nl + 1u;
            if (p < v.size() && v[p] != ' ' && v[p] != '\t') s.put_char(' ');
        }
        s.put_char('\n');
    }
    static void write_stanza_dom(flexser::detail::ByteSink& s, Node stanza) {
        for (Node f = stanza.first_child(); f; f = f.next_sibling()) {
            s.put_sv(f.name()); s.put_char(Spec::kSepChar); put_folded(s, f.text());
        }
    }
    static void write_dom(flexser::detail::ByteSink& s, Node root) {
        if (root.is_object()) { write_stanza_dom(s, root); return; }
        bool first = true;
        for (Node st = root.first_child(); st; st = st.next_sibling()) {
            if (!first) s.put_char('\n');
            first = false; write_stanza_dom(s, st);
        }
    }
    template <reflect::ReflectableAggregate StanzaT>
    static void write_reflected_stanza(flexser::detail::ByteSink& s, const StanzaT& st) {
        reflect::for_each_field(st, [&](std::string_view fn, const auto& f, auto) {
            const auto& uf = serde::detail::unwrap_all(f);
            using Clean = std::remove_cvref_t<decltype(uf)>;
            if constexpr (reflect::is_optional_v<Clean>) { if (!uf.has_value()) return; }
            s.put_sv(fn); s.put_char(Spec::kSepChar);
            const auto emit_leaf = [&](const auto& lv) {
                using IC = std::remove_cvref_t<decltype(lv)>;
                if constexpr (std::same_as<IC, bool>) { s.put_char(' '); s.put_bool(lv); s.put_char('\n'); }
                else if constexpr (std::is_integral_v<IC> && std::is_signed_v<IC>) { s.put_char(' '); s.put_i64(lv); s.put_char('\n'); }
                else if constexpr (std::is_integral_v<IC> && std::is_unsigned_v<IC>) { s.put_char(' '); s.put_u64(lv); s.put_char('\n'); }
                else if constexpr (std::is_floating_point_v<IC>) { s.put_char(' '); s.put_f64<num::FloatStyle::Shortest>(lv); s.put_char('\n'); }
                else if constexpr (std::is_convertible_v<IC, std::string_view>) put_folded(s, std::string_view(lv));
            };
            if constexpr (reflect::is_optional_v<Clean>) emit_leaf(*uf);
            else emit_leaf(uf);
        });
    }
};

} // namespace flexser::core
