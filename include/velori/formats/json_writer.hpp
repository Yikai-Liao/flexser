// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json_writer.hpp — Single-Reservation Register-Cursor JSON Serializer
// ----------------------------------------------------------------------------
// For flat/leaf structs (`Job`, `EndpointCfg`, etc.), computes an exact upper
// bound on wire bytes in registers, calls `sink.ensure(bound)` ONCE per struct,
// and emits `{`, pre-quoted field keys, numbers, booleans, and unescaped strings
// via a single register `char* __restrict` cursor!
// ============================================================================

#include "../core/byte_sink.hpp"
#include "../core/document.hpp"
#include "../core/reflect.hpp"
#include "../core/serde.hpp"
#include "../core/struct_writer.hpp"

#include <cstddef>
#include <cstring>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace velori::json::detail {

inline constexpr core::KeyFrameSpec kJsonKeyFrameSpec{",", ":", '"', nullptr};

template <reflect::ReflectableAggregate T>
using PreQuotedJsonKeys = core::PreFormattedKeys<T, kJsonKeyFrameSpec>;

template <typename T>
void write_json_val(velori::detail::ByteSink& sink, const T& raw_val);

// Checks whether a field type is a flat scalar/string (no nested containers or optionals)
// so the entire struct can be emitted into a single pre-reserved `char* __restrict` buffer!
template <typename F>
consteval bool is_flat_fast_json_field() noexcept {
    using Clean = std::remove_cvref_t<decltype(serde::detail::unwrap_all(std::declval<const F&>()))>;
    return std::is_same_v<Clean, bool> ||
           std::is_integral_v<Clean> ||
           std::is_floating_point_v<Clean> ||
           std::is_convertible_v<Clean, std::string_view>;
}

template <reflect::ReflectableAggregate StructT>
consteval bool is_flat_fast_json_struct() noexcept {
    constexpr size_t N = reflect::field_count_v<StructT>;
    if constexpr (N == 0 || N > 24) return false;
    using Keys = PreQuotedJsonKeys<StructT>;
    for (size_t i = 0; i < N; ++i) {
        if (Keys::kEntries[i].len == 0) return false;
    }
    using Tup = typename reflect::CompileTimeKeyMap<StructT>::TupleT;
    return []<size_t... Is>(std::index_sequence<Is...>) consteval {
        return (is_flat_fast_json_field<std::tuple_element_t<Is, Tup>>() && ...);
    }(std::make_index_sequence<N>{});
}

template <typename F>
VELORI_AINLINE size_t fast_field_max_bytes(const F& raw_f) noexcept {
    const auto& v = serde::detail::unwrap_all(raw_f);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (std::is_same_v<Clean, bool>) return 5u;
    else if constexpr (std::is_integral_v<Clean>) return 24u;
    else if constexpr (std::is_floating_point_v<Clean>) return 36u;
    else return std::string_view(v).size() + 4u;
}

// Writes a flat field directly to `p`; returns `false` ONLY if a string contained an escape char (`<0.1%`),
// in which case `sink` handles the remaining string escape and resumes `p`!
template <typename F>
VELORI_AINLINE void write_flat_field_unchecked(
    velori::detail::ByteSink& sink, char*& __restrict p, const F& raw_f) {
    const auto& v = serde::detail::unwrap_all(raw_f);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (std::is_same_v<Clean, bool>) {
        if (v) { std::memcpy(p, "true", 4); p += 4; }
        else   { std::memcpy(p, "false", 5); p += 5; }
    } else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
        p = num::write_i64_radix100(p, static_cast<int64_t>(v));
    } else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
        p = num::write_u64_radix100(p, static_cast<uint64_t>(v));
    } else if constexpr (std::is_floating_point_v<Clean>) {
        p = num::format_f64_into<num::FloatStyle::Shortest>(p, p + 36, v);
    } else {
        const std::string_view sv(v);
        *p++ = '"';
        const size_t hit = simd::scan_escaped_prefix<true, 0x20u, uint8_t('"'), uint8_t('\\')>(
            sv.data(), sv.size(), p);
        p += hit;
        if (hit == sv.size()) [[likely]] {
            *p++ = '"';
        } else {
            sink.set_raw_cursor(p);
            sink.put_backslash_escaped(sv.substr(hit));
            sink.put_char('"');
            p = sink.raw_cursor();
        }
    }
}

