// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/toml.hpp — Highway Pre-Indexed TOML Parser & Direct `ByteSink` Writer
// ============================================================================

#include "../core/document.hpp"
#include "../core/simd_scan.hpp"
#include "../core/small_stack.hpp"
#include "../core/utf8_dfa.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"
#include "toml_parser.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::toml {

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    const size_t bom = velori::detail::strip_utf8_bom(raw_input);
    size_t bad = 0;
    if (validate_utf8 && !utf8::validate(raw_input, &bad))
        return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
    TapeBuilder tape(doc, Format::Toml, raw_input.data(), raw_input.size());
    thread_local std::vector<detail::TomlBuildNode> nodes;
    thread_local std::vector<detail::TomlKeySlot> keys;
    auto result = detail::BuildTable(tape, raw_input, nodes, keys).parse(bom);
    if (nodes.capacity() > 131072) std::vector<detail::TomlBuildNode>().swap(nodes);
    if (keys.capacity() > 262144) std::vector<detail::TomlKeySlot>().swap(keys);
    return result;
}

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
        return toml::parse_into(doc, input, validate_utf8);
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
    return velori::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return parse_into(d, sv, validate_utf8);
    });
}

[[nodiscard]] inline std::string write_string(const Document& doc) {
    velori::detail::ByteSink sink(doc.raw_input().size() + 64u);
    velori::detail::cfg::write_dom_toml(sink, doc.root(), "");
    return sink.to_string();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    velori::detail::ByteSink sink(256u);
    velori::detail::cfg::encode_toml_table(sink, val, "");
    return sink.to_string();
}

} // namespace velori::toml
