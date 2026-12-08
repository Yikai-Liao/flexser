// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/binary_stream.hpp"
#include "../core/facade.hpp"

#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace flexser::midi {

using MidiEvent = core::binary::MidiEvent;
using MidiTrack = core::binary::MidiTrack;
using MidiFile = core::binary::MidiFile;

struct Dialect {
    static constexpr Format kFormat = Format::Midi;
    static constexpr bool kStripUtf8Bom = false;

    [[nodiscard]] static Result<void> validate_compiled(std::string_view input) {
        return core::binary::validate_midi_core(input);
    }
    [[nodiscard]] static Result<void> parse_dom_compiled(Document& doc, std::string_view input) {
        return core::binary::parse_midi_dom_core(doc, input);
    }
    template <typename T>
    [[nodiscard]] static Result<void> read_direct_compiled(std::string_view input, T& out, bool forbid_views) {
        using Clean = std::remove_cvref_t<T>;
        if constexpr (std::same_as<Clean, MidiFile>) {
            return core::binary::decode_midi_core(input, out);
        } else {
            MidiFile model{};
            if (auto r = core::binary::decode_midi_core(input, model); !r) return r.error();
            dialect::DirectSink<T> sink(out, forbid_views);
            Error err{};
            if (!core::binary::project_value_to_sink(model, sink, err)) return err;
            return {};
        }
    }
};

namespace detail {
template <typename T>
void encode_any(flexser::detail::ByteSink& sink, const T& val) {
    using Clean = std::remove_cvref_t<T>;
    if constexpr (std::same_as<Clean, MidiFile>) {
        core::binary::encode_midi_core(sink, val);
    } else {
        Document doc;
        if (core::binary::emit_model_into_dom<Format::Midi>(doc, {}, val, 32u))
            core::binary::write_midi_dom_core(sink, doc);
    }
}
[[nodiscard]] inline std::string_view as_sv(std::span<const std::byte> b) noexcept {
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}
} // namespace detail

FLEXSER_DEFINE_DIALECT_API_NO_OPTS(Dialect)
FLEXSER_DEFINE_CUSTOM_WRITER_API(core::binary::write_midi_dom_core, detail::encode_any)

[[nodiscard]] inline Result<void> validate(std::span<const std::byte> b) { return validate(detail::as_sv(b)); }
[[nodiscard]] inline Result<Document> parse(std::span<const std::byte> b) { return parse(detail::as_sv(b)); }
template <typename T> [[nodiscard]] Result<T> read_direct(std::span<const std::byte> b, bool fv = false) { return read_direct<T>(detail::as_sv(b), fv); }
template <typename T> [[nodiscard]] Result<void> read_direct_into(std::span<const std::byte> b, T& out, bool fv = false) { return read_direct_into<T>(detail::as_sv(b), out, fv); }
template <typename T> [[nodiscard]] std::string to_bytes(const T& val) { return to_string(val); }
template <typename T> void to_bytes_into(const T& val, std::string& out) { to_string_into(val, out); }
[[nodiscard]] inline std::string write_bytes(const Document& doc) { return write_string(doc); }

} // namespace flexser::midi
