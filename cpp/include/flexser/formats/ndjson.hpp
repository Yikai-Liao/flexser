// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/ndjson.hpp — Declarative Newline-Delimited JSON (NDJSON) Facade
// ----------------------------------------------------------------------------
// Thin streaming specification over `json::JsonDialect`, `simd::find_byte`,
// and `ScopedValueSink` (`ValidateSink`, `TapeValueSink`, `DirectSink<T>`).
// ============================================================================

#include "json.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace flexser::ndjson {

using ParseOptions = json::ParseOptions;

template <typename LineFn>
[[nodiscard]] inline Result<void> for_each_line(
    std::string_view raw_input, LineFn&& on_line, ParseOptions opts = {}) {
    Error err{};
    if (!TapeBuilder::check_input_size(raw_input.size(), err)) return err;
    std::string_view sv = raw_input;
    const size_t bom = flexser::detail::strip_utf8_bom(sv);
    size_t pos = 0u;
    while (pos < sv.size()) {
        const size_t nl_rel = simd::find_byte(sv.data() + pos, sv.size() - pos, '\n');
        std::string_view line = sv.substr(pos, nl_rel);
        const size_t line_off = bom + pos;
        pos += (nl_rel < sv.size() - pos) ? (nl_rel + 1u) : nl_rel;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);
        size_t s = 0u;
        while (s < line.size() && dsl::detail::is_ws4(line[s])) ++s;
        if (s == line.size()) continue;
        if (!on_line(line, line_off, opts, err)) return err;
    }
    return {};
}

struct NdjsonDialect {
    static constexpr Format kFormat = Format::Ndjson;
    static constexpr bool kStripUtf8Bom = true;

    [[nodiscard]] static constexpr size_t estimate_tape_nodes(size_t len) noexcept {
        return len / 2u + 16u;
    }

    template <typename Sink>
    [[nodiscard]] static bool parse_root(
        std::string_view input, Sink& sink, Error& err, ParseOptions opts = {}) {
        return sink.enter_array(0u, 0u, [&](auto& arr, Error& ae) {
            size_t pos = 0u;
            while (pos < input.size()) {
                const size_t nl_rel = simd::find_byte(input.data() + pos, input.size() - pos, '\n');
                std::string_view line = input.substr(pos, nl_rel);
                const size_t line_off = pos;
                pos += (nl_rel < input.size() - pos) ? (nl_rel + 1u) : nl_rel;
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);
                size_t s = 0u;
                while (s < line.size() && dsl::detail::is_ws4(line[s])) ++s;
                if (s == line.size()) continue;
                const bool ok = arr.next_element([&](auto& elem_sink, Error& ee) {
                    if (!json::JsonDialect::parse_root(line, elem_sink, ee, opts)) {
                        ee.offset += line_off;
                        return false;
                    }
                    return true;
                }, ae);
                if (!ok) return false;
            }
            return true;
        }, err);
    }
};

FLEXSER_DEFINE_DIALECT_API_OPTS(NdjsonDialect, ParseOptions, ParseOptions{})

template <typename SeqT>
    requires reflect::SequenceContainerLike<SeqT>
inline void to_string_into(const SeqT& rows, std::string& out) {
    flexser::detail::ByteSink sink(out, rows.size() * 64u + 32u);
    for (const auto& row : rows) {
        dialect::emit_reflected<json::JsonEmitter>(sink, row);
        sink.put_char('\n');
    }
    sink.finish_into_target();
}

template <typename SeqT>
    requires reflect::SequenceContainerLike<SeqT>
[[nodiscard]] inline std::string to_string(const SeqT& rows) {
    std::string out;
    to_string_into(rows, out);
    return out;
}

inline void write_string_into(const Document& doc, std::string& out) {
    flexser::detail::ByteSink sink(out, doc.raw_input().size() + 32u);
    const Node r = doc.root();
    if (r.is_array()) {
        for (Node item : r.children()) {
            dialect::emit_dom_node<json::JsonEmitter>(sink, item);
            sink.put_char('\n');
        }
    } else if (r.valid()) {
        dialect::emit_dom_node<json::JsonEmitter>(sink, r);
        sink.put_char('\n');
    }
    sink.finish_into_target();
}

[[nodiscard]] inline std::string write_string(const Document& doc) {
    std::string out;
    write_string_into(doc, out);
    return out;
}

} // namespace flexser::ndjson
