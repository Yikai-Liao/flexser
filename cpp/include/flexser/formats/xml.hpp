// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/facade.hpp"
#include "../core/markup_engine.hpp"
#include "../core/xpath.hpp"

#include <cstddef>
#include <string>
#include <string_view>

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

struct XmlDialect {
    static constexpr Format kFormat = Format::Xml;

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view input, ParseOptions opts = {}) {
        return core::markup::detail::parse_markup_dom_hwy(doc, input, opts, Format::Xml);
    }

    [[nodiscard]] static Result<void> validate_compiled(std::string_view input, ParseOptions opts = {}) {
        return core::markup::detail::validate_markup_hwy(input, opts, Format::Xml);
    }

    template <typename T>
    [[nodiscard]] static Result<void> read_direct_compiled(
        std::string_view raw_input, T& out, bool forbid_views, ParseOptions opts = {}) {
        return core::markup::read_markup_direct(raw_input, out, forbid_views, opts, Format::Xml);
    }
};

FLEXSER_DEFINE_DIALECT_API_OPTS(XmlDialect, ParseOptions, ParseOptions{})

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
