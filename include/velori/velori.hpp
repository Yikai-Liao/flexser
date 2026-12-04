// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// Velori: Unified Cross-Platform C++20 + Google Highway Markup & Serde Engine
// ----------------------------------------------------------------------------
// Portable across macOS, Windows, and Linux on x86_64/x86, ARM64/ARMv7 (NEON/SVE),
// RISC-V (`RV64GC` Scalar & `RV64GCV` RVV 1.0), and WebAssembly.
//
// Core Architecture (`software-design-philosophy`):
//   - Layer 0 (Core)     : Google Highway SIMD + `CLMulLower` + Shift-DFA
//                          (`velori::simd`, `velori::utf8`, `velori::num`)
//   - Layer 1 (Streaming): `velori::xml::PullParser` & `velori::xml::StreamReader`
//   - Layer 2 (Tape DOM) : Sealed thread-safe 16B `velori::Document`, `velori::Node`,
//                          `velori::xml::xpath`, and `DocumentBuilder`
//   - Layer 3 (Serde)    : Zero-Macro C++20 Reflection with `CompileTimeKeyMap<T>`
//                          O(1) Perfect Hash & Zero-Tape Direct `from_json<T>`!
// ============================================================================

#include "core/arena.hpp"
#include "core/attribute.hpp"
#include "core/byte_sink.hpp"
#include "core/document.hpp"
#include "core/escape.hpp"
#include "core/macros.hpp"
#include "core/numbers.hpp"
#include "core/reflect.hpp"
#include "core/result.hpp"
#include "core/serde.hpp"
#include "core/simd_scan.hpp"
#include "core/small_stack.hpp"
#include "core/tape.hpp"
#include "core/utf8_dfa.hpp"

#include "xml/parser.hpp"
#include "xml/stream.hpp"
#include "xml/writer.hpp"
#include "xml/xpath.hpp"

#include "formats/cfg_common.hpp"
#include "formats/config_formats.hpp"
#include "formats/json.hpp"

namespace velori {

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
    if (first_line == "---") return Format::Yaml;
    return (first_line.find('=') != std::string_view::npos) ? Format::Toml : Format::Yaml;
}

namespace detail {

[[nodiscard]] inline Result<void> parse_document(Document& doc, std::string_view src, Format fmt) {
    if (fmt == Format::Auto) fmt = detect_format(src);
    switch (fmt) {
        case Format::Xml:  return xml::Parser{}.parse_into(doc, src);
        case Format::Json: return json::detail::parse_tls_into(doc, src);
        case Format::Toml: return toml::parse_into(doc, src);
        case Format::Yaml: return yaml::parse_into(doc, src);
        case Format::Ini:  return ini::parse_into(doc, src);
        case Format::Env:  return env::parse_into(doc, src);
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

template <typename T>
[[nodiscard]] Result<T> from_xml(std::string_view src, xml::ParseOptions opts = {}) {
    auto doc = xml::parse(src, opts);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

// Breakthrough 1: `from_json<T>` uses Zero-Tape single-pass direct struct deserialization!
template <typename T>
[[nodiscard]] Result<T> from_json(std::string_view src, json::ParseOptions opts = {}) {
    return json::read_direct<T>(src, opts);
}

template <typename T>
[[nodiscard]] Result<void> from_json_into(std::string_view src, T& out, json::ParseOptions opts = {}) {
    return json::read_direct_into<T>(src, out, opts);
}

template <typename T>
[[nodiscard]] Result<T> from_toml(std::string_view src, bool validate_utf8 = true) {
    auto doc = toml::parse(src, validate_utf8);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T>
[[nodiscard]] Result<T> from_yaml(std::string_view src, bool validate_utf8 = true) {
    auto doc = yaml::parse(src, validate_utf8);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T>
[[nodiscard]] Result<T> from_ini(std::string_view src, bool validate_utf8 = true) {
    auto doc = ini::parse(src, validate_utf8);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T>
[[nodiscard]] Result<T> from_env(std::string_view src, bool validate_utf8 = true) {
    auto doc = env::parse(src, validate_utf8);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T>
[[nodiscard]] Result<T> from_str(std::string_view src, Format fmt = Format::Auto) {
    if (fmt == Format::Json || (fmt == Format::Auto && !num::trim_ascii(src).empty() && detect_format(src) == Format::Json)) {
        return json::read_direct<T>(src);
    }
    auto doc = parse(src, fmt);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

// Rvalue strings are kept by a temporary Document. The rvalue serde
// overload rejects every non-empty view into that Document.
template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_str(S&& src, Format fmt = Format::Auto) {
    auto doc = parse(std::forward<S>(src), fmt);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_json(S&& src, json::ParseOptions opts = {}) {
    auto doc = json::parse(std::forward<S>(src), opts);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_xml(S&& src, xml::ParseOptions opts = {}) {
    auto doc = xml::parse(std::forward<S>(src), opts);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_toml(S&& src, bool validate_utf8 = true) {
    auto doc = toml::parse(std::forward<S>(src), validate_utf8);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_yaml(S&& src, bool validate_utf8 = true) {
    auto doc = yaml::parse(std::forward<S>(src), validate_utf8);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_ini(S&& src, bool validate_utf8 = true) {
    auto doc = ini::parse(std::forward<S>(src), validate_utf8);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_env(S&& src, bool validate_utf8 = true) {
    auto doc = env::parse(std::forward<S>(src), validate_utf8);
    if (!doc) return doc.error();
    return serde::from_document<T>(std::move(*doc));
}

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

} // namespace velori
