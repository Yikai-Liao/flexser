// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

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

#include "formats/arrow.hpp"
#include "formats/bencode.hpp"
#include "formats/csv.hpp"
#include "formats/deb822.hpp"
#include "formats/env.hpp"
#include "formats/gitconfig.hpp"
#include "formats/hjson.hpp"
#include "formats/ini.hpp"
#include "formats/json.hpp"
#include "formats/json5.hpp"
#include "formats/msgpack.hpp"
#include "formats/properties.hpp"
#include "formats/toml.hpp"
#include "formats/xml.hpp"
#include "formats/flac.hpp"
#include "formats/midi.hpp"
#include "formats/png.hpp"
#include "formats/yaml.hpp"

namespace flexser {

[[nodiscard]] inline const char* simd_target() noexcept { return simd::target_name(); }

[[nodiscard]] inline Format detect_format(std::string_view src) noexcept {
    if (src.size() >= 8u && src.substr(0, 8u) == "\x89PNG\r\n\x1a\n") return Format::Png;
    if (src.size() >= 4u && src.substr(0, 4u) == "fLaC") return Format::Flac;
    if (src.size() >= 4u && src.substr(0, 4u) == "MThd") return Format::Midi;
    (void)detail::strip_utf8_bom(src);
    size_t pos = 0;
    while (pos < src.size()) {
        while (pos < src.size() && static_cast<uint8_t>(src[pos]) <= 0x20u) ++pos;
        if (pos >= src.size()) return Format::Json;
        if (src[pos] != '#' && src[pos] != ';') break;
        const size_t nl = src.find('\n', pos);
        if (nl == std::string_view::npos) return Format::Toml;
        pos = nl + 1u;
    }
    const std::string_view trimmed = num::trim_ascii(src.substr(pos));
    if (trimmed.empty() || trimmed.front() == '{') return Format::Json;
    if (trimmed.front() == '<') return Format::Xml;
    const size_t nl = trimmed.find('\n');
    const std::string_view first_line = num::trim_ascii(trimmed.substr(0, nl));
    if (trimmed.front() == '[') {
        return (first_line.ends_with(']') && first_line.find(',') == std::string_view::npos &&
                nl != std::string_view::npos) ? Format::Toml : Format::Json;
    }
    if (first_line == "---" || first_line.starts_with("%YAML") || first_line.starts_with("%TAG"))
        return Format::Yaml;
    return (first_line.find('=') != std::string_view::npos) ? Format::Toml : Format::Yaml;
}

#define FLEXSER_DISPATCH_FMT(fmt_expr, M_DEF, M_BOOL, M_RAW) \
    switch (fmt_expr) { \
        case Format::Xml:        return M_DEF(xml); \
        case Format::Json:       return M_DEF(json); \
        case Format::Json5:      return M_DEF(json5); \
        case Format::Hjson:      return M_DEF(hjson); \
        case Format::Csv:        return M_DEF(csv); \
        case Format::Toml:       return M_BOOL(toml); \
        case Format::Yaml:       return M_BOOL(yaml); \
        case Format::Ini:        return M_BOOL(ini); \
        case Format::Env:        return M_BOOL(env); \
        case Format::Properties: return M_BOOL(properties); \
        case Format::GitConfig:  return M_BOOL(gitconfig); \
        case Format::Deb822:     return M_BOOL(deb822); \
        case Format::Bencode:    return M_RAW(bencode); \
        case Format::MsgPack:    return M_RAW(msgpack); \
        case Format::Midi:       return M_RAW(midi); \
        case Format::Png:        return M_RAW(png); \
        case Format::Flac:       return M_RAW(flac); \
        default: return Error{ErrorCode::InvalidSyntax, 0, "unsupported format"}; \
    }

namespace detail {

[[nodiscard]] inline Result<void> parse_document(Document& doc, std::string_view src, Format fmt) {
    if (fmt == Format::Auto) fmt = detect_format(src);
    #define FLEXSER_DOM_CALL(ns) ns::parse_into(doc, src)
    FLEXSER_DISPATCH_FMT(fmt, FLEXSER_DOM_CALL, FLEXSER_DOM_CALL, FLEXSER_DOM_CALL)
    #undef FLEXSER_DOM_CALL
}

template <typename T>
[[nodiscard]] Result<T> read_direct_any(std::string_view src, Format fmt, bool forbid_views) {
    if (fmt == Format::Auto) fmt = detect_format(src);
    #define FLEXSER_RD_DEF(ns)  ns::read_direct<T>(src, {}, forbid_views)
    #define FLEXSER_RD_BOOL(ns) ns::read_direct<T>(src, true, forbid_views)
    #define FLEXSER_RD_RAW(ns)  ns::read_direct<T>(src, forbid_views)
    FLEXSER_DISPATCH_FMT(fmt, FLEXSER_RD_DEF, FLEXSER_RD_BOOL, FLEXSER_RD_RAW)
    #undef FLEXSER_RD_DEF
    #undef FLEXSER_RD_BOOL
    #undef FLEXSER_RD_RAW
}

} // namespace detail
#undef FLEXSER_DISPATCH_FMT

[[nodiscard]] inline Result<Document> parse(std::string_view src, Format fmt = Format::Auto) {
    Document doc;
    auto r = detail::parse_document(doc, src, fmt);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& src, Format fmt = Format::Auto) {
    return detail::parse_owned_with(std::forward<S>(src), [&](Document& doc, std::string_view input) {
        return detail::parse_document(doc, input, fmt);
    });
}

template <typename T> [[nodiscard]] Result<T> from_doc(const Document& doc) { return serde::from_document<T>(doc); }
template <typename T> [[nodiscard]] Result<T> from_doc(const Document&& doc) { return serde::from_document<T>(std::move(doc)); }
template <typename T> [[nodiscard]] Result<T> from_node(Node node) { return serde::from_node<T>(node); }
template <typename T> [[nodiscard]] Result<T> from_str(std::string_view src, Format fmt = Format::Auto) {
    return detail::read_direct_any<T>(src, fmt, false);
}
template <typename T, typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] Result<T> from_str(S&& src, Format fmt = Format::Auto) {
    return detail::read_direct_any<T>(std::string_view(src), fmt, true);
}

