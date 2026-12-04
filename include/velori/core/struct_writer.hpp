// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/struct_writer.hpp — Format-Agnostic `consteval` Field Literal Framing
// ----------------------------------------------------------------------------
// Pre-builds per-field wire framing bytes (e.g. `,"field":` or `field = `) at
// compile time from a structural `KeyFrameSpec` supplied by each format writer.
// Contains ZERO format enums or dialect-specific branching inside `core/`.
// ============================================================================

#include "reflect.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace velori::core {

struct KeyFrameSpec {
    std::array<char, 8> prefix{};
    uint8_t prefix_len = 0;
    std::array<char, 8> suffix{};
    uint8_t suffix_len = 0;
    char quote = '\0';
    bool (*accept_char)(char) noexcept = nullptr;

    consteval KeyFrameSpec(
        std::string_view pfx = "",
        std::string_view sfx = "",
        char q = '\0',
        bool (*acc)(char) noexcept = nullptr) noexcept
        : prefix_len(static_cast<uint8_t>(pfx.size())),
          suffix_len(static_cast<uint8_t>(sfx.size())),
          quote(q),
          accept_char(acc) {
        for (size_t i = 0; i < pfx.size() && i < 8u; ++i) prefix[i] = pfx[i];
        for (size_t i = 0; i < sfx.size() && i < 8u; ++i) suffix[i] = sfx[i];
    }
};

template <reflect::ReflectableAggregate T, KeyFrameSpec Spec>
struct PreFormattedKeys {
    static constexpr size_t kCount = reflect::field_count_v<T>;
    using KeyMap = reflect::CompileTimeKeyMap<T>;

    struct Entry {
        alignas(8) std::array<char, 64> bytes{};
        uint8_t len = 0;
    };

    static constexpr std::array<Entry, kCount == 0 ? 1 : kCount> kEntries = []() consteval {
        std::array<Entry, kCount == 0 ? 1 : kCount> out{};
        const std::string_view pfx(Spec.prefix.data(), Spec.prefix_len);
        const std::string_view sfx(Spec.suffix.data(), Spec.suffix_len);
        for (size_t i = 0; i < kCount; ++i) {
            const std::string_view name = KeyMap::kNames[i];
            if (name.empty()) continue;
            bool safe = true;
            for (char c : name) {
                const auto uc = static_cast<uint8_t>(c);
                if (uc < 0x20u || uc >= 0x7Fu || c == '"' || c == '\\') { safe = false; break; }
                if (Spec.accept_char && !Spec.accept_char(c)) { safe = false; break; }
            }
            const size_t q = (Spec.quote != '\0') ? 2u : 0u;
            const size_t total = pfx.size() + q + name.size() + sfx.size();
            if (!safe || total > 56u) continue; // Keep >= 8B padding inside 64B `bytes` for word loads!

            Entry e{};
            size_t pos = 0;
            for (char c : pfx) e.bytes[pos++] = c;
            if (Spec.quote != '\0') e.bytes[pos++] = Spec.quote;
            for (char c : name) e.bytes[pos++] = c;
            if (Spec.quote != '\0') e.bytes[pos++] = Spec.quote;
            for (char c : sfx) e.bytes[pos++] = c;
            e.len = static_cast<uint8_t>(pos);
            out[i] = e;
        }
        return out;
    }();

    static constexpr size_t kTotalLiteralBytes = []() consteval {
        size_t sum = 0;
        for (size_t i = 0; i < kCount; ++i) sum += kEntries[i].len;
        return sum;
    }();
};

} // namespace velori::core