template <size_t Len>
VELORI_AINLINE void copy_compile_time_literal(char*& __restrict p, const char* lit) noexcept {
    if constexpr (Len <= 8u) {
        std::memcpy(p, lit, 8u);
    } else if constexpr (Len <= 16u) {
        std::memcpy(p, lit, 8u);
        std::memcpy(p + Len - 8u, lit + Len - 8u, 8u);
    } else {
        std::memcpy(p, lit, Len);
    }
    p += Len;
}

template <typename StructClean, size_t Idx, typename F>
VELORI_AINLINE void write_json_struct_field(
    velori::detail::ByteSink& sink, bool& first, std::string_view fname, const F& raw_field) {
    const auto& field = serde::detail::unwrap_rename(raw_field);
    using Clean = std::remove_cvref_t<decltype(field)>;
    if constexpr (reflect::is_optional_v<Clean>) {
        if (!field.has_value()) return;
        write_json_struct_field<StructClean, Idx>(sink, first, fname, *field);
    } else if constexpr (reflect::is_attr_v<Clean> || reflect::is_text_v<Clean>) {
        write_json_struct_field<StructClean, Idx>(sink, first, fname, field.get());
    } else {
        constexpr auto& ent = PreQuotedJsonKeys<StructClean>::kEntries[Idx];
        if constexpr (ent.len > 0) {
            if (first) {
                first = false;
                sink.put_raw(ent.bytes.data() + 1, ent.len - 1u);
            } else {
                sink.put_raw(ent.bytes.data(), ent.len);
            }
        } else {
            if (!first) sink.put_char(',');
            first = false;
            sink.put_double_quoted(fname);
            sink.put_char(':');
        }
        write_json_val(sink, field);
    }
}

template <typename T>
void write_json_val(velori::detail::ByteSink& sink, const T& raw_val) {
    const auto& val = serde::detail::unwrap_rename(raw_val);
    using Clean = std::remove_cvref_t<decltype(val)>;
    if constexpr (reflect::is_attr_v<Clean> || reflect::is_text_v<Clean>) {
        write_json_val(sink, val.get());
    } else if constexpr (reflect::is_optional_v<Clean>) {
        if (val.has_value()) write_json_val(sink, *val);
        else sink.put_raw("null", 4);
    } else if constexpr (std::is_same_v<Clean, bool>) {
        sink.put_bool(val);
    } else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
        sink.put_i64(static_cast<int64_t>(val));
    } else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
        sink.put_u64(static_cast<uint64_t>(val));
    } else if constexpr (std::is_floating_point_v<Clean>) {
        sink.put_f64<num::FloatStyle::Shortest>(val);
    } else if constexpr (std::is_convertible_v<Clean, std::string_view>) {
        sink.put_double_quoted(std::string_view(val));
    } else if constexpr (reflect::is_vector_v<Clean>) {
        sink.put_char('[');
        bool first = true;
        for (const typename Clean::value_type& item : val) {
            if (!first) sink.put_char(',');
            first = false;
            write_json_val(sink, item);
        }
        sink.put_char(']');
    } else if constexpr (reflect::is_string_map_v<Clean>) {
        sink.put_char('{');
        bool first = true;
        for (const auto& [k, v] : val) {
            if (!first) sink.put_char(',');
            first = false;
            sink.put_double_quoted(k);
            sink.put_char(':');
            write_json_val(sink, v);
        }
        sink.put_char('}');
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        if constexpr (is_flat_fast_json_struct<Clean>()) {
            constexpr size_t N = reflect::field_count_v<Clean>;
            using Keys = PreQuotedJsonKeys<Clean>;
            const auto refs = reflect::detail::tie_fields<N>(val);
            const size_t bound = [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
                return Keys::kTotalLiteralBytes + 4u + (fast_field_max_bytes(std::get<Is>(refs)) + ...);
            }(std::make_index_sequence<N>{});
            sink.ensure(bound);
            char* __restrict p = sink.raw_cursor();
            *p++ = '{';
            [&]<size_t... Is>(std::index_sequence<Is...>) __attribute__((always_inline)) {
                auto emit_one = [&]<size_t I>() __attribute__((always_inline)) {
                    constexpr auto& ent = Keys::kEntries[I];
                    if constexpr (I == 0) {
                        copy_compile_time_literal<ent.len - 1u>(p, ent.bytes.data() + 1);
                    } else {
                        copy_compile_time_literal<ent.len>(p, ent.bytes.data());
                    }
                    // If a prior field had escapes and grew `sink`, ensure `bound` still holds!
                    write_flat_field_unchecked(sink, p, std::get<I>(refs));
                    if (I + 1u < N) {
                        sink.set_raw_cursor(p);
                        sink.ensure(bound);
                        p = sink.raw_cursor();
                    }
                };
                (emit_one.template operator()<Is>(), ...);
            }(std::make_index_sequence<N>{});
            *p++ = '}';
            sink.set_raw_cursor(p);
        } else {
            sink.put_char('{');
            bool first = true;
            reflect::for_each_field(val, [&](std::string_view fn, const auto& f, auto idx_tag) {
                write_json_struct_field<Clean, decltype(idx_tag)::value>(sink, first, fn, f);
            });
            sink.put_char('}');
        }
    }
}

