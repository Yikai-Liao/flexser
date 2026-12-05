// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json.hpp — Public JSON API (DOM & Stage-1 Compiled in `libvelori`)
// ============================================================================

#include "../core/document.hpp"
#include "json_direct.hpp"
#include "json_reader.hpp"
#include "json_writer.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::json {
namespace detail {

[[nodiscard]] Result<void> build_json_dom(
    Document& doc, std::string_view input, ParseOptions opts, JsonScratch& scratch);

[[nodiscard]] Result<void> parse_tls_into(
    Document& doc, std::string_view input, ParseOptions opts = {});

} // namespace detail

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, ParseOptions opts = {}) {
        return detail::build_json_dom(doc, input, opts, scratch_);
    }
private:
    detail::JsonScratch scratch_;
};

[[nodiscard]] inline Result<Document> parse(std::string_view input, ParseOptions opts = {}) {
    Document doc;
    auto r = detail::parse_tls_into(doc, input, opts);
    if (!r) return r.error();
    return doc;
}

template <typename S>
    requires std::same_as<std::remove_cvref_t<S>, std::string> && (!std::is_lvalue_reference_v<S>)
[[nodiscard]] inline Result<Document> parse(S&& input, ParseOptions opts = {}) {
    return velori::detail::parse_owned_with(std::forward<S>(input), [&](Document& d, std::string_view sv) {
        return detail::parse_tls_into(d, sv, opts);
    });
}

[[nodiscard]] inline Result<Document> parse_inplace(char* buf, size_t len, ParseOptions opts = {}) {
    return parse(std::string_view(buf, len), opts);
}

template <typename T>
[[nodiscard]] Result<void> read_direct_into(
    std::string_view input, T& out, ParseOptions opts = {}, bool forbid_views = false) {
    return detail::with_json_scratch([&](detail::JsonScratch& scratch) {
        return detail::read_json_input(input, opts, scratch, [&](detail::JsonCursor& cur, Error& err) {
            return detail::read_json_direct_value(cur, out, err, forbid_views);
        });
    });
}

[[nodiscard]] Result<void> validate(std::string_view input, ParseOptions opts = {});

template <typename T>
[[nodiscard]] Result<T> read_direct(std::string_view raw_input, ParseOptions opts = {}, bool forbid_views = false) {
    T out{};
    auto r = read_direct_into(raw_input, out, opts, forbid_views);
    if (!r) return r.error();
    return out;
}

void write_escaped_json_string(std::string& out, std::string_view s);

template <typename T>
void to_string_into(const T& val, std::string& out) {
    velori::detail::ByteSink sink(out, 512u);
    detail::write_json_val(sink, val);
    sink.finish_into_target();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    velori::detail::ByteSink sink(512u);
    detail::write_json_val(sink, val);
    return sink.to_string();
}

[[nodiscard]] std::string write_string(const Document& doc);

} // namespace velori::json
