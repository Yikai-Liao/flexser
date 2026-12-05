// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// Flexser: Compiled C++20 + Private Highway Multi-Dialect & Columnar Serde Engine
// ----------------------------------------------------------------------------
// Portable across macOS, Windows, and Linux on x86_64/x86, ARM64/ARMv7 (NEON/SVE),
// RISC-V (`RV64GC` Scalar & `RV64GCV` RVV 1.0), and WebAssembly.
//
// Architecture Highlights:
//   - Zero `<hwy/highway.h>` leakage in public headers (`libflexser` STATIC core)
//   - Lexy-inspired `flexser::dialect` + `ScopedValueSink` polymorphic bindings
//   - Text & Config Dialects : XML 1.0 (+XPath), RFC 8259 JSON, TOML 1.0,
//                              YAML 1.2.2, INI, `.env`, BEP-0003 Bencode
//   - Binary Row Dialect     : Zero-Copy MessagePack (`msgpack.hpp`)
//   - Columnar Binary Bridge : Zero-Dependency Apache Arrow C Data Interface
//                              (`ArrowSchema` + `ArrowArray`, `arrow.hpp`)
// ============================================================================

#include "core/arena.hpp"
#include "core/attribute.hpp"
#include "core/byte_sink.hpp"
#include "core/dialect.hpp"
#include "core/document.hpp"
#include "core/dsl.hpp"
#include "core/escape.hpp"
#include "core/macros.hpp"
#include "core/numbers.hpp"
#include "core/reflect.hpp"
#include "core/result.hpp"
#include "core/serde.hpp"
#include "core/simd_scan.hpp"
#include "core/small_stack.hpp"
#include "core/staging.hpp"
#include "core/struct_writer.hpp"
#include "core/tape.hpp"
#include "core/utf8_dfa.hpp"

#include "xml/parser.hpp"
#include "xml/stream.hpp"
#include "xml/writer.hpp"
#include "xml/xpath.hpp"

#include "formats/arrow.hpp"
#include "formats/bencode.hpp"
#include "formats/env.hpp"
#include "formats/ini.hpp"
#include "formats/toml.hpp"
#include "formats/yaml.hpp"
#include "formats/csv.hpp"
#include "formats/deb822.hpp"
#include "formats/gitconfig.hpp"
#include "formats/hjson.hpp"
#include "formats/json.hpp"
#include "formats/json5.hpp"
#include "formats/msgpack.hpp"
#include "formats/properties.hpp"

