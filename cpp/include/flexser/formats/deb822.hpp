// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/deb822.hpp — Declarative Debian RFC 822 Control Stanza Specification
// ============================================================================

#include "../core/line_engine.hpp"

#include <string>
#include <string_view>

namespace flexser::deb822 {

struct Deb822Spec {
    static constexpr Format kFormat = Format::Deb822;
    static constexpr char kCommentChar = '#';
    static constexpr char kSepChar = ':';

    [[nodiscard]] static constexpr bool valid_field_name(std::string_view fname) noexcept {
        for (char fc : fname) {
            const auto u = static_cast<uint8_t>(fc);
            if (u < 33u || u > 126u || fc == ':') return false;
        }
        return !fname.empty();
    }
};

using Deb822Dialect = core::StanzaKvDialect<Deb822Spec>;
using Deb822Emitter = core::StanzaKvEmitter<Deb822Spec>;

FLEXSER_DEFINE_DIALECT_API_OPTS(Deb822Dialect, bool, true)

inline void write_string_into(const Document& doc, std::string& out) {
    flexser::detail::ByteSink sink(out, doc.raw_input().size() + 64u);
    Deb822Emitter::write_dom(sink, doc.root());
    sink.finish_into_target();
}
[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    Deb822Emitter::write_dom(sink, doc.root());
    return sink.to_string();
}
template <typename T>
inline void to_string_into(const T& val, std::string& out) {
    flexser::detail::ByteSink sink(out, 256u);
    using Clean = std::remove_cvref_t<T>;
    if constexpr (reflect::ReflectableAggregate<Clean>) Deb822Emitter::write_reflected_stanza(sink, val);
    else if constexpr (reflect::SequenceContainerLike<Clean>) {
        bool first = true;
        for (const auto& item : val) { if (!first) sink.put_char('\n'); first = false; Deb822Emitter::write_reflected_stanza(sink, item); }
    }
    sink.finish_into_target();
}
template <typename T>
[[nodiscard]] inline std::string to_string(const T& val) { std::string out; to_string_into(val, out); return out; }

} // namespace flexser::deb822
