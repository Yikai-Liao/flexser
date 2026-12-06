// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/csv.hpp — Declarative RFC 4180 CSV Specification & Facade
// ============================================================================

#include "../core/tabular_engine.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace flexser::csv {

using ParseOptions = core::TabularParseOptions;

struct CsvSpec {
    static constexpr Format kFormat = Format::Csv;
    static constexpr char kDefaultDelim = ',';
    static constexpr char kQuoteChar = '"';
};

using CsvDialect = core::TabularDialect<CsvSpec>;
using CsvEmitter = core::TabularEmitter<CsvSpec>;

FLEXSER_DEFINE_DIALECT_API_OPTS(CsvDialect, ParseOptions, ParseOptions{})

template <reflect::ReflectableAggregate RowT>
inline void to_string_into(const std::vector<RowT>& rows, std::string& out, char delimiter = ',') {
    flexser::detail::ByteSink sink(out, rows.size() * 64u + 64u);
    CsvEmitter::write_rows<RowT>(sink, std::span<const RowT>(rows), delimiter);
    sink.finish_into_target();
}

template <reflect::ReflectableAggregate RowT>
[[nodiscard]] inline std::string to_string(const std::vector<RowT>& rows, char delimiter = ',') {
    flexser::detail::ByteSink sink(rows.size() * 64u + 64u);
    CsvEmitter::write_rows<RowT>(sink, std::span<const RowT>(rows), delimiter);
    return sink.to_string();
}

inline void write_string_into(const Document& doc, std::string& out, char delimiter = ',') {
    flexser::detail::ByteSink sink(out, doc.raw_input().size() + 64u);
    CsvEmitter::write_dom(sink, doc.root(), delimiter);
    sink.finish_into_target();
}

[[nodiscard]] inline std::string write_string(const Document& doc, char delimiter = ',') {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    CsvEmitter::write_dom(sink, doc.root(), delimiter);
    return sink.to_string();
}

} // namespace flexser::csv
