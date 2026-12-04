// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/simd_scan.hpp — Format-Agnostic Algebraic Bitmask & Highway SIMD Core
// ----------------------------------------------------------------------------
// Hides SIMD lane-width differences and SWAR bit-parallel carry tricks behind
// pure byte-set and bitmask primitives. Contains ZERO format-specific rules:
//   - `mask_bits_u64`: register-direct Highway mask extraction (`BitsFromMask`).
//   - `prefix_xor64` / `prefix_xor_64`: cumulative XOR across 64 bits (staying
//     in GPR on 128-bit SIMD targets to avoid GPR<->SIMD transfer latency, and
//     using `CLMulLower` on >=256-bit targets with native carryless multiply).
//   - `unescaped_mask64`: branchless odd-run escape subtraction (`Langdale & Lemire`).
//   - `ascii_prefix<Accept>`: nibble-table SIMD run-length scanner.
//   - `scan_escaped_prefix`: parameterized 8B/4B overlapping SWAR + 64B Highway
//     literal prefix scanner/copier for any `(ctrl_limit, stop0, stop1)` byte set.
// ============================================================================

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

// Pure 6-op GPR prefix-XOR cascade (`x ^= x << 1..32`).
[[nodiscard]] constexpr uint64_t prefix_xor64_swar(uint64_t x) noexcept {
    x ^= x << 1;
    x ^= x << 2;
    x ^= x << 4;
    x ^= x << 8;
    x ^= x << 16;
    x ^= x << 32;
    return x;
}

[[nodiscard]] constexpr uint64_t prefix_xor_64_swar(uint64_t bits, uint64_t& carry) noexcept {
    const uint64_t x = prefix_xor64_swar(bits) ^ carry;
    carry = uint64_t{0} - (x >> 63);
    return x;
}

// Clears bits in `target_bits` preceded by an odd run of `escape_bits` (`Langdale & Lemire`).
[[nodiscard]] VELORI_AINLINE constexpr uint64_t unescaped_mask64(
    uint64_t target_bits, uint64_t escape_bits, uint64_t& prev_escaped) noexcept {
    if ((escape_bits | prev_escaped) == 0) [[likely]] {
        return target_bits;
    }
    if (((escape_bits & (escape_bits << 1)) == 0) && !(prev_escaped && (escape_bits & 1ULL))) [[likely]] {
        const uint64_t escaped = (escape_bits << 1) | prev_escaped;
        prev_escaped = escape_bits >> 63;
        return target_bits & ~escaped;
    }
    uint64_t escaped = 0;
    uint64_t carry = prev_escaped;
    for (int i = 0; i < 64; ++i) {
        const uint64_t bit = uint64_t{1} << i;
        escaped |= (carry << i);
        carry = ((escape_bits & bit) != 0) ? (carry ^ 1ULL) : 0ULL;
    }
    prev_escaped = carry;
    return target_bits & ~escaped;
}

// Exact 8-byte / 4-byte SWAR detector for `< CtrlLimit`, `== Stop0`, `== Stop1`, or `>= 0x80`.
template <uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] VELORI_AINLINE constexpr uint64_t special_or_hi_bits_u64(uint64_t w) noexcept {
    constexpr uint64_t kOne = 0x0101010101010101ULL;
    const uint64_t lt = (CtrlLimit > 0) ? (w - (kOne * CtrlLimit)) : 0ULL;
    const uint64_t e0 = (w ^ (kOne * Stop0)) - kOne;
    const uint64_t e1 = (Stop1 != Stop0) ? ((w ^ (kOne * Stop1)) - kOne) : 0ULL;
    return w | lt | e0 | e1;
}

template <uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] VELORI_AINLINE constexpr uint32_t special_or_hi_bits_u32(uint32_t w) noexcept {
    constexpr uint32_t kOne = 0x01010101u;
    const uint32_t lt = (CtrlLimit > 0) ? (w - (kOne * CtrlLimit)) : 0u;
    const uint32_t e0 = (w ^ (kOne * Stop0)) - kOne;
    const uint32_t e1 = (Stop1 != Stop0) ? ((w ^ (kOne * Stop1)) - kOne) : 0u;
    return w | lt | e0 | e1;
}

