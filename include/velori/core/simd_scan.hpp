// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

#include "macros.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wshift-count-overflow"
#endif
#include <hwy/highway.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace velori::simd {

// Strongly-typed premultiplied Shift-DFA state constants (6 bits/state, max 10 states in 64 bits)
namespace XmlQuoteState {
inline constexpr uint32_t kOutside = 0u;
inline constexpr uint32_t kDQuote  = 6u;
inline constexpr uint32_t kSQuote  = 12u;
} // namespace XmlQuoteState

struct ShiftDfa64 {
    std::array<uint64_t, 256> tr{};

    constexpr void set_all(uint32_t from_premul, uint32_t to_premul) noexcept {
        for (size_t b = 0; b < 256; ++b) {
            tr[b] &= ~(uint64_t{0x3F} << from_premul);
            tr[b] |= (static_cast<uint64_t>(to_premul) << from_premul);
        }
    }

    constexpr void set_on(uint8_t byte, uint32_t from_premul, uint32_t to_premul) noexcept {
        tr[byte] &= ~(uint64_t{0x3F} << from_premul);
        tr[byte] |= (static_cast<uint64_t>(to_premul) << from_premul);
    }

    [[nodiscard]] VELORI_AINLINE constexpr uint32_t step(uint32_t s, uint8_t b) const noexcept {
        return static_cast<uint32_t>((tr[b] >> s) & 0x3Fu);
    }
};

inline constexpr ShiftDfa64 kXmlQuoteDfa = []() constexpr {
    using namespace XmlQuoteState;
    ShiftDfa64 d{};
    d.set_all(kOutside, kOutside);
    d.set_on('"',  kOutside, kDQuote);
    d.set_on('\'', kOutside, kSQuote);

    d.set_all(kDQuote, kDQuote);
    d.set_on('"', kDQuote, kOutside);

    d.set_all(kSQuote, kSQuote);
    d.set_on('\'', kSQuote, kOutside);
    return d;
}();

// Pure C++20 fallback prefix-XOR cascade (`x ^= x << 1..32`).
[[nodiscard]] constexpr uint64_t prefix_xor_64_swar(uint64_t quote_bits, uint64_t& prev_in_quote) noexcept {
    uint64_t x = quote_bits;
    x ^= x << 1;
    x ^= x << 2;
    x ^= x << 4;
    x ^= x << 8;
    x ^= x << 16;
    x ^= x << 32;
    x ^= prev_in_quote;
    prev_in_quote = uint64_t{0} - (x >> 63);
    return x;
}

// `simdjson` branchless odd-backslash escape subtraction (`Langdale & Lemire VLDB'19`).
[[nodiscard]] VELORI_AINLINE constexpr uint64_t json_unescaped_quotes_64(
    uint64_t quote_bits, uint64_t bs_bits, uint64_t& prev_escaped) noexcept {
    if ((bs_bits | prev_escaped) == 0) [[likely]] {
        return quote_bits;
    }
    if (((bs_bits & (bs_bits << 1)) == 0) && !(prev_escaped && (bs_bits & 1ULL))) [[likely]] {
        const uint64_t escaped = (bs_bits << 1) | prev_escaped;
        prev_escaped = bs_bits >> 63;
        return quote_bits & ~escaped;
    }
    uint64_t escaped = 0;
    uint64_t carry = prev_escaped;
    for (int i = 0; i < 64; ++i) {
        const uint64_t bit = uint64_t{1} << i;
        escaped |= (carry << i);
        carry = ((bs_bits & bit) != 0) ? (carry ^ 1ULL) : 0ULL;
    }
    prev_escaped = carry;
    return quote_bits & ~escaped;
}

// ASCII spelling shared by TOML bare keys and the YAML plain-key subset.
[[nodiscard]] constexpr bool ascii_key_char(char c) noexcept {
    return (static_cast<uint8_t>((c | 0x20) - 'a') <= 25u)
        | (static_cast<uint8_t>(c - '0') <= 9u) | (c == '_') | (c == '-');
}

namespace detail {

HWY_BEFORE_NAMESPACE();

[[nodiscard]] inline const char* target_name() noexcept {
    return hwy::TargetName(HWY_TARGET);
}

// Single-authority portable 64-lane Highway bitmask extractor.
// Note: `HWY_ATTR` functions use `inline` (never `always_inline`) so GCC never
// raises `target specific option mismatch` when called across non-`HWY_ATTR` boundaries.
template <class D, class M>
[[nodiscard]] HWY_ATTR VELORI_AINLINE uint64_t mask_bits_u64(D d, M m) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
#if HWY_TARGET == HWY_SCALAR
    return hn::GetLane(hn::VecFromMask(d, m)) ? 1ULL : 0ULL;
#else
    if constexpr (requires { BitsFromMask(d, m); }) {
        return BitsFromMask(d, m);
    } else {
        alignas(8) uint8_t bits[8]{};
        hn::StoreMaskBits(d, m, bits);
        return velori::detail::load_u64_le(bits);
    }
#endif
}