inline void write_dom_node_json(velori::detail::ByteSink& sink, Node n) {
    if (!n || n.is_null()) { sink.put_raw("null", 4); return; }
    switch (n.kind()) {
        case NodeKind::Bool:   sink.put_bool(n.as<bool>()); break;
        case NodeKind::Int:
            if (n.format() == Format::Json) sink.put_sv(n.text());
            else if (const auto value = n.try_as<int64_t>()) sink.put_i64(*value);
            else if (const auto value = n.try_as<uint64_t>()) sink.put_u64(*value);
            else sink.put_sv("null");
            break;
        case NodeKind::Float:
            if (n.format() == Format::Json) sink.put_sv(n.text());
            else if (const auto value = n.try_as<double>()) sink.put_f64<num::FloatStyle::Shortest>(*value);
            else sink.put_sv("null");
            break;
        case NodeKind::Date:
        case NodeKind::Time:
        case NodeKind::LocalDateTime:
        case NodeKind::OffsetDateTime:
        case NodeKind::String:
        case NodeKind::Text:
        case NodeKind::CData:  sink.put_double_quoted(n.text()); break;
        case NodeKind::Array: {
            sink.put_char('[');
            bool first = true;
            for (Node c = n.first_child(); c; c = c.next_sibling()) {
                if (!first) sink.put_char(',');
                first = false;
                write_dom_node_json(sink, c);
            }
            sink.put_char(']');
            break;
        }
        case NodeKind::Object:
        case NodeKind::Element: {
            sink.put_char('{');
            bool first = true;
            if (n.has_attrs()) {
                for (Attribute a : n.attributes()) {
                    if (!first) sink.put_char(',');
                    first = false;
                    sink.put_double_quoted(a.name());
                    sink.put_char(':');
                    sink.put_double_quoted(a.value());
                }
            }
            for (Node c = n.first_child(); c; c = c.next_sibling()) {
                if (n.is_element() && c.name().empty()) continue;
                if (!first) sink.put_char(',');
                first = false;
                sink.put_double_quoted(c.name());
                sink.put_char(':');
                write_dom_node_json(sink, c);
            }
            sink.put_char('}');
            break;
        }
        default:
            sink.put_raw("null", 4);
            break;
    }
}

} // namespace velori::json::detail
