// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json5.hpp — Declarative ECMA-51 JSON5 Specification & Facade
// ----------------------------------------------------------------------------
// Reuses `core::BraceDialect<Json5Spec>` and `core::BraceEmitterBase`:
// inherits SIMD/SWAR quoted lexing, optimistic register struct/2D-array fast
// paths (for both quoted and bare identifier keys), and fast-batch emission.
// ============================================================================

#include "../core/brace_engine.hpp"

#include <string_view>

namespace flexser::json5 {

using ParseOptions = core::BraceParseOptions;

struct Json5Spec {
    static constexpr Format kFormat = Format::Json5;
    static constexpr dsl::TriviaSpec kTrivia{
        /*slash_line_comment=*/true,
        /*slash_block_comment=*/true,
        /*hash_comment=*/false,
        /*vtab_ff=*/true,
        /*unicode_ws=*/true,
    };
    static constexpr dsl::QuoteSpec kQuote{
        /*allow_single_quote=*/true,
        escape::kEscapeSingleQuote | escape::kEscapeHex2 | escape::kEscapeVTabNul |
            escape::kEscapeLineCont | escape::kEscapePassthrough | escape::kAllowRawCtrlNoCrLf,
    };
    static constexpr dsl::NumSpec kNum{
        dsl::make_stop_lut("/\v\f\xC2\xE2\xE3\xEF"),
        /*allow_plus=*/true,
        /*allow_hex=*/true,
        /*allow_leading_dot=*/true,
        /*allow_trailing_dot=*/true,
        /*allow_inf_nan=*/true,
    };
    static constexpr bool kAllowTrailingComma = true;
    static constexpr core::BraceKeyMode kKeyMode = core::BraceKeyMode::EcmaIdentOrQuoted;
    static constexpr bool kAllowNewlineSep = false;
    static constexpr bool kAllowBracelessRoot = false;
    static constexpr bool kAllowTripleSingleMultiline = false;
    static constexpr bool kAllowQuotelessStrings = false;
};

using Json5Dialect = core::BraceDialect<Json5Spec>;

struct Json5Emitter : core::BraceEmitterBase</*AllowInfNanLiterals=*/true, /*LinearDomWrite=*/false> {
    static constexpr core::KeyFrameSpec kWriteKeySpec{
        ",", ":", '\0',
        core::brace_detail::is_ecma_ident_cont,
        core::KeyLenMode::None,
        core::brace_detail::is_ecma_ident_start,
    };

    [[nodiscard]] static constexpr bool is_bare_key(std::string_view k) noexcept {
        if (k.empty() || !core::brace_detail::is_ecma_ident_start(k[0])) return false;
        for (size_t i = 1u; i < k.size(); ++i) {
            if (!core::brace_detail::is_ecma_ident_cont(k[i])) return false;
        }
        return true;
    }

    static FLEXSER_AINLINE void emit_key(flexser::detail::ByteSink& sink, std::string_view k, size_t idx) {
        if (idx > 0u) sink.put_char(',');
        if (is_bare_key(k)) sink.put_sv(k);
        else sink.put_double_quoted(k);
        sink.put_char(':');
    }
};

FLEXSER_DEFINE_DIALECT_API_OPTS(Json5Dialect, ParseOptions, ParseOptions{})
FLEXSER_DEFINE_EMITTER_API(Json5Emitter)

} // namespace flexser::json5