// Breakthrough 4A: Hardware `CLMulLower` carryless prefix-XOR (`53.5 GB/s` on x86/ARM)
// with automatic fallback to `prefix_xor_64_swar` on `HWY_SCALAR`, `SSE2`, or `RVV`.
[[nodiscard]] HWY_ATTR VELORI_AINLINE uint64_t prefix_xor_64(
    uint64_t quote_bits, uint64_t& prev_in_quote) noexcept {
#if (HWY_ARCH_X86 && HWY_TARGET <= HWY_SSE4) || (HWY_ARCH_ARM_A64 && HWY_TARGET != HWY_SCALAR)
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::FixedTag<uint64_t, 2> d64;
    const auto vq = hn::Set(d64, quote_bits);
    const auto v_ones = hn::Set(d64, ~uint64_t{0});
    const uint64_t x = hn::GetLane(hn::CLMulLower(vq, v_ones)) ^ prev_in_quote;
    prev_in_quote = uint64_t{0} - (x >> 63);
    return x;
#else
    return prefix_xor_64_swar(quote_bits, prev_in_quote);
#endif
}

template <auto Accept>
[[nodiscard]] HWY_ATTR inline size_t ascii_prefix(std::string_view text) noexcept {
    size_t size = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 16> d;
    alignas(16) static constexpr auto low_bits = [] {
        std::array<uint8_t, 16> tab{};
        for (unsigned low = 0; low < 16; ++low) {
            for (unsigned high = 0; high < 8; ++high) {
                if (Accept(static_cast<char>((high << 4) | low))) tab[low] |= 1u << high;
            }
        }
        return tab;
    }();
    const auto low = hn::LoadDup128(d, low_bits.data());
    const auto high = hn::Dup128VecFromValues(d, 1,2,4,8,16,32,64,128, 0,0,0,0,0,0,0,0);
    const auto nibble = hn::Set(d, 15u);
    const auto lanes = hn::Lanes(d);
    for (; size + lanes <= text.size(); size += lanes) {
        const auto bytes = hn::LoadU(d, reinterpret_cast<const uint8_t*>(text.data() + size));
        const auto accepted = hn::And(hn::TableLookupBytes(low, hn::And(bytes, nibble)),
                                      hn::TableLookupBytes(high, hn::ShiftRight<4>(bytes)));
        const auto stop = hn::Eq(accepted, hn::Zero(d));
        if (!hn::AllFalse(d, stop)) return size + static_cast<size_t>(hn::FindKnownFirstTrue(d, stop));
    }
#endif
    while (size < text.size() && static_cast<uint8_t>(text[size]) < 128u && Accept(text[size])) ++size;
    return size;
}

[[nodiscard]] HWY_ATTR inline size_t ascii_key_prefix(std::string_view text) noexcept {
    return ascii_prefix<ascii_key_char>(text);
}

template <typename D, typename V>
[[nodiscard]] HWY_ATTR VELORI_AINLINE const char* find_char_in_block(D d, const char* buf, V needle) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const auto bytes = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf));
    const auto hits = hn::Eq(bytes, needle);
    return hn::AllFalse(d, hits) ? nullptr : buf + hn::FindKnownFirstTrue(d, hits);
}

// Probe one bounded block when the delimiter is likely close to first.
[[nodiscard]] HWY_ATTR VELORI_AINLINE const char* find_nearby_char(
    const char* first, const char* end, char needle) noexcept {
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::FixedTag<uint8_t, 16> d;
    if (end - first >= 16) {
        const auto next = hn::Set(d, static_cast<uint8_t>(needle));
        if (const auto* match = find_char_in_block(d, first, next)) return match;
        first += 16;
    }
#endif
    return static_cast<const char*>(std::memchr(first, needle, end - first));
}

[[nodiscard]] HWY_ATTR inline size_t find_char(const char* buf, size_t len, char target) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto vt = hn::Set(d, static_cast<uint8_t>(target));
    size_t idx = 0;
    while (idx + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + idx));
        const auto m = hn::Eq(v, vt);
        if (!hn::AllFalse(d, m)) {
            return idx + static_cast<size_t>(hn::FindKnownFirstTrue(d, m));
        }
        idx += N;
    }
    const hn::CappedTag<uint8_t, 16> d16;
    const size_t N16 = hn::Lanes(d16);
    if (N16 < N) {
        const auto vt16 = hn::Set(d16, static_cast<uint8_t>(target));
        while (idx + N16 <= len) {
            const char* const block = buf + idx;
            if (const auto* match = find_char_in_block(d16, block, vt16))
                return idx + static_cast<size_t>(match - block);
            idx += N16;
        }
    }
    for (; idx < len; ++idx) {
        if (buf[idx] == target) return idx;
    }
    return len;
}

