// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/byte_sink.hpp"
#include "../core/document.hpp"
#include "../core/numbers.hpp"
#include "../core/reflect.hpp"
#include "../core/serde.hpp"
#include "../core/simd_scan.hpp"
#include "../core/struct_writer.hpp"
#include "cfg_common.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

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
