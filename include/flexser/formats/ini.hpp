// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/facade.hpp"
#include "../core/line_engine.hpp"

namespace flexser::ini {

using IniDialect = core::IniSectionDialect;

FLEXSER_DEFINE_DIALECT_API_OPTS(IniDialect, bool, true)

[[nodiscard]] inline std::string write_string(const Document& doc) {
    flexser::detail::ByteSink sink(doc.raw_input().size() + 64u);
    flexser::detail::cfg::write_dom_ini(sink, doc.root(), "");
    return sink.to_string();
}

template <typename T>
[[nodiscard]] inline std::string to_string(const T& val) {
    flexser::detail::ByteSink sink(256u);
    flexser::detail::cfg::encode_ini_obj(sink, val, "");
    return sink.to_string();
}

} // namespace flexser::ini
