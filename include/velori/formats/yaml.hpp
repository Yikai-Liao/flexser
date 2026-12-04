// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/yaml.hpp — Highway Pre-Indexed YAML Parser & Direct `ByteSink` Writer
// ============================================================================

#include "../core/document.hpp"
#include "../core/simd_scan.hpp"
#include "../core/small_stack.hpp"
#include "../core/utf8_dfa.hpp"
#include "cfg_common.hpp"
#include "cfg_writers.hpp"
#include "yaml_parser.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace velori::yaml {

[[nodiscard]] inline Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
    Error size_err{};
    if (!TapeBuilder::check_input_size(input.size(), size_err)) return size_err;
    if (!input.empty()) {
        TapeBuilder tape(doc, Format::Yaml, input.data(), input.size());
        if (detail::PlainBlockParser(tape, input).parse()) return {};
    }
#ifdef VELORI_WITH_FYAML
    size_t bad = 0;
    if (validate_utf8 && !input.starts_with("\xFF\xFE") && !input.starts_with("\xFE\xFF") &&
        !utf8::validate(input, &bad))
        return Error{ErrorCode::InvalidUtf8, bad, "invalid UTF-8 in YAML"};
    TapeBuilder tape(doc, Format::Yaml, input.data(), input.size());
    return detail::EventParser(tape, input).parse();
#else
    (void)validate_utf8;
    return Error{ErrorCode::InvalidSyntax, 0, "this YAML document requires libfyaml"};
#endif
}

class Parser {
public:
    [[nodiscard]] Result<void> parse_into(Document& doc, std::string_view input, bool validate_utf8 = true) {
        return yaml::parse_into(doc, input, validate_utf8);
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
    velori::detail::cfg::write_dom_yaml(sink, doc.root(), 0u);
    return sink.to_string();
}

template <typename T>
[[nodiscard]] std::string to_string(const T& val) {
    velori::detail::ByteSink sink(256u);
    velori::detail::cfg::encode_yaml_value(sink, val, 0u);
    return sink.to_string();
}

} // namespace velori::yaml
