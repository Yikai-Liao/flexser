// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/struct_writer.hpp — Format-Agnostic `consteval` Field Literal Framing
// ----------------------------------------------------------------------------
// Pre-builds per-field wire framing bytes at compile time across all three
// universal key encodings:
//   - `KeyLenMode::None`         : Delimiter-framed (`,"field":`, `"field":`, `field = `)
//   - `KeyLenMode::DecimalColon` : Netstring length-prefixed (`5:field`)
//   - `KeyLenMode::FixStrA0`     : Binary tag-length prefixed (`[\xa5, 'f','i','e','l','d']`)
// Contains ZERO format enums or dialect-specific branching inside `core/`.
// ============================================================================

#include "reflect.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace flexser::core {

enum class KeyLenMode : uint8_t {
    None = 0,
    DecimalColon = 1,
    FixStrA0 = 2,
};

struct KeyFrameSpec {
    std::array<char, 8> prefix{};
    uint8_t prefix_len = 0;
    std::array<char, 8> suffix{};
    uint8_t suffix_len = 0;
    char quote = '\0';
    bool (*accept_char)(char) noexcept = nullptr;
    KeyLenMode len_mode = KeyLenMode::None;
    bool (*accept_first)(char) noexcept = nullptr;

    consteval KeyFrameSpec(
        std::string_view pfx = "",
        std::string_view sfx = "",
        char q = '\0',
        bool (*acc)(char) noexcept = nullptr,
        KeyLenMode mode = KeyLenMode::None,
        bool (*acc_first)(char) noexcept = nullptr) noexcept
        : prefix_len(static_cast<uint8_t>(pfx.size())),
          suffix_len(static_cast<uint8_t>(sfx.size())),
          quote(q),
          accept_char(acc),
          len_mode(mode),
          accept_first(acc_first) {
        for (size_t i = 0; i < pfx.size() && i < 8u; ++i) prefix[i] = pfx[i];
        for (size_t i = 0; i < sfx.size() && i < 8u; ++i) suffix[i] = sfx[i];
    }
};

inline constexpr size_t MAX_FRAMED_KEY_BYTES = 56u;

struct FramedKeyEntry {
    alignas(8) std::array<char, 64> bytes{};
    uint8_t len = 0;
};

template <reflect::ReflectableAggregate T, KeyFrameSpec Spec>
struct PreFormattedKeys {
    static constexpr size_t kCount = reflect::field_count_v<T>;
    using KeyMap = reflect::CompileTimeKeyMap<T>;
    using Entry = FramedKeyEntry;

    static constexpr std::array<Entry, kCount == 0 ? 1 : kCount> kEntries = []() consteval {
        std::array<Entry, kCount == 0 ? 1 : kCount> out{};
        const std::string_view pfx(Spec.prefix.data(), Spec.prefix_len);
        const std::string_view sfx(Spec.suffix.data(), Spec.suffix_len);
        for (size_t i = 0; i < kCount; ++i) {
            const std::string_view name = KeyMap::kNames[i];
            if (name.empty()) continue;

            Entry e{};
            size_t pos = 0;

            if constexpr (Spec.len_mode == KeyLenMode::FixStrA0) {
                if (name.size() > 31u || pfx.size() + 1u + name.size() + sfx.size() > MAX_FRAMED_KEY_BYTES) continue;
                for (char c : pfx) e.bytes[pos++] = c;
                e.bytes[pos++] = static_cast<char>(0xa0u | static_cast<uint8_t>(name.size()));
                for (char c : name) e.bytes[pos++] = c;
                for (char c : sfx) e.bytes[pos++] = c;
                e.len = static_cast<uint8_t>(pos);
                out[i] = e;
            } else if constexpr (Spec.len_mode == KeyLenMode::DecimalColon) {
                char dec[8]{};
                size_t dlen = 0;
                size_t rem = name.size();
                do {
                    dec[dlen++] = static_cast<char>('0' + (rem % 10u));
                    rem /= 10u;
                } while (rem != 0u);
                if (pfx.size() + dlen + 1u + name.size() + sfx.size() > MAX_FRAMED_KEY_BYTES) continue;
                for (char c : pfx) e.bytes[pos++] = c;
                while (dlen > 0u) e.bytes[pos++] = dec[--dlen];
                e.bytes[pos++] = ':';
                for (char c : name) e.bytes[pos++] = c;
                for (char c : sfx) e.bytes[pos++] = c;
                e.len = static_cast<uint8_t>(pos);
                out[i] = e;
            } else {
                bool safe = (!Spec.accept_first || Spec.accept_first(name[0]));
                for (size_t ci = 0; safe && ci < name.size(); ++ci) {
                    const char c = name[ci];
                    const auto uc = static_cast<uint8_t>(c);
                    if (uc < 0x20u || uc >= 0x7Fu || c == '"' || c == '\\') { safe = false; break; }
                    if (Spec.accept_char && !Spec.accept_char(c)) { safe = false; break; }
                }
                const size_t q = (Spec.quote != '\0') ? 2u : 0u;
                const size_t total = pfx.size() + q + name.size() + sfx.size();
                if (!safe || total > MAX_FRAMED_KEY_BYTES) continue;

                for (char c : pfx) e.bytes[pos++] = c;
                if (Spec.quote != '\0') e.bytes[pos++] = Spec.quote;
                for (char c : name) e.bytes[pos++] = c;
                if (Spec.quote != '\0') e.bytes[pos++] = Spec.quote;
                for (char c : sfx) e.bytes[pos++] = c;
                e.len = static_cast<uint8_t>(pos);
                out[i] = e;
            }
        }
        return out;
    }();

    static constexpr bool kAllBounded = []() consteval {
        if constexpr (kCount == 0) return false;
        for (size_t i = 0; i < kCount; ++i) {
            if (kEntries[i].len == 0u) return false;
        }
        return true;
    }();

    static constexpr size_t kTotalLiteralBytes = []() consteval {
        size_t sum = 0;
        for (size_t i = 0; i < kCount; ++i) sum += kEntries[i].len;
        return sum;
    }();
};

} // namespace flexser::core
