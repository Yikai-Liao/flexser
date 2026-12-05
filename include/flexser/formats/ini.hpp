// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/ini.hpp — Thin Public INI Header (Compiled in `libflexser`)
// ============================================================================

#include "../core/document.hpp"
#include "../core/staging.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::ini {

namespace detail {
[[nodiscard]] Result<void> build_ini_tree(
    std::string_view sv, size_t bom_off, core::CoreStagingTree& tree, bool validate_utf8);
} // namespace detail

[[nodiscard]] Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true);

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view raw_input, T& out, bool validate_utf8 = true, bool forbid_views = false) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    StringArena scratch_arena;
    auto& scratch = core::CoreStagingTree::tls_scratch();
    core::CoreStagingTree tree(sv, scratch_arena, scratch, NodeKind::Object);
    if (auto r = detail::build_ini_tree(sv, bom, tree, validate_utf8); !r) {
        scratch.trim_if_huge();
        return r;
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
        return ini::parse_into(doc, input, validate_utf8);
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
    return flexser::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return parse_into(d, sv, validate_utf8);
    });
}

[[nodiscard]] std::string write_string(const Document& doc);

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    flexser::detail::cfg::encode_ini_obj(sink, val, "");
    return sink.to_string();
}

} // namespace flexser::ini
