// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json.hpp — Declarative RFC 8259 JSON Specification & Facade
// ----------------------------------------------------------------------------
// Pure specification over `core::BraceDialect<JsonSpec>` and `core::BraceEmitterBase`.
// Zero format-specific SIMD, SWAR, or DOM parser duplication lives here.
// ============================================================================

#include "../core/brace_engine.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace flexser::json {

using ParseOptions = core::BraceParseOptions;

struct JsonSpec {
    static constexpr Format kFormat = Format::Json;
    static constexpr dsl::TriviaSpec kTrivia = dsl::kStrictWsTrivia;
    static constexpr dsl::QuoteSpec kQuote = dsl::kStrictQuoteSpec;
    static constexpr dsl::NumSpec kNum = dsl::kStrictNumSpec;
    static constexpr bool kAllowTrailingComma = false;
    static constexpr core::BraceKeyMode kKeyMode = core::BraceKeyMode::DoubleQuotedOnly;
    static constexpr bool kAllowNewlineSep = false;
    static constexpr bool kAllowBracelessRoot = false;
    static constexpr bool kAllowTripleSingleMultiline = false;
    static constexpr bool kAllowQuotelessStrings = false;
};

using JsonDialect = core::BraceDialect<JsonSpec>;
using JsonEmitter = core::BraceEmitterBase</*AllowInfNanLiterals=*/false, /*LinearDomWrite=*/true>;

FLEXSER_DEFINE_DIALECT_API_OPTS(JsonDialect, ParseOptions, ParseOptions{})
FLEXSER_DEFINE_EMITTER_API(JsonEmitter)

[[nodiscard]] inline Result<Document> parse_inplace(char* buf, size_t len, ParseOptions opts = {}) {
    return parse(std::string_view(buf, len), opts);
}

inline void write_escaped_json_string(std::string& out, std::string_view s) {
    flexser::detail::ByteSink sink(s.size() + 16u);
    sink.put_double_quoted(s);
    out.append(sink.view());
}

} // namespace flexser::json