namespace detail {

HWY_BEFORE_NAMESPACE();

[[nodiscard]] inline const char* target_name() noexcept {
    return hwy::TargetName(HWY_TARGET);
}

template <class D, class M>
[[nodiscard]] HWY_ATTR VELORI_AINLINE uint64_t mask_bits_u64(D d, M m) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
#if HWY_TARGET == HWY_SCALAR
    return hn::GetLane(hn::VecFromMask(d, m)) ? 1ULL : 0ULL;
#else
    if constexpr (requires { hn::BitsFromMask(d, m); }) {
        return hn::BitsFromMask(d, m);
    } else if constexpr (hn::MaxLanes(d) <= 16) {
        uint16_t bits = 0;
        hn::StoreMaskBits(d, m, reinterpret_cast<uint8_t*>(&bits));
        return bits;
    } else {
        alignas(8) uint8_t bits[8]{};
        hn::StoreMaskBits(d, m, bits);
        return velori::detail::load_u64_le(bits);
    }
#endif
}

// Uses hardware carryless multiply only on wide (>=256-bit) vector targets where
// GPR<->SIMD transfer is cheaper than 6 scalar shifts; stays in GPR on 128-bit targets.
// Pure portable Highway 4x16B -> 64-bit bitmask reduction (`ConcatEven + ConcatOdd + Add`).
// LLVM fuses `ConcatEven + ConcatOdd + Add` into single-cycle `addp.16b` (`vpaddq_u8`) on
// ARM64 NEON, compressing 4x16B masks with ONE SIMD->GPR transfer instead of four!
template <class D, class M>
[[nodiscard]] HWY_ATTR VELORI_AINLINE uint64_t mask_bits_4x16(
    D d, M m0, M m1, M m2, M m3) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
#if HWY_TARGET != HWY_SCALAR
    if constexpr (hn::MaxLanes(d) == 16 && !HWY_ARCH_X86) {
        const auto w = hn::Dup128VecFromValues(
            d, 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128);
        auto padd = [&](auto a, auto b) __attribute__((always_inline)) {
            return hn::Add(hn::ConcatEven(d, b, a), hn::ConcatOdd(d, b, a));
        };
        const auto b0 = hn::And(hn::VecFromMask(d, m0), w);
        const auto b1 = hn::And(hn::VecFromMask(d, m1), w);
        const auto b2 = hn::And(hn::VecFromMask(d, m2), w);
        const auto b3 = hn::And(hn::VecFromMask(d, m3), w);
        const auto p01 = padd(b0, b1);
        const auto p23 = padd(b2, b3);
        const auto q = padd(p01, p23);
        const auto r = padd(q, q);
        return hn::GetLane(hn::BitCast(hn::FixedTag<uint64_t, 2>(), r));
    }
#endif
    return mask_bits_u64(d, m0)
         | (mask_bits_u64(d, m1) << 16)
         | (mask_bits_u64(d, m2) << 32)
         | (mask_bits_u64(d, m3) << 48);
}

[[nodiscard]] HWY_ATTR VELORI_AINLINE uint64_t prefix_xor64(uint64_t bitmask) noexcept {
#if defined(HWY_NATIVE_AES) && HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    if constexpr (hn::MaxLanes(hn::CappedTag<uint8_t, 64>()) >= 32) {
        const hn::FixedTag<uint64_t, 2> d64;
        return hn::GetLane(hn::CLMulLower(hn::Set(d64, bitmask), hn::Set(d64, ~uint64_t{0})));
    }
#endif
    return prefix_xor64_swar(bitmask);
}

[[nodiscard]] HWY_ATTR VELORI_AINLINE uint64_t prefix_xor_64(
    uint64_t bits, uint64_t& carry) noexcept {
    const uint64_t x = prefix_xor64(bits) ^ carry;
    carry = uint64_t{0} - (x >> 63);
    return x;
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

template <typename D, typename V>
[[nodiscard]] HWY_ATTR VELORI_AINLINE const char* find_byte_in_block(D d, const char* buf, V needle) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const auto bytes = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf));
    const auto hits = hn::Eq(bytes, needle);
    return hn::AllFalse(d, hits) ? nullptr : buf + hn::FindKnownFirstTrue(d, hits);
}

[[nodiscard]] HWY_ATTR VELORI_AINLINE const char* find_nearby_byte(
    const char* first, const char* end, char needle) noexcept {
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::FixedTag<uint8_t, 16> d;
    if (end - first >= 16) {
        const auto next = hn::Set(d, static_cast<uint8_t>(needle));
        if (const auto* match = find_byte_in_block(d, first, next)) return match;
        first += 16;
    }
#endif
    return static_cast<const char*>(std::memchr(first, needle, static_cast<size_t>(end - first)));
}

