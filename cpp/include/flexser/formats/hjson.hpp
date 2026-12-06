// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/hjson.hpp — Declarative Hjson Specification & Facade
// ----------------------------------------------------------------------------
// Reuses `core::BraceDialect<HjsonSpec>` and `core::BraceEmitterBase`:
// supports `#`/`//`/`/* */` comments, braceless root objects, newline-separated
// members, `'''` dedented multiline strings, quoteless keys/strings, and
// single-reservation reflected struct serialization.
// ============================================================================

#include "../core/brace_engine.hpp"

#include <cstdint>
#include <string_view>

namespace flexser::hjson {

using ParseOptions = core::BraceParseOptions;

struct HjsonSpec {
    static constexpr Format kFormat = Format::Hjson;
    static constexpr dsl::TriviaSpec kTrivia{
        /*slash_line_comment=*/true,
        /*slash_block_comment=*/true,
        /*hash_comment=*/true,
        /*vtab_ff=*/false,
        /*unicode_ws=*/false,
    };
    static constexpr dsl::QuoteSpec kQuote{
        /*allow_single_quote=*/true,
        escape::kEscapeSingleQuote | escape::kAllowRawTab,
    };
    static constexpr dsl::NumSpec kNum{
        dsl::make_stop_lut("/#"),
        /*allow_plus=*/false,
        /*allow_hex=*/false,
        /*allow_leading_dot=*/false,
        /*allow_trailing_dot=*/false,
        /*allow_inf_nan=*/false,
    };
    static constexpr bool kAllowTrailingComma = true;
    static constexpr core::BraceKeyMode kKeyMode = core::BraceKeyMode::HjsonQuoteless;
    static constexpr bool kAllowNewlineSep = true;
    static constexpr bool kAllowBracelessRoot = true;
    static constexpr bool kAllowTripleSingleMultiline = true;
    static constexpr bool kAllowQuotelessStrings = true;
};

using HjsonDialect = core::BraceDialect<HjsonSpec>;

struct HjsonEmitter : core::BraceEmitterBase</*AllowInfNanLiterals=*/false, /*LinearDomWrite=*/false> {
    [[nodiscard]] static constexpr bool is_simple_key_char(char c) noexcept {
        return static_cast<uint8_t>(c) > 0x20u &&
               c != ',' && c != ':' && c != '[' && c != ']' &&
               c != '{' && c != '}' && c != '#' && c != '/' &&
               c != '"' && c != '\'';
    }

    static constexpr core::KeyFrameSpec kWriteKeySpec{
        "\n", ": ", '\0', is_simple_key_char, core::KeyLenMode::None,
    };

    [[nodiscard]] static constexpr bool is_simple_key(std::string_view k) noexcept {
        if (k.empty() || k.front() == ' ' || k.front() == '\t' || k.back() == ' ' || k.back() == '\t') return false;
        for (char c : k) {
            if (static_cast<uint8_t>(c) < 0x20u || (c != ' ' && !is_simple_key_char(c))) return false;
        }
        return true;
    }

    static FLEXSER_AINLINE void before_element(flexser::detail::ByteSink& s, size_t idx) {
        if (idx > 0u) s.put_char('\n');
    }
    static FLEXSER_AINLINE void begin_object(flexser::detail::ByteSink& s, size_t) { s.put_raw("{\n", 2u); }
    static FLEXSER_AINLINE void emit_key(flexser::detail::ByteSink& s, std::string_view k, size_t idx) {
        if (idx > 0u) s.put_char('\n');
        if (is_simple_key(k)) s.put_sv(k);
        else s.put_double_quoted(k);
        s.put_raw(": ", 2u);
    }
    static FLEXSER_AINLINE void end_object(flexser::detail::ByteSink& s) { s.put_raw("\n}", 2u); }

    static FLEXSER_AINLINE void write_begin_object_unchecked(char*& __restrict p, size_t) noexcept {
        *p++ = '{'; *p++ = '\n';
    }
    static FLEXSER_AINLINE void write_end_object_unchecked(char*& __restrict p) noexcept {
        *p++ = '\n'; *p++ = '}';
    }
    static FLEXSER_AINLINE void write_elem_sep_unchecked(char*& __restrict p) noexcept { *p++ = '\n'; }
};

FLEXSER_DEFINE_DIALECT_API_OPTS(HjsonDialect, ParseOptions, ParseOptions{})
FLEXSER_DEFINE_EMITTER_API(HjsonEmitter)

} // namespace flexser::hjson