namespace flexser {

[[nodiscard]] inline const char* simd_target() noexcept {
    return simd::target_name();
}

[[nodiscard]] inline Format detect_format(std::string_view src) noexcept {
    (void)detail::strip_utf8_bom(src);
    size_t pos = 0;
    while (pos < src.size()) {
        while (pos < src.size() && static_cast<uint8_t>(src[pos]) <= 0x20u) ++pos;
        if (pos >= src.size()) return Format::Json;
        if (src[pos] == '#' || src[pos] == ';') {
            const size_t nl = src.find('\n', pos);
            if (nl == std::string_view::npos) return Format::Toml;
            pos = nl + 1u;
            continue;
        }
        break;
    }
    const std::string_view trimmed = num::trim_ascii(src.substr(pos));
    if (trimmed.empty()) return Format::Json;
    if (trimmed.front() == '<') return Format::Xml;
    if (trimmed.front() == '{') return Format::Json;
    if (trimmed.front() == '[') {
        const size_t nl = trimmed.find('\n');
        const std::string_view first_line = num::trim_ascii(trimmed.substr(0, nl));
        return (first_line.ends_with(']') && first_line.find(',') == std::string_view::npos &&
                nl != std::string_view::npos)
                   ? Format::Toml
                   : Format::Json;
    }
    const size_t nl = trimmed.find('\n');
    const std::string_view first_line = trimmed.substr(0, nl);
    if (first_line == "---" || first_line.starts_with("%YAML") || first_line.starts_with("%TAG")) return Format::Yaml;
    return (first_line.find('=') != std::string_view::npos) ? Format::Toml : Format::Yaml;
}

namespace detail {

[[nodiscard]] inline Result<void> parse_document(Document& doc, std::string_view src, Format fmt) {
    if (fmt == Format::Auto) fmt = detect_format(src);
    switch (fmt) {
        case Format::Xml:     return xml::Parser{}.parse_into(doc, src);
        case Format::Json:    return json::parse_into(doc, src);
        case Format::Toml:    return toml::parse_into(doc, src);
        case Format::Yaml:    return yaml::parse_into(doc, src);
        case Format::Ini:     return ini::parse_into(doc, src);
        case Format::Env:     return env::parse_into(doc, src);
        case Format::Bencode: return bencode::parse_into(doc, src);
        case Format::MsgPack:    return msgpack::parse_into(doc, src);
        case Format::Json5:      return json5::parse_into(doc, src);
        case Format::Hjson:      return hjson::parse_into(doc, src);
        case Format::Csv:        return csv::parse_into(doc, src);
        case Format::Properties: return properties::parse_into(doc, src);
        case Format::GitConfig:  return gitconfig::parse_into(doc, src);
        case Format::Deb822:     return deb822::parse_into(doc, src);
        default: return Error{ErrorCode::InvalidSyntax, 0, "unsupported format"};
    }
}

template <typename T>
[[nodiscard]] Result<T> read_direct_any(std::string_view src, Format fmt, bool forbid_views) {
    if (fmt == Format::Auto) fmt = detect_format(src);
    switch (fmt) {
        case Format::Xml:     return xml::read_direct<T>(src, {}, forbid_views);
        case Format::Json:    return json::read_direct<T>(src, {}, forbid_views);
        case Format::Toml:    return toml::read_direct<T>(src, true, forbid_views);
        case Format::Yaml:    return yaml::read_direct<T>(src, true, forbid_views);
        case Format::Ini:     return ini::read_direct<T>(src, true, forbid_views);
        case Format::Env:     return env::read_direct<T>(src, true, forbid_views);
        case Format::Bencode: return bencode::read_direct<T>(src, forbid_views);
        case Format::MsgPack:    return msgpack::read_direct<T>(src, forbid_views);
        case Format::Json5:      return json5::read_direct<T>(src, {}, forbid_views);
        case Format::Hjson:      return hjson::read_direct<T>(src, {}, forbid_views);
        case Format::Csv:        return csv::read_direct<T>(src, {}, forbid_views);
        case Format::Properties: return properties::read_direct<T>(src, true, forbid_views);
        case Format::GitConfig:  return gitconfig::read_direct<T>(src, true, forbid_views);
        case Format::Deb822:     return deb822::read_direct<T>(src, true, forbid_views);
        default: return Error{ErrorCode::InvalidSyntax, 0, "unsupported format"};
    }
}

} // namespace detail

[[nodiscard]] inline Result<Document> parse(std::string_view src, Format fmt = Format::Auto) {
    Document doc;
    auto result = detail::parse_document(doc, src, fmt);
    if (!result) return result.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& src, Format fmt = Format::Auto) {
    return detail::parse_owned_with(std::forward<S>(src), [&](Document& doc, std::string_view input) {
        return detail::parse_document(doc, input, fmt);
    });
}

template <typename T>
[[nodiscard]] Result<T> from_doc(const Document& doc) {
    return serde::from_document<T>(doc);
}

template <typename T>
[[nodiscard]] Result<T> from_doc(const Document&& doc) {
    return serde::from_document<T>(std::move(doc));
}

template <typename T>
[[nodiscard]] Result<T> from_node(Node node) {
    return serde::from_node<T>(node);
}

// ============================================================================
// Unified Direct Deserialization Across Text, Binary & Columnar Formats
// ============================================================================

template <typename T>
[[nodiscard]] Result<T> from_xml(std::string_view src, xml::ParseOptions opts = {}) {
    return xml::read_direct<T>(src, opts, false);
}

template <typename T>
[[nodiscard]] Result<void> from_xml_into(std::string_view src, T& out, xml::ParseOptions opts = {}) {
    return xml::read_direct_into<T>(src, out, opts);
}

template <typename T>
[[nodiscard]] Result<T> from_json(std::string_view src, json::ParseOptions opts = {}) {
    return json::read_direct<T>(src, opts, false);
}

template <typename T>
[[nodiscard]] Result<void> from_json_into(std::string_view src, T& out, json::ParseOptions opts = {}) {
    return json::read_direct_into<T>(src, out, opts, false);
}

template <typename T>
[[nodiscard]] Result<T> from_toml(std::string_view src, bool validate_utf8 = true) {
    return toml::read_direct<T>(src, validate_utf8, false);
}

template <typename T>
[[nodiscard]] Result<void> from_toml_into(std::string_view src, T& out, bool validate_utf8 = true) {
    return toml::read_direct_into<T>(src, out, validate_utf8, false);
}

template <typename T>
[[nodiscard]] Result<T> from_yaml(std::string_view src, bool validate_utf8 = true) {
    return yaml::read_direct<T>(src, validate_utf8, false);
}

template <typename T>
[[nodiscard]] Result<void> from_yaml_into(std::string_view src, T& out, bool validate_utf8 = true) {
    return yaml::read_direct_into<T>(src, out, validate_utf8, false);
}

template <typename T>
[[nodiscard]] Result<T> from_ini(std::string_view src, bool validate_utf8 = true) {
    return ini::read_direct<T>(src, validate_utf8, false);
}

template <typename T>
[[nodiscard]] Result<void> from_ini_into(std::string_view src, T& out, bool validate_utf8 = true) {
    return ini::read_direct_into<T>(src, out, validate_utf8, false);
}

template <typename T>
[[nodiscard]] Result<T> from_env(std::string_view src, bool validate_utf8 = true) {
    return env::read_direct<T>(src, validate_utf8, false);
}

template <typename T>
[[nodiscard]] Result<void> from_env_into(std::string_view src, T& out, bool validate_utf8 = true) {
    return env::read_direct_into<T>(src, out, validate_utf8, false);
}

template <typename T>
[[nodiscard]] Result<T> from_bencode(std::string_view src) {
    return bencode::read_direct<T>(src, false);
}

template <typename T>
[[nodiscard]] Result<void> from_bencode_into(std::string_view src, T& out) {
    return bencode::read_direct_into<T>(src, out, false);
}

template <typename T>
[[nodiscard]] Result<T> from_msgpack(std::string_view src) {
    return msgpack::read_direct<T>(src, false);
}

template <typename T>
[[nodiscard]] Result<T> from_msgpack(std::span<const std::byte> src) {
    return msgpack::read_direct<T>(src, false);
}

template <typename T>
[[nodiscard]] Result<void> from_msgpack_into(std::string_view src, T& out) {
    return msgpack::read_direct_into<T>(src, out, false);
}

template <typename T>
[[nodiscard]] Result<void> from_msgpack_into(std::span<const std::byte> src, T& out) {
    return msgpack::read_direct_into<T>(src, out, false);
}

template <typename T>
[[nodiscard]] Result<T> from_str(std::string_view src, Format fmt = Format::Auto) {
    return detail::read_direct_any<T>(src, fmt, false);
}

// Rvalue `std::string&&` overloads (`forbid_views = true`)
template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_str(S&& src, Format fmt = Format::Auto) {
    return detail::read_direct_any<T>(std::string_view(src), fmt, true);
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_json(S&& src, json::ParseOptions opts = {}) {
    return json::read_direct<T>(std::string_view(src), opts, true);
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_xml(S&& src, xml::ParseOptions opts = {}) {
    return xml::read_direct<T>(std::string_view(src), opts, true);
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_toml(S&& src, bool validate_utf8 = true) {
    return toml::read_direct<T>(std::string_view(src), validate_utf8, true);
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_yaml(S&& src, bool validate_utf8 = true) {
    return yaml::read_direct<T>(std::string_view(src), validate_utf8, true);
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_ini(S&& src, bool validate_utf8 = true) {
    return ini::read_direct<T>(std::string_view(src), validate_utf8, true);
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_env(S&& src, bool validate_utf8 = true) {
    return env::read_direct<T>(std::string_view(src), validate_utf8, true);
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_bencode(S&& src) {
    return bencode::read_direct<T>(std::string_view(src), true);
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_msgpack(S&& src) {
    return msgpack::read_direct<T>(std::string_view(src), true);
}

// ============================================================================
// Unified Serialization & Apache Arrow Columnar Bridge
// ============================================================================

template <typename T>
[[nodiscard]] std::string to_xml(const T& val, std::string_view root_tag = "root") {
    return xml::to_string(val, root_tag);
}

template <typename T>
[[nodiscard]] std::string to_json(const T& val) {
    return json::to_string(val);
}

template <typename T>
void to_json_into(const T& val, std::string& out) {
    json::to_string_into(val, out);
}

template <typename T>
[[nodiscard]] std::string to_toml(const T& val) {
    return toml::to_string(val);
}

template <typename T>
[[nodiscard]] std::string to_yaml(const T& val) {
    return yaml::to_string(val);
}

template <typename T>
[[nodiscard]] std::string to_ini(const T& val) {
    return ini::to_string(val);
}

template <typename T>
[[nodiscard]] std::string to_env(const T& val) {
    return env::to_string(val);
}

template <typename T>
[[nodiscard]] std::string to_bencode(const T& val) {
    return bencode::to_string(val);
}

template <typename T>
void to_bencode_into(const T& val, std::string& out) {
    bencode::to_string_into(val, out);
}

template <typename T>
[[nodiscard]] std::string to_msgpack(const T& val) {
    return msgpack::to_bytes(val);
}

template <typename T>
void to_msgpack_into(const T& val, std::string& out) {
    msgpack::to_bytes_into(val, out);
}

template <reflect::ReflectableAggregate StructT>
[[nodiscard]] arrow::RecordBatch<StructT> to_arrow(std::span<const StructT> rows) {
    return arrow::RecordBatch<StructT>::from_rows(rows);
}

template <reflect::ReflectableAggregate StructT>
[[nodiscard]] arrow::RecordBatch<StructT> to_arrow(const std::vector<StructT>& rows) {
    return arrow::RecordBatch<StructT>::from_rows(std::span<const StructT>(rows));
}

template <reflect::ReflectableAggregate StructT>
void to_arrow(std::span<const StructT> rows, ArrowSchema* out_schema, ArrowArray* out_array) {
    arrow::to_c_batch<StructT>(rows, out_schema, out_array);
}

template <reflect::ReflectableAggregate StructT>
void to_arrow(const std::vector<StructT>& rows, ArrowSchema* out_schema, ArrowArray* out_array) {
    arrow::to_c_batch<StructT>(std::span<const StructT>(rows), out_schema, out_array);
}

template <reflect::ReflectableAggregate StructT>
[[nodiscard]] Result<std::vector<StructT>> from_arrow(const ArrowSchema& schema, const ArrowArray& array) {
    return arrow::from_c_batch<StructT>(schema, array);
}

template <reflect::ReflectableAggregate StructT>
[[nodiscard]] Result<void> from_arrow_into(
    const ArrowSchema& schema, const ArrowArray& array, std::vector<StructT>& out) {
    return arrow::from_c_batch_into<StructT>(schema, array, out);
}


template <typename T>
[[nodiscard]] Result<T> from_json5(std::string_view src, json5::ParseOptions opts = {}) {
    return json5::read_direct<T>(src, opts, false);
}
template <typename T>
[[nodiscard]] Result<void> from_json5_into(std::string_view src, T& out, json5::ParseOptions opts = {}) {
    return json5::read_direct_into<T>(src, out, opts, false);
}
template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_json5(S&& src, json5::ParseOptions opts = {}) {
    return json5::read_direct<T>(std::string_view(src), opts, true);
}
template <typename T>
[[nodiscard]] std::string to_json5(const T& val) { return json5::to_string(val); }

template <typename T>
[[nodiscard]] Result<T> from_hjson(std::string_view src, hjson::ParseOptions opts = {}) {
    return hjson::read_direct<T>(src, opts, false);
}
template <typename T>
[[nodiscard]] Result<void> from_hjson_into(std::string_view src, T& out, hjson::ParseOptions opts = {}) {
    return hjson::read_direct_into<T>(src, out, opts, false);
}
template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_hjson(S&& src, hjson::ParseOptions opts = {}) {
    return hjson::read_direct<T>(std::string_view(src), opts, true);
}
template <typename T>
[[nodiscard]] std::string to_hjson(const T& val) { return hjson::to_string(val); }

template <typename T>
[[nodiscard]] Result<T> from_csv(std::string_view src, csv::ParseOptions opts = {}) {
    return csv::read_direct<T>(src, opts, false);
}
template <typename T>
[[nodiscard]] Result<void> from_csv_into(std::string_view src, T& out, csv::ParseOptions opts = {}) {
    return csv::read_direct_into<T>(src, out, opts, false);
}
template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_csv(S&& src, csv::ParseOptions opts = {}) {
    return csv::read_direct<T>(std::string_view(src), opts, true);
}
template <reflect::ReflectableAggregate RowT>
[[nodiscard]] std::string to_csv(const std::vector<RowT>& rows, char delimiter = ',') {
    return csv::to_string(rows, delimiter);
}

template <typename T>
[[nodiscard]] Result<T> from_properties(std::string_view src, bool validate_utf8 = true) {
    return properties::read_direct<T>(src, validate_utf8, false);
}
template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_properties(S&& src, bool validate_utf8 = true) {
    return properties::read_direct<T>(std::string_view(src), validate_utf8, true);
}
template <typename T>
[[nodiscard]] std::string to_properties(const T& val) { return properties::to_string(val); }

template <typename T>
[[nodiscard]] Result<T> from_gitconfig(std::string_view src, bool validate_utf8 = true) {
    return gitconfig::read_direct<T>(src, validate_utf8, false);
}
template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_gitconfig(S&& src, bool validate_utf8 = true) {
    return gitconfig::read_direct<T>(std::string_view(src), validate_utf8, true);
}
template <typename T>
[[nodiscard]] std::string to_gitconfig(const T& val) { return gitconfig::to_string(val); }

template <typename T>
[[nodiscard]] Result<T> from_deb822(std::string_view src, bool validate_utf8 = true) {
    return deb822::read_direct<T>(src, validate_utf8, false);
}
template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_deb822(S&& src, bool validate_utf8 = true) {
    return deb822::read_direct<T>(std::string_view(src), validate_utf8, true);
}
template <typename T>
[[nodiscard]] std::string to_deb822(const T& val) { return deb822::to_string(val); }

} // namespace flexser