[[nodiscard]] HWY_ATTR inline size_t find_byte(const char* buf, size_t len, char target) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto vt = hn::Set(d, static_cast<uint8_t>(target));
    size_t idx = 0;
    while (idx + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + idx));
        const auto m = hn::Eq(v, vt);
        if (!hn::AllFalse(d, m)) return idx + static_cast<size_t>(hn::FindKnownFirstTrue(d, m));
        idx += N;
    }
    const hn::CappedTag<uint8_t, 16> d16;
    const size_t N16 = hn::Lanes(d16);
    if (N16 < N) {
        const auto vt16 = hn::Set(d16, static_cast<uint8_t>(target));
        while (idx + N16 <= len) {
            if (const auto* match = find_byte_in_block(d16, buf + idx, vt16))
                return idx + static_cast<size_t>(match - (buf + idx));
            idx += N16;
        }
    }
    for (; idx < len; ++idx) {
        if (buf[idx] == target) return idx;
    }
    return len;
}

[[nodiscard]] HWY_ATTR inline size_t find_byte2(const char* buf, size_t len, char c0, char c1) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v0 = hn::Set(d, static_cast<uint8_t>(c0));
    const auto v1 = hn::Set(d, static_cast<uint8_t>(c1));
    size_t idx = 0;
    while (idx + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + idx));
        const auto m = hn::Or(hn::Eq(v, v0), hn::Eq(v, v1));
        if (!hn::AllFalse(d, m)) return idx + static_cast<size_t>(hn::FindKnownFirstTrue(d, m));
        idx += N;
    }
    for (; idx < len; ++idx) {
        if (buf[idx] == c0 || buf[idx] == c1) return idx;
    }
    return len;
}

[[nodiscard]] HWY_ATTR inline size_t find_byte4(
    const char* buf, size_t len, char c0, char c1, char c2, char c3) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v0 = hn::Set(d, static_cast<uint8_t>(c0));
    const auto v1 = hn::Set(d, static_cast<uint8_t>(c1));
    const auto v2 = hn::Set(d, static_cast<uint8_t>(c2));
    const auto v3 = hn::Set(d, static_cast<uint8_t>(c3));
    size_t idx = 0;
    while (idx + N <= len) {
        const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf + idx));
        const auto m = hn::Or(hn::Or(hn::Eq(v, v0), hn::Eq(v, v1)),
                              hn::Or(hn::Eq(v, v2), hn::Eq(v, v3)));
        if (!hn::AllFalse(d, m)) return idx + static_cast<size_t>(hn::FindKnownFirstTrue(d, m));
        idx += N;
    }
    for (; idx < len; ++idx) {
        const char c = buf[idx];
        if (c == c0 || c == c1 || c == c2 || c == c3) return idx;
    }
    return len;
}

template <bool Copy, uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] VELORI_AINLINE size_t scan_short_tail(
    const char* src, size_t rem, char* dst) noexcept {
    if (rem >= 8u) {
        uint64_t head = 0, tail = 0;
        std::memcpy(&head, src, 8u);
        std::memcpy(&tail, src + rem - 8u, 8u);
        if (((special_or_hi_bits_u64<CtrlLimit, Stop0, Stop1>(head) |
              special_or_hi_bits_u64<CtrlLimit, Stop0, Stop1>(tail)) &
             0x8080808080808080ULL) == 0) [[likely]] {
            if constexpr (Copy) {
                std::memcpy(dst, src, 8u);
                std::memcpy(dst + rem - 8u, src + rem - 8u, 8u);
            }
            return rem;
        }
    } else if (rem >= 4u) {
        uint32_t head = 0, tail = 0;
        std::memcpy(&head, src, 4u);
        std::memcpy(&tail, src + rem - 4u, 4u);
        if (((special_or_hi_bits_u32<CtrlLimit, Stop0, Stop1>(head) |
              special_or_hi_bits_u32<CtrlLimit, Stop0, Stop1>(tail)) &
             0x80808080u) == 0) [[likely]] {
            if constexpr (Copy) {
                std::memcpy(dst, src, 4u);
                std::memcpy(dst + rem - 4u, src + rem - 4u, 4u);
            }
            return rem;
        }
    }
    size_t i = 0;
    for (; i < rem; ++i) {
        const auto byte = static_cast<uint8_t>(src[i]);
        if (byte < CtrlLimit || byte == Stop0 || byte == Stop1) break;
        if constexpr (Copy) dst[i] = static_cast<char>(byte);
    }
    return i;
}

