// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/ini.hpp — Declarative INI Specification & Facade
// ============================================================================

#include "../core/line_engine.hpp"

#include <string>
#include <string_view>

namespace flexser::ini {

struct IniDialect {
    static constexpr Format kFormat = Format::Ini;

    [[nodiscard]] static Result<void> parse_dom_compiled(
        Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
        return core::line_detail::parse_ini_dom_compiled(doc, raw_input, validate_utf8);
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view raw_input, Sink&, Error& err, bool validate_utf8 = true) {
        std::string_view sv = raw_input;
        const size_t bom = flexser::detail::strip_utf8_bom(sv);
        StringArena scratch_arena;
        auto& scratch = core::CoreStagingTree::tls_scratch();
        core::CoreStagingTree tree(sv, scratch_arena, scratch, NodeKind::Object);
        auto r = core::line_detail::build_ini_staging_tree(sv, bom, tree, validate_utf8);
        scratch.trim_if_huge();
        if (!r) { err = r.error(); return false; }
        return true;
    }
};

[[nodiscard]] inline Result<void> validate(std::string_view input, bool validate_utf8 = true) {
    return dialect::validate<IniDialect>(input, validate_utf8);
}
[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
    return core::line_detail::parse_ini_dom_compiled(doc, input, validate_utf8);
}
class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
        return ini::parse_into(doc, input, validate_utf8);
    }
};
[[nodiscard]] inline Result<Document> parse(std::string_view input, bool validate_utf8 = true) {
    Document doc; auto r = parse_into(doc, input, validate_utf8); if (!r) return r.error(); return doc;
}
template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, bool validate_utf8 = true) {
    return flexser::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return parse_into(d, sv, validate_utf8);
    });
}
template <typename T>
[[nodiscard]] Result<void> read_direct_into(std::string_view raw_input, T& out, bool validate_utf8 = true, bool forbid_views = false) {
    Error sz_err{}; if (!TapeBuilder::check_input_size(raw_input.size(), sz_err)) return sz_err;
    std::string_view sv = raw_input; const size_t bom = flexser::detail::strip_utf8_bom(sv);
    StringArena sa; auto& scratch = core::CoreStagingTree::tls_scratch();
    core::CoreStagingTree tree(sv, sa, scratch, NodeKind::Object);
    if (auto r = core::line_detail::build_ini_staging_tree(sv, bom, tree, validate_utf8); !r) { scratch.trim_if_huge(); return r; }
    auto dec = core::decode_staging_tree(tree, out, bom, forbid_views);
    scratch.trim_if_huge(); return dec;
}
template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view raw_input, bool validate_utf8 = true, bool forbid_views = false) {
    T out{}; auto r = read_direct_into<T>(raw_input, out, validate_utf8, forbid_views); if (!r) return r.error(); return out;
}
[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    flexser::detail::cfg::write_dom_ini(sink, doc.root(), "");
    return sink.to_string();
}
template <typename T>
[[nodiscard]] inline std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    flexser::detail::cfg::encode_ini_obj(sink, val, "");
    return sink.to_string();
}

} // namespace flexser::ini