[[nodiscard]] HWY_ATTR inline size_t find_amp_or_cr(const char* buf, size_t len) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_amp = hn::Set(d, static_cast<uint8_t>('&'));
    const auto v_cr  = hn::Set(d, static_cast<uint8_t>('\r'));
    size_t idx = 0;
    while (idx + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + idx));
        const auto m = hn::Or(hn::Eq(v, v_amp), hn::Eq(v, v_cr));
        if (!hn::AllFalse(d, m)) {
            return idx + static_cast<size_t>(hn::FindKnownFirstTrue(d, m));
        }
        idx += N;
    }
    for (; idx < len; ++idx) {
        if (buf[idx] == '&' || buf[idx] == '\r') return idx;
    }
    return len;
}

[[nodiscard]] HWY_ATTR inline size_t find_xml_escape(
    const char* buf, size_t len, bool include_quotes) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_amp = hn::Set(d, static_cast<uint8_t>('&'));
    const auto v_lt  = hn::Set(d, static_cast<uint8_t>('<'));
    const auto v_gt  = hn::Set(d, static_cast<uint8_t>('>'));
    const auto v_dq  = hn::Set(d, static_cast<uint8_t>('"'));
    size_t idx = 0;
    while (idx + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + idx));
        auto m = hn::Or(hn::Eq(v, v_amp), hn::Or(hn::Eq(v, v_lt), hn::Eq(v, v_gt)));
        if (include_quotes) m = hn::Or(m, hn::Eq(v, v_dq));
        if (!hn::AllFalse(d, m)) {
            return idx + static_cast<size_t>(hn::FindKnownFirstTrue(d, m));
        }
        idx += N;
    }
    for (; idx < len; ++idx) {
        const char c = buf[idx];
        if (c == '&' || c == '<' || c == '>' || (include_quotes && c == '"')) return idx;
    }
    return len;
}

template <bool Copy>
[[nodiscard]] HWY_ATTR inline size_t scan_json_prefix(const char* buf, size_t len, char* out) noexcept {
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    if (len >= 8u) {
        namespace hn = hwy::HWY_NAMESPACE;
        const auto* input = reinterpret_cast<const uint8_t*>(buf);
        const auto scan = [&](auto d, auto v, size_t valid) HWY_ATTR {
            const auto mask = hn::Or(hn::Lt(v, hn::Set(d, 0x20u)),
                hn::Or(hn::Eq(v, hn::Set(d, uint8_t('"'))), hn::Eq(v, hn::Set(d, uint8_t('\\')))));
            size_t plain = valid;
            if (!hn::AllFalse(d, mask)) {
                const auto first = static_cast<size_t>(hn::FindKnownFirstTrue(d, mask));
                if (first < plain) plain = first;
            }
            if constexpr (Copy) {
                auto* dest = reinterpret_cast<uint8_t*>(out + i);
                if (plain == hn::Lanes(d)) hn::StoreU(v, d, dest);
                else if (plain != 0) hn::StoreN(v, d, dest, plain);
            }
            return plain;
        };
        const hn::CappedTag<uint8_t, 64> d;
        const size_t lanes = hn::Lanes(d);
        for (; len - i >= lanes; i += lanes) {
            const auto plain = scan(d, hn::LoadU(d, input + i), lanes);
            if (plain != lanes) return i + plain;
        }
        const hn::FixedTag<uint8_t, 16> tail;
        while (i < len) {
            const size_t valid = len - i < 16 ? len - i : 16;
            const auto plain = scan(tail, hn::LoadN(tail, input + i, valid), valid);
            i += plain;
            if (plain < valid) return i;
        }
        return len;
    }
#endif
    for (; i < len; ++i) {
        const auto byte = static_cast<uint8_t>(buf[i]);
        if (byte < 0x20u || byte == '"' || byte == '\\') break;
        if constexpr (Copy) out[i] = static_cast<char>(byte);
    }
    return i;
}

[[nodiscard]] HWY_ATTR inline size_t find_json_escape(const char* buf, size_t len) noexcept {
    return scan_json_prefix<false>(buf, len, nullptr);
}

// out has room for len bytes and does not overlap the input.
[[nodiscard]] HWY_ATTR inline size_t copy_json_prefix(const char* buf, size_t len, char* out) noexcept {
    return scan_json_prefix<true>(buf, len, out);
}

HWY_AFTER_NAMESPACE();

} // namespace detail

using detail::ascii_key_prefix;
using detail::find_amp_or_cr;
using detail::find_char;
using detail::find_json_escape;
using detail::find_xml_escape;
using detail::mask_bits_u64;
using detail::prefix_xor_64;
using detail::target_name;

[[nodiscard]] VELORI_AINLINE bool fast_eq(std::string_view a, std::string_view b) noexcept {
    return velori::detail::fast_eq(a, b);
}

} // namespace velori::simd
