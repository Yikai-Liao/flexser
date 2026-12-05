// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/toml.hpp — Declarative TOML 1.0 Format Binding
// ----------------------------------------------------------------------------
// Delegates clean streaming `[table]` / `[[aot]]` + `k = v` documents to
// `core::SectionedTableDialect` / `core::try_parse_sectioned_table_tape` and
// reopened-path / inline-table / multiline documents to `src/formats/toml.cpp`.
// ============================================================================

#include "../core/block_engine.hpp"
#include "../core/line_engine.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::toml {

using TomlLineDialect = core::SectionedTableDialect<Format::Toml>;

namespace detail {

[[nodiscard]] Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch);

[[nodiscard]] Result<void> parse_into_tree(
    std::string_view sv, size_t bom, core::CoreStagingTree& tree,
    StringArena& arena, core::CoreStagingTree::Scratch& scratch, bool validate_utf8);

} // namespace detail

[[nodiscard]] Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true);

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view raw_input, T& out, bool validate_utf8 = true, bool forbid_views = false) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);

    auto& scratch = core::CoreStagingTree::tls_scratch();
    using CleanRoot = std::remove_cvref_t<decltype(serde::detail::unwrap_all(out))>;
    if constexpr (reflect::ReflectableAggregate<CleanRoot> || reflect::StringMapLike<CleanRoot>) {
        dialect::DirectSink<T> sink(out, forbid_views);
        bool touched = false;
        Result<void> fast_res{};
        if (TomlLineDialect::try_parse_clean(sv, bom, validate_utf8, scratch.fast_dedup, sink, touched, fast_res)) {
            scratch.trim_if_huge();
            return fast_res;
        }
        if (touched) out = T{};
    }

    StringArena scratch_arena;
    core::CoreStagingTree tree(sv, scratch_arena, scratch, NodeKind::Object, 2u);
    if (auto res = detail::parse_into_tree(sv, bom, tree, scratch_arena, scratch, validate_utf8); !res) {
        scratch.trim_if_huge();
        return res;
    }
    auto decoded = core::decode_staging_tree(tree, out, bom, forbid_views);
    scratch.trim_if_huge();
    return decoded;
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
        return detail::parse_into_scratch(doc, input, validate_utf8, scratch_);
    }
private:
    core::CoreStagingTree::Scratch scratch_;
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
    flexser::detail::cfg::encode_toml_table(sink, val, "");
    return sink.to_string();
}

} // namespace flexser::toml
