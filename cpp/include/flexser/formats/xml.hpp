// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/xml.hpp — Declarative XML 1.0 (+XPath) Format Binding
// ----------------------------------------------------------------------------
// Binds `flexser::xml` onto `core::markup` (64B Highway SIMD tag/attribute
// scanner, `PullParser`, `StreamReader`, `Writer`, and `@attr` reflection)
// and `core::xpath`, delegating W3C §5.1 DTD subsets & legacy encodings to
// `src/formats/xml.cpp`.
// ============================================================================

#include "../core/markup_engine.hpp"
#include "../core/xpath.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::xml {

using ParseOptions   = core::markup::ParseOptions;
using WriteOptions   = core::markup::WriteOptions;
using EventKind      = core::markup::EventKind;
using PullEvent      = core::markup::PullEvent;
using PullParser     = core::markup::PullParser;
using StreamReader   = core::markup::StreamReader;
using Writer         = core::markup::Writer;

using XPathAxis      = core::xpath::XPathAxis;
using PredicateKind  = core::xpath::PredicateKind;
using XPathPredicate = core::xpath::XPathPredicate;
using XPathStep      = core::xpath::XPathStep;
using XPathHit       = core::xpath::XPathHit;
using CompiledXPath  = core::xpath::CompiledXPath;
using core::xpath::xpath;
using core::xpath::xpath_count;

[[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, ParseOptions opts = {});

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, ParseOptions opts = {}) {
        return ::flexser::xml::parse_into(doc, input, opts);
    }
};

[[nodiscard]] inline Result<Document> parse(std::string_view input, ParseOptions opts = {}) {
    Document doc;
    auto r = parse_into(doc, input, opts);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, ParseOptions opts = {}) {
    return flexser::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return parse_into(d, sv, opts);
    });
}

[[nodiscard]] inline Result<Document> parse_inplace(char* buf, size_t len, ParseOptions opts = {}) {
    return parse(std::string_view(buf, len), opts);
}

namespace detail {
template <typename T>
[[nodiscard]] Result<void> read_xml_direct_impl(
    std::string_view raw_input, T& out, const ParseOptions& opts, bool forbid_views) {
    thread_local Document tls_doc;
    auto r = parse_into(tls_doc, raw_input, opts);
    if (!r) {
        tls_doc.trim_scratch_if_huge();
        return r;
    }
    std::string_view sv = raw_input;
    (void)flexser::detail::strip_utf8_bom(sv);
    serde::detail::ViewLifetime life{(forbid_views || tls_doc.owns_input()) ? std::string_view{} : sv};
    auto res = serde::detail::decode_node(tls_doc.root(), out, life);
    tls_doc.trim_scratch_if_huge();
    return res;
}
} // namespace detail

template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view input, T& out, ParseOptions opts = {}) {
    return detail::read_xml_direct_impl<T>(input, out, opts, false);
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view input, ParseOptions opts = {}, bool forbid_views = false) {
    T out{};
    auto r = detail::read_xml_direct_impl<T>(input, out, opts, forbid_views);
    if (!r) return r.error();
    return out;
}

inline void write_escaped_xml(std::string& out, std::string_view s) {
    flexser::detail::ByteSink sink(s.size() + 32u);
    core::markup::detail::put_markup_escaped(sink, s, true);
    out.append(sink.view());
}

[[nodiscard]] inline std::string write_string(const Document& doc, WriteOptions opts = {}) {
    return core::markup::detail::write_markup_dom_string(doc, opts);
}

inline void write_into(const Document& doc, std::string& out, WriteOptions opts = {}) {
    core::markup::detail::write_markup_dom_into(doc, out, opts);
}

template <typename T>
[[nodiscard]] std::string to_string(const T& value, std::string_view root_tag = "root", size_t reserve_hint = 1024) {
    Writer w(reserve_hint);
    core::markup::detail::encode_markup_node(w, root_tag, value);
    return w.finish();
}

} // namespace flexser::xml
