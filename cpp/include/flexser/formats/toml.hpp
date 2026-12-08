// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/facade.hpp"
#include "../core/section_engine.hpp"

namespace flexser::toml {

namespace detail {
template <typename T>
void encode_toml_doc(flexser::detail::ByteSink& sink, const T& val) {
    flexser::detail::cfg::encode_hierarchical_table<true>(sink, val);
}
} // namespace detail

using TomlDialect = core::TomlSectionDialect;

FLEXSER_DEFINE_DIALECT_API_OPTS(TomlDialect, bool, true)
FLEXSER_DEFINE_CUSTOM_WRITER_API(core::section::write_toml_dom_core, detail::encode_toml_doc)

} // namespace flexser::toml