// Generic prefix scanner/copier stopping on `< CtrlLimit`, `== Stop0`, or `== Stop1`.
// When `Copy == true` and `len >= 16`, `out` must have `>= 64B` writable tail slack (`ByteSink`).
template <bool Copy, uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] HWY_ATTR VELORI_AINLINE size_t scan_escaped_prefix(
    const char* buf, size_t len, char* out) noexcept {
    if (len < 16u) [[likely]] {
        return scan_short_tail<Copy, CtrlLimit, Stop0, Stop1>(buf, len, out);
    }
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const auto* input = reinterpret_cast<const uint8_t*>(buf);
    const hn::CappedTag<uint8_t, 64> d;
    const size_t lanes = hn::Lanes(d);
    if (len >= lanes) {
        const auto v_ctrl = hn::Set(d, CtrlLimit);
        const auto v_s0   = hn::Set(d, Stop0);
        const auto v_s1   = hn::Set(d, Stop1);
        for (; len - i >= lanes; i += lanes) {
            const auto v = hn::LoadU(d, input + i);
            auto mask = hn::Or(hn::Eq(v, v_s0), hn::Eq(v, v_s1));
            if constexpr (CtrlLimit > 0) mask = hn::Or(mask, hn::Lt(v, v_ctrl));
            if (!hn::AllFalse(d, mask)) {
                const auto first = static_cast<size_t>(hn::FindKnownFirstTrue(d, mask));
                if constexpr (Copy) hn::StoreU(v, d, reinterpret_cast<uint8_t*>(out + i));
                return i + first;
            }
            if constexpr (Copy) hn::StoreU(v, d, reinterpret_cast<uint8_t*>(out + i));
        }
    }
    const hn::CappedTag<uint8_t, 16> d16;
    const size_t lanes16 = hn::Lanes(d16);
    if (lanes16 < lanes) {
        const auto v_ctrl16 = hn::Set(d16, CtrlLimit);
        const auto v_s016   = hn::Set(d16, Stop0);
        const auto v_s116   = hn::Set(d16, Stop1);
        for (; len - i >= lanes16; i += lanes16) {
            const auto v = hn::LoadU(d16, input + i);
            auto mask = hn::Or(hn::Eq(v, v_s016), hn::Eq(v, v_s116));
            if constexpr (CtrlLimit > 0) mask = hn::Or(mask, hn::Lt(v, v_ctrl16));
            if (!hn::AllFalse(d16, mask)) {
                const auto first = static_cast<size_t>(hn::FindKnownFirstTrue(d16, mask));
                if constexpr (Copy) hn::StoreU(v, d16, reinterpret_cast<uint8_t*>(out + i));
                return i + first;
            }
            if constexpr (Copy) hn::StoreU(v, d16, reinterpret_cast<uint8_t*>(out + i));
        }
    }
#endif
    return i + scan_short_tail<Copy, CtrlLimit, Stop0, Stop1>(buf + i, len - i, Copy ? (out + i) : nullptr);
}

HWY_AFTER_NAMESPACE();

} // namespace detail

using detail::ascii_prefix;
using detail::find_byte;
using detail::find_byte2;
using detail::find_byte4;
using detail::find_nearby_byte;
using detail::mask_bits_4x16;
using detail::mask_bits_u64;
using detail::prefix_xor64;
using detail::prefix_xor_64;
using detail::scan_escaped_prefix;
using detail::target_name;

// Common identifier character class (`[A-Za-z0-9_-]`) shared across config/markup grammars.
[[nodiscard]] constexpr bool is_ident_char(char c) noexcept {
    return (static_cast<uint8_t>((c | 0x20) - 'a') <= 25u)
        | (static_cast<uint8_t>(c - '0') <= 9u) | (c == '_') | (c == '-');
}

[[nodiscard]] VELORI_AINLINE size_t ident_prefix(std::string_view text) noexcept {
    return detail::ascii_prefix<is_ident_char>(text);
}

[[nodiscard]] VELORI_AINLINE bool fast_eq(std::string_view a, std::string_view b) noexcept {
    return velori::detail::fast_eq(a, b);
}

} // namespace velori::simd
