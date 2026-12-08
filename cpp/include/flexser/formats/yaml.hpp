// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/facade.hpp"
#include "../core/yaml_engine.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::yaml {

namespace detail {

[[nodiscard]] inline bool needs_yaml_quotes(std::string_view text) noexcept {
    if (text.empty() || text == "<<" || text == "null" || text == "Null" || text == "NULL" ||
        text == "true" || text == "True" || text == "TRUE" ||
        text == "false" || text == "False" || text == "FALSE") return true;
    if (static_cast<uint8_t>(text.front()) <= 0x20 || static_cast<uint8_t>(text.back()) <= 0x20 ||
        std::string_view(R"yaml(!&*{}[],#|>@`%:"'?-+~.0123456789)yaml").find(text.front()) != std::string_view::npos)
        return true;
    for (char c : text) {
        const auto b = static_cast<uint8_t>(c);
        if (b < 0x20 || b == 0x7f || c == ':' || c == '#' || c == '"' || c == '\'' || c == '\n' || c == '\r') return true;
    }
    return false;
}

inline void put_yaml_scalar(flexser::detail::ByteSink& sink, std::string_view text) {
    if (!needs_yaml_quotes(text)) { sink.put_sv(text); return; }
    flexser::detail::cfg::put_escaped_with_7f(sink, text, "\\x7f");
}

template <typename T>
void encode_yaml_value(flexser::detail::ByteSink& sink, const T& raw_v, size_t indent);

template <typename F>
void emit_yaml_kv(flexser::detail::ByteSink& sink, std::string_view fname, const F& raw_f, size_t indent, bool& first_in_seq, bool in_seq) {
    const auto& f = serde::detail::unwrap_all(raw_f);
    using FC = std::remove_cvref_t<decltype(f)>;
    if constexpr (reflect::is_optional_v<FC>) {
        if (f.has_value()) { emit_yaml_kv(sink, fname, *f, indent, first_in_seq, in_seq); return; }
        if (!in_seq || !first_in_seq) sink.put_spaces(indent);
        first_in_seq = false;
        put_yaml_scalar(sink, fname);
        sink.put_raw(": null\n", 7);
    } else {
        if (!in_seq || !first_in_seq) sink.put_spaces(indent);
        first_in_seq = false;
        put_yaml_scalar(sink, fname);
        if constexpr (reflect::ReflectableAggregate<FC> || reflect::is_string_map_v<FC>) {
            sink.put_2chars(':', '\n'); encode_yaml_value(sink, f, indent + 2u);
        } else if constexpr (reflect::is_vector_v<FC>) {
            if (f.empty()) sink.put_raw(": []\n", 5);
            else { sink.put_2chars(':', '\n'); encode_yaml_value(sink, f, indent + 2u); }
        } else {
            sink.put_2chars(':', ' '); encode_yaml_value(sink, f, indent); sink.put_char('\n');
        }
    }
}

template <typename T>
void encode_yaml_value(flexser::detail::ByteSink& sink, const T& raw_v, size_t indent) {
    const auto& v = serde::detail::unwrap_all(raw_v);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (reflect::is_optional_v<Clean>) {
        if (v.has_value()) encode_yaml_value(sink, *v, indent);
        else sink.put_raw("null", 4);
    } else if constexpr (std::is_floating_point_v<Clean>) {
        if (std::isnan(v)) sink.put_sv(".nan");
        else if (std::isinf(v)) sink.put_sv(v < 0 ? "-.inf" : ".inf");
        else sink.put_f64(v);
    } else if constexpr (std::is_arithmetic_v<Clean> || std::is_convertible_v<Clean, std::string_view>) {
        sink.put_scalar_or_str(v, [&](std::string_view sv) { put_yaml_scalar(sink, sv); });
    } else if constexpr (reflect::is_vector_v<Clean>) {
        if (v.empty()) { sink.put_sv("[]"); return; }
        using ElemT = typename Clean::value_type;
        for (const auto& item : v) {
            sink.put_spaces(indent);
            sink.put_2chars('-', ' ');
            if constexpr (reflect::ReflectableAggregate<ElemT>) {
                bool first = true;
                reflect::for_each_field(item, [&](std::string_view fn, const auto& f, auto) {
                    emit_yaml_kv(sink, fn, f, indent + 2u, first, true);
                });
            } else if constexpr (reflect::is_vector_v<ElemT> || reflect::is_string_map_v<ElemT>) {
                sink.put_char('\n'); encode_yaml_value(sink, item, indent + 2u);
            } else {
                encode_yaml_value(sink, static_cast<const ElemT&>(item), indent + 2u); sink.put_char('\n');
            }
        }
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        for (const auto& [k, val] : v) { bool first = false; emit_yaml_kv(sink, k, val, indent, first, false); }
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        reflect::for_each_field(v, [&](std::string_view fn, const auto& f, auto) {
            bool first = false;
            emit_yaml_kv(sink, fn, f, indent, first, false);
        });
    }
}

template <typename T>
void encode_yaml_doc(flexser::detail::ByteSink& sink, const T& val) {
    encode_yaml_value(sink, val, 0u);
}

} // namespace detail

using YamlDialect = core::YamlCoreDialect;

FLEXSER_DEFINE_DIALECT_API_OPTS(YamlDialect, bool, true)
FLEXSER_DEFINE_CUSTOM_WRITER_API(core::yaml_core::write_yaml_dom_core, detail::encode_yaml_doc)

} // namespace flexser::yaml
