// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/document.hpp"
#include "../core/staging.hpp"
#include "../core/utf8_dfa.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"
#include "toml_parser.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::toml {

[[nodiscard]] inline Result<void> parse_into_scratch(
    Document& doc, std::string_view raw_input, bool validate_utf8, core::CoreStagingTree::Scratch& scratch) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;

    std::string_view sv = raw_input;
    const size_t bom = velori::detail::strip_utf8_bom(sv);
    {
        TapeBuilder fast_tape(doc, Format::Toml, sv.data(), sv.size(), (sv.size() / 4u) + 16u);
        bool fast_non_ascii = false;
        if (detail::TomlFastTapeEngine(sv, fast_tape, scratch.fast_dedup, fast_non_ascii).run()) [[likely]] {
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
    detail::TomlEngine eng(sv, tape.arena(), scratch);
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

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view raw_input, bool validate_utf8 = true) {
    return parse_into_scratch(doc, raw_input, validate_utf8, core::CoreStagingTree::tls_scratch());
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view raw_input, T& out, bool validate_utf8 = true, bool forbid_views = false) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), size_err)) return size_err;
    std::string_view sv = raw_input;
    const size_t bom = velori::detail::strip_utf8_bom(sv);

    StringArena scratch_arena;
    auto& scratch = core::CoreStagingTree::tls_scratch();
    detail::TomlEngine eng(sv, scratch_arena, scratch);
    if (auto res = eng.parse_into_tree(bom); !res) {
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
    auto decoded = core::decode_staging_tree(eng.tree(), out, bom, forbid_views);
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
        return parse_into_scratch(doc, input, validate_utf8, scratch_);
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
