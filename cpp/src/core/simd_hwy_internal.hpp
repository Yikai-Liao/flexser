// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// src/core/simd_hwy_internal.hpp — Private Google Highway Vector Kernels
// ----------------------------------------------------------------------------
// Included ONLY by `src/**/*.cpp` compilation units inside `libflexser`.
// ============================================================================

#include <flexser/core/macros.hpp>
#include <flexser/core/simd_scan.hpp>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wshift-count-overflow" // upstream highway.h template warning
#endif
#include <hwy/highway.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#elif defined(__PCLMUL__) && (defined(__x86_64__) || defined(_M_X64))
#include <immintrin.h>
#endif

namespace flexser::simd {
namespace hwy_detail {

HWY_BEFORE_NAMESPACE();

[[nodiscard]] inline const char* target_name_impl() noexcept {
    return hwy::TargetName(HWY_TARGET);
}

template <class D, class M>
[[nodiscard]] HWY_ATTR FLEXSER_AINLINE uint64_t mask_bits_u64(D d, M m) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
#if HWY_TARGET == HWY_SCALAR
    return hn::GetLane(hn::VecFromMask(d, m)) ? 1ULL : 0ULL;
#else
    if constexpr (hn::MaxLanes(d) <= 16) {
        uint16_t bits = 0;
        hn::StoreMaskBits(d, m, reinterpret_cast<uint8_t*>(&bits));
        return bits;
    } else {
        alignas(8) uint8_t bits[32]{};
        hn::StoreMaskBits(d, m, bits);
        return flexser::detail::load_u64_le(bits);
    }
#endif
}

template <class D, class M>
[[nodiscard]] HWY_ATTR FLEXSER_AINLINE uint64_t mask_bits_4x16(
    D d, M m0, M m1, M m2, M m3) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
#if HWY_TARGET != HWY_SCALAR
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    if constexpr (!HWY_HAVE_SCALABLE && hn::MaxLanes(d) == 16 &&
                  requires { hn::VecFromMask(d, m0).raw; }) {
        const uint8x16_t w = hn::Dup128VecFromValues(
            d, 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128).raw;
        const uint8x16_t b0 = vandq_u8(hn::VecFromMask(d, m0).raw, w);
        const uint8x16_t b1 = vandq_u8(hn::VecFromMask(d, m1).raw, w);
        const uint8x16_t b2 = vandq_u8(hn::VecFromMask(d, m2).raw, w);
        const uint8x16_t b3 = vandq_u8(hn::VecFromMask(d, m3).raw, w);
        const uint8x16_t q = vpaddq_u8(vpaddq_u8(b0, b1), vpaddq_u8(b2, b3));
        return vgetq_lane_u64(vreinterpretq_u64_u8(vpaddq_u8(q, q)), 0);
    }
#endif
    if constexpr (!HWY_HAVE_SCALABLE && hn::MaxLanes(d) == 16 && !HWY_ARCH_X86) {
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

[[nodiscard]] HWY_ATTR FLEXSER_AINLINE uint64_t prefix_xor64(uint64_t bitmask) noexcept {
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
    return static_cast<uint64_t>(vmull_p64(static_cast<poly64_t>(bitmask), ~static_cast<poly64_t>(0)));
#elif defined(__PCLMUL__) && (defined(__x86_64__) || defined(_M_X64))
    return static_cast<uint64_t>(_mm_cvtsi128_si64(
        _mm_clmulepi64_si128(_mm_cvtsi64_si128(static_cast<int64_t>(bitmask)), _mm_set1_epi64x(-1), 0)));
#elif defined(HWY_NATIVE_AES) && HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    if constexpr (!HWY_HAVE_SCALABLE && hn::MaxLanes(hn::CappedTag<uint8_t, 16>()) >= 16) {
        const hn::FixedTag<uint64_t, 2> d64;
        return hn::GetLane(hn::CLMulLower(hn::Set(d64, bitmask), hn::Set(d64, ~uint64_t{0})));
    }
    return prefix_xor64_swar(bitmask);
#else
    return prefix_xor64_swar(bitmask);
#endif
}

[[nodiscard]] HWY_ATTR FLEXSER_AINLINE uint64_t prefix_xor_64(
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

template <bool Copy, uint8_t CtrlLimit, uint8_t Stop0, uint8_t Stop1>
[[nodiscard]] HWY_ATTR FLEXSER_AINLINE size_t scan_escaped_prefix(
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


template <typename D, typename V>
[[nodiscard]] HWY_ATTR FLEXSER_AINLINE const char* find_byte_in_block(D d, const char* buf, V needle) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    const auto bytes = hn::LoadU(d, reinterpret_cast<const uint8_t*>(buf));
    const auto hits = hn::Eq(bytes, needle);
    return hn::AllFalse(d, hits) ? nullptr : buf + hn::FindKnownFirstTrue(d, hits);
}

HWY_AFTER_NAMESPACE();

} // namespace hwy_detail

using hwy_detail::ascii_prefix;
using hwy_detail::mask_bits_4x16;
using hwy_detail::mask_bits_u64;
using hwy_detail::prefix_xor64;
using hwy_detail::prefix_xor_64;
using hwy_detail::scan_escaped_prefix;

} // namespace flexser::simd