#define FLEXSER_TOP_READ_OPTS(ns, OptT, Def) \
    template <typename T> [[nodiscard]] Result<T> from_##ns(std::string_view src, OptT opts = (Def)) { \
        return ns::read_direct<T>(src, opts, false); \
    } \
    template <typename T> [[nodiscard]] Result<void> from_##ns##_into(std::string_view src, T& out, OptT opts = (Def)) { \
        return ns::read_direct_into<T>(src, out, opts, false); \
    } \
    template <typename T, typename S> \
        requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>) \
    [[nodiscard]] Result<T> from_##ns(S&& src, OptT opts = (Def)) { \
        return ns::read_direct<T>(std::string_view(src), opts, true); \
    }

#define FLEXSER_TOP_READ_NO_OPTS(ns) \
    template <typename T> [[nodiscard]] Result<T> from_##ns(std::string_view src) { \
        return ns::read_direct<T>(src, false); \
    } \
    template <typename T> [[nodiscard]] Result<void> from_##ns##_into(std::string_view src, T& out) { \
        return ns::read_direct_into<T>(src, out, false); \
    } \
    template <typename T, typename S> \
        requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>) \
    [[nodiscard]] Result<T> from_##ns(S&& src) { \
        return ns::read_direct<T>(std::string_view(src), true); \
    }

#define FLEXSER_TOP_WRITE(ns) \
    template <typename T> [[nodiscard]] std::string to_##ns(const T& val) { return ns::to_string(val); }

