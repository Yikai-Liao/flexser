// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "../core/facade.hpp"
#include "../core/section_engine.hpp"

namespace flexser::ini {

using IniDialect = core::IniSectionDialect;

FLEXSER_DEFINE_DIALECT_API_OPTS(IniDialect, bool, true)
FLEXSER_DEFINE_CUSTOM_WRITER_API(::flexser::detail::cfg::write_dom_ini_doc,
                                 ::flexser::detail::cfg::encode_ini_doc)

} // namespace flexser::ini
