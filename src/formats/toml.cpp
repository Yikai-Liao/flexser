// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include <flexser/formats/toml.hpp>
#include "toml_parser_impl.hpp"

namespace flexser::toml {
namespace detail {

Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;

    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    {
        TapeBuilder fast_tape(doc, Format::Toml, sv.data(), sv.size(), (sv.size() / 4u) + 16u);
        bool fast_non_ascii = false;
        if (TomlFastTapeEngine(sv, fast_tape, scratch.fast_dedup, fast_non_ascii).run()) [[likely]] {
            if (validate_utf8 && fast_non_ascii) [[unlikely]] {
                size_t bad = 0;
                if (!utf8::validate(sv, &bad)) {
                    scratch.trim_if_huge();
                    return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
                }
            }
            scratch.trim_if_huge();
            return {};
        }
    }
    TapeBuilder tape(doc, Format::Toml, sv.data(), sv.size(), (sv.size() / 20u) + 32u);
    TomlEngine eng(sv, tape.arena(), scratch);
    auto res = eng.parse_into_tree(bom);
    if (!res) {
        scratch.trim_if_huge();
        return res;
    }
    if (validate_utf8 && eng.saw_non_ascii()) [[unlikely]] {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) {
            scratch.trim_if_huge();
            return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
        }
    }
    eng.tree().emit_tape(tape, 0u);
    scratch.trim_if_huge();
    return {};
}

Result<void> parse_into_tree(
    std::string_view sv, size_t bom, core::CoreStagingTree& out_tree,
    StringArena& arena, core::CoreStagingTree::Scratch& scratch, bool validate_utf8) {
    (void)out_tree;
    TomlEngine eng(sv, arena, scratch);
    auto res = eng.parse_into_tree(bom);
    if (!res) return res;
    if (validate_utf8 && eng.saw_non_ascii()) [[unlikely]] {
        size_t bad = 0;
        if (!utf8::validate(sv, &bad)) {
            return Error{ErrorCode::InvalidUtf8, bom + bad, "invalid UTF-8 in TOML"};
        }
    }
    return {};
}

} // namespace detail

Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8) {
    return detail::parse_into_scratch(doc, raw_input, validate_utf8, core::CoreStagingTree::tls_scratch());
}

std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    flexser::detail::cfg::write_dom_toml(sink, doc.root(), "");
    return sink.to_string();
}

} // namespace flexser::toml
