// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/utf8_dfa.hpp — Public UTF-8 Validator Interface (Compiled in `libflexser`)
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace flexser::utf8 {

[[nodiscard]] size_t valid_up_to_scalar(const uint8_t* buf, size_t len) noexcept;
[[nodiscard]] size_t valid_up_to(std::string_view sv) noexcept;
[[nodiscard]] bool is_valid_utf8_chunk(const char* s, size_t len) noexcept;

[[nodiscard]] inline bool validate(std::string_view sv, size_t* err_offset = nullptr) noexcept {
    const size_t ok = valid_up_to(sv);
    if (ok == sv.size()) return true;
    if (err_offset) *err_offset = ok;
    return false;
}

} // namespace flexser::utf8
