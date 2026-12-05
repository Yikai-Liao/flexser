// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/yaml.hpp — Declarative YAML 1.2.2 Format Binding
// ----------------------------------------------------------------------------
// Delegates clean block mappings/sequences to `core::IndentedBlockDialect` /
// `core::try_parse_indented_block_tape` and graph/flow/block-scalar documents
// (`&anchor`/`*alias`, `|`/`>`, `{}`/`[]`) to `src/formats/yaml.cpp`.
// ============================================================================

#include "../core/block_engine.hpp"
#include "../core/line_engine.hpp"
#include "../core/serde.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::yaml {

using YamlBlockDialect = core::IndentedBlockDialect<Format::Yaml>;

namespace detail {

[[nodiscard]] Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::FastKeyDedupTable& dedup);

} // namespace detail

[[nodiscard]] Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true);

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view raw_input, T& out, bool validate_utf8 = true, bool forbid_views = false) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    {
        dialect::DirectSink<T> sink(out, forbid_views);
        bool touched = false;
        Result<void> fast_res{};
        if (YamlBlockDialect::try_parse_clean(raw_input, validate_utf8, sink, touched, fast_res)) {
            return fast_res;
        }
        if (touched) out = T{};
    }
    thread_local Document tls_doc;
    auto r = parse_into(tls_doc, raw_input, validate_utf8);
    if (!r) {
        tls_doc.trim_scratch_if_huge();
        return r;
    }
    std::string_view sv = raw_input;
    (void)flexser::detail::strip_utf8_bom(sv);
    serde::detail::ViewLifetime life{forbid_views ? std::string_view{} : sv};
    auto res = serde::detail::decode_node(tls_doc.root(), out, life);
    tls_doc.trim_scratch_if_huge();
    return res;
}

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view raw_input, bool validate_utf8 = true, bool forbid_views = false) {
    T out{};
    auto r = read_direct_into<T>(raw_input, out, validate_utf8, forbid_views);
    if (!r) return r.error();
    return out;
}

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
        return detail::parse_into_scratch(doc, input, validate_utf8, dedup_);
    }
private:
    core::FastKeyDedupTable dedup_;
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
    return flexser::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return parse_into(d, sv, validate_utf8);
    });
}

[[nodiscard]] std::string write_string(const Document& doc);

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    flexser::detail::cfg::encode_yaml_value(sink, val, 0u);
    return sink.to_string();
}

} // namespace flexser::yaml
