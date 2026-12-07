// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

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
FLEXSER_DEFINE_CUSTOM_WRITER_API(Deb822Emitter::write_dom, Deb822Emitter::write_reflected)

} // namespace flexser::deb822