FLEXSER_TOP_READ_OPTS(xml, xml::ParseOptions, xml::ParseOptions{})
FLEXSER_TOP_READ_OPTS(json, json::ParseOptions, json::ParseOptions{})
FLEXSER_TOP_READ_OPTS(json5, json5::ParseOptions, json5::ParseOptions{})
FLEXSER_TOP_READ_OPTS(hjson, hjson::ParseOptions, hjson::ParseOptions{})
FLEXSER_TOP_READ_OPTS(csv, csv::ParseOptions, csv::ParseOptions{})
FLEXSER_TOP_READ_OPTS(toml, bool, true)
FLEXSER_TOP_READ_OPTS(yaml, bool, true)
FLEXSER_TOP_READ_OPTS(ini, bool, true)
FLEXSER_TOP_READ_OPTS(env, bool, true)
FLEXSER_TOP_READ_OPTS(properties, bool, true)
FLEXSER_TOP_READ_OPTS(gitconfig, bool, true)
FLEXSER_TOP_READ_OPTS(deb822, bool, true)
FLEXSER_TOP_READ_NO_OPTS(bencode)
FLEXSER_TOP_READ_NO_OPTS(msgpack)
FLEXSER_TOP_READ_NO_OPTS(midi)
FLEXSER_TOP_READ_NO_OPTS(png)
FLEXSER_TOP_READ_NO_OPTS(flac)

template <typename T> [[nodiscard]] Result<T> from_msgpack(std::span<const std::byte> src) { return msgpack::read_direct<T>(src, false); }
template <typename T> [[nodiscard]] Result<void> from_msgpack_into(std::span<const std::byte> src, T& out) { return msgpack::read_direct_into<T>(src, out, false); }
template <typename T> [[nodiscard]] std::string to_xml(const T& val, std::string_view root_tag = "root") { return xml::to_string(val, root_tag); }

FLEXSER_TOP_WRITE(json)
FLEXSER_TOP_WRITE(json5)
FLEXSER_TOP_WRITE(hjson)
FLEXSER_TOP_WRITE(toml)
FLEXSER_TOP_WRITE(yaml)
FLEXSER_TOP_WRITE(ini)
FLEXSER_TOP_WRITE(env)
FLEXSER_TOP_WRITE(properties)
FLEXSER_TOP_WRITE(gitconfig)
FLEXSER_TOP_WRITE(deb822)
FLEXSER_TOP_WRITE(bencode)
FLEXSER_TOP_WRITE(midi)
FLEXSER_TOP_WRITE(png)
FLEXSER_TOP_WRITE(flac)

template <typename T> void to_json_into(const T& val, std::string& out) { json::to_string_into(val, out); }
template <typename T> void to_bencode_into(const T& val, std::string& out) { bencode::to_string_into(val, out); }
template <typename T> [[nodiscard]] std::string to_msgpack(const T& val) { return msgpack::to_bytes(val); }
template <typename T> void to_msgpack_into(const T& val, std::string& out) { msgpack::to_bytes_into(val, out); }
template <reflect::ReflectableAggregate RowT>
[[nodiscard]] std::string to_csv(const std::vector<RowT>& rows, char delimiter = ',') { return csv::to_string(rows, delimiter); }

template <reflect::ReflectableAggregate StructT>
[[nodiscard]] arrow::RecordBatch<StructT> to_arrow(std::span<const StructT> rows) { return arrow::RecordBatch<StructT>::from_rows(rows); }
template <reflect::ReflectableAggregate StructT>
[[nodiscard]] arrow::RecordBatch<StructT> to_arrow(const std::vector<StructT>& rows) { return arrow::RecordBatch<StructT>::from_rows(std::span<const StructT>(rows)); }
template <reflect::ReflectableAggregate StructT>
void to_arrow(std::span<const StructT> rows, ArrowSchema* out_schema, ArrowArray* out_array) { arrow::to_c_batch<StructT>(rows, out_schema, out_array); }
template <reflect::ReflectableAggregate StructT>
void to_arrow(const std::vector<StructT>& rows, ArrowSchema* out_schema, ArrowArray* out_array) { arrow::to_c_batch<StructT>(std::span<const StructT>(rows), out_schema, out_array); }
template <reflect::ReflectableAggregate StructT>
[[nodiscard]] Result<std::vector<StructT>> from_arrow(const ArrowSchema& schema, const ArrowArray& array) { return arrow::from_c_batch<StructT>(schema, array); }
template <reflect::ReflectableAggregate StructT>
[[nodiscard]] Result<void> from_arrow_into(const ArrowSchema& schema, const ArrowArray& array, std::vector<StructT>& out) { return arrow::from_c_batch_into<StructT>(schema, array, out); }

#undef FLEXSER_TOP_READ_OPTS
#undef FLEXSER_TOP_READ_NO_OPTS
#undef FLEXSER_TOP_WRITE

} // namespace flexser
