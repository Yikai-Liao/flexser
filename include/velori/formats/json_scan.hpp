// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json_scan.hpp — Highway Stage-1 Structural Indexer
// ----------------------------------------------------------------------------
// Deferred-reduction Stage-1 bitmask scanner:
//   - Accumulates non-ASCII (`>= 0x80`) in a vector register across the entire
//     document (`1` horizontal check per document instead of `4` per 64B).
//   - Skips backslash (`\`) and control (`< 0x20`) bitmask extractions whenever
//     a 64B block contains none (`hn::AllFalse` across OR-ed 4x16B masks),
//     cutting NEON horizontal reductions (`BitsFromMask`) in half!
// ============================================================================

#include "../core/arena.hpp"
#include "../core/escape.hpp"
#include "../core/numbers.hpp"
#include "../core/result.hpp"
#include "../core/simd_scan.hpp"
#include "../core/tape.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <hwy/highway.h>

namespace velori::json {

struct ParseOptions {
    bool validate_utf8 = true;
    uint32_t max_depth = 512;
};

namespace detail {

[[nodiscard]] constexpr bool is_json_whitespace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] VELORI_AINLINE uint32_t* unpack_bits_4way(
    uint32_t* __restrict out, uint64_t bits, uint32_t base_idx) noexcept {
    if (bits == 0) return out;
    uint32_t* const next_out = out + static_cast<uint32_t>(std::popcount(bits));
    while (bits != 0) {
        out[0] = base_idx + static_cast<uint32_t>(std::countr_zero(bits)); bits &= bits - 1ULL;
        out[1] = base_idx + static_cast<uint32_t>(std::countr_zero(bits)); bits &= bits - 1ULL;
        out[2] = base_idx + static_cast<uint32_t>(std::countr_zero(bits)); bits &= bits - 1ULL;
        out[3] = base_idx + static_cast<uint32_t>(std::countr_zero(bits)); bits &= bits - 1ULL;
        out += 4;
    }
    return next_out;
}

HWY_BEFORE_NAMESPACE();

[[nodiscard]] HWY_ATTR VELORI_AINLINE uint32_t* store_json_offsets(
    uint32_t* __restrict out, uint64_t bits, uint32_t base) noexcept {
#if HWY_ARCH_X86 && HWY_TARGET <= HWY_AVX3_DL
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::FixedTag<uint8_t, 64> d8;
    const hn::FixedTag<uint32_t, 16> d32;
    const auto count = std::popcount(bits);
    const auto offsets = hn::Compress(hn::Iota(d8, 0),
        hn::LoadMaskBits(d8, reinterpret_cast<const uint8_t*>(&bits)));
    const auto starts = hn::Set(d32, base);
    hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<0>(offsets))), d32, out);
    hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<1>(offsets))), d32, out + 16);
    if (count > 32) {
        hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<2>(offsets))), d32, out + 32);
        hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<3>(offsets))), d32, out + 48);
    }
    return out + count;
#else
    return unpack_bits_4way(out, bits, base);
#endif
}

struct Stage1Result {
    size_t count = 0;
    bool has_backslash = false;
    bool unclosed_quote = false;
    bool control_in_string = false;
    bool has_non_ascii = false;
};

[[nodiscard]] HWY_ATTR inline Stage1Result extract_json_tokens(
    const char* buf, size_t len, uint32_t* __restrict out_start) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
    uint32_t* __restrict out = out_start;
    uint64_t prev_in_q = 0, prev_esc = 0, prev_scalar = 0, any_bs = 0, ctrl_in_q = 0;
    bool has_non_ascii = false;
    size_t idx = 0;

#if HWY_TARGET != HWY_SCALAR
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_dq   = hn::Set(d, uint8_t('"'));
    const auto v_bs   = hn::Set(d, uint8_t('\\'));
    const auto v_sp   = hn::Set(d, uint8_t(' '));
    const auto v_ctrl = hn::Set(d, 0x20u);
    const auto v_80   = hn::Set(d, 0x80u);
    const auto v_0f   = hn::Set(d, 0x0Fu);
    const auto v_zero = hn::Zero(d);
    const auto lut_lo = hn::Dup128VecFromValues(d, 16,0,0,0,0,0,0,0,0,32, 33,2,4,40, 0,0);
    const auto lut_hi = hn::Dup128VecFromValues(d, 32,0,20,1,0,10,0,10, 0,0,0,0,0,0,0,0);
    auto v_any_bytes = v_zero;

    auto classify_64 = [&](const uint8_t* ptr, uint64_t valid_mask) __attribute__((always_inline)) -> uint64_t {
        uint64_t dq = 0, bs = 0, st = 0, ws = 0, ctrl = 0;
        if constexpr (!HWY_HAVE_SCALABLE && hn::MaxLanes(d) == 16) {
            const auto v0 = hn::LoadU(d, ptr + 0);
            const auto v1 = hn::LoadU(d, ptr + 16);
            const auto v2 = hn::LoadU(d, ptr + 32);
            const auto v3 = hn::LoadU(d, ptr + 48);
            v_any_bytes = hn::Or(v_any_bytes, hn::Or(hn::Or(v0, v1), hn::Or(v2, v3)));

            dq = simd::mask_bits_4x16(d, hn::Eq(v0, v_dq), hn::Eq(v1, v_dq), hn::Eq(v2, v_dq), hn::Eq(v3, v_dq));

            const auto m_bs0 = hn::Eq(v0, v_bs), m_bs1 = hn::Eq(v1, v_bs);
            const auto m_bs2 = hn::Eq(v2, v_bs), m_bs3 = hn::Eq(v3, v_bs);
            if (!hn::AllFalse(d, hn::Or(hn::Or(m_bs0, m_bs1), hn::Or(m_bs2, m_bs3)))) [[unlikely]] {
                bs = simd::mask_bits_4x16(d, m_bs0, m_bs1, m_bs2, m_bs3);
            }

            const auto c0 = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v0, v_0f)), hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v0)));
            const auto c1 = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v1, v_0f)), hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v1)));
            const auto c2 = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v2, v_0f)), hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v2)));
            const auto c3 = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v3, v_0f)), hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v3)));

            st = simd::mask_bits_4x16(
                d, hn::Ne(hn::And(c0, v_0f), v_zero), hn::Ne(hn::And(c1, v_0f), v_zero),
                hn::Ne(hn::And(c2, v_0f), v_zero), hn::Ne(hn::And(c3, v_0f), v_zero));

            const auto lt0 = hn::Lt(v0, v_ctrl), lt1 = hn::Lt(v1, v_ctrl);
            const auto lt2 = hn::Lt(v2, v_ctrl), lt3 = hn::Lt(v3, v_ctrl);
            if (hn::AllFalse(d, hn::Or(hn::Or(lt0, lt1), hn::Or(lt2, lt3)))) [[likely]] {
                const auto sp0 = hn::Eq(v0, v_sp), sp1 = hn::Eq(v1, v_sp);
                const auto sp2 = hn::Eq(v2, v_sp), sp3 = hn::Eq(v3, v_sp);
                if (!hn::AllFalse(d, hn::Or(hn::Or(sp0, sp1), hn::Or(sp2, sp3)))) {
                    ws = simd::mask_bits_4x16(d, sp0, sp1, sp2, sp3);
                }
            } else {
                ws = simd::mask_bits_4x16(d, hn::Gt(c0, v_0f), hn::Gt(c1, v_0f), hn::Gt(c2, v_0f), hn::Gt(c3, v_0f));
                if ((dq | prev_in_q) != 0) {
                    ctrl = simd::mask_bits_4x16(d, lt0, lt1, lt2, lt3);
                }
            }
        } else {
            for (size_t off = 0; off < 64u; off += N) {
                const auto v = hn::LoadU(d, ptr + off);
                v_any_bytes = hn::Or(v_any_bytes, v);
                dq |= simd::mask_bits_u64(d, hn::Eq(v, v_dq)) << off;
                const auto m_bs = hn::Eq(v, v_bs);
                if (!hn::AllFalse(d, m_bs)) [[unlikely]] bs |= simd::mask_bits_u64(d, m_bs) << off;
                const auto c = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v, v_0f)),
                                       hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v)));
                st |= simd::mask_bits_u64(d, hn::Ne(hn::And(c, v_0f), v_zero)) << off;
                ws |= simd::mask_bits_u64(d, hn::Gt(c, v_0f)) << off;
                const auto m_lt = hn::Lt(v, v_ctrl);
                if (!hn::AllFalse(d, m_lt)) ctrl |= simd::mask_bits_u64(d, m_lt) << off;
            }
        }
        dq &= valid_mask;
        bs &= valid_mask;
        st &= valid_mask;
        ctrl &= valid_mask;
        any_bs |= bs;
        const uint64_t udq = simd::unescaped_mask64(dq, bs, prev_esc);
        const uint64_t inq = simd::prefix_xor_64(udq, prev_in_q);
        ctrl_in_q |= (ctrl & (inq & ~udq));
        const uint64_t scalar = valid_mask & ~(st | ws | inq | udq);
        const uint64_t starts = scalar & ~((scalar << 1) | prev_scalar);
        prev_scalar = scalar >> 63;
        return udq | (st & ~inq) | starts;
    };

    for (; idx + 64u <= len; idx += 64u) {
        const uint64_t bits = classify_64(reinterpret_cast<const uint8_t*>(buf + idx), ~uint64_t{0});
        out = store_json_offsets(out, bits, static_cast<uint32_t>(idx));
    }
    if (idx < len) {
        alignas(64) uint8_t tail[64]{};
        const size_t rem = len - idx;
        std::memcpy(tail, buf + idx, rem);
        const uint64_t valid = (uint64_t{1} << rem) - 1u;
        uint64_t bits = classify_64(tail, valid);
        while (bits != 0) {
            *out++ = static_cast<uint32_t>(idx) + static_cast<uint32_t>(std::countr_zero(bits));
            bits &= bits - 1ULL;
        }
    }
    has_non_ascii = !hn::AllTrue(d, hn::Lt(v_any_bytes, v_80));
#else
    for (; idx < len; idx += 64u) {
        const size_t rem = (len - idx < 64u) ? (len - idx) : 64u;
        const uint64_t valid_mask = (rem == 64u) ? ~uint64_t{0} : ((uint64_t{1} << rem) - 1u);
        uint64_t dq = 0, bs = 0, st = 0, ws = 0, ctrl = 0;
        for (size_t i = 0; i < rem; ++i) {
            const auto b = static_cast<uint8_t>(buf[idx + i]);
            const uint64_t bit = uint64_t{1} << i;
            if (b == '"') dq |= bit;
            else if (b == '\\') bs |= bit;
            else if (b == '{' || b == '}' || b == '[' || b == ']' || b == ':' || b == ',') st |= bit;
            if (is_json_whitespace(static_cast<char>(b))) ws |= bit;
            if (b < 0x20u) ctrl |= bit;
            if (b >= 0x80u) has_non_ascii = true;
        }
        any_bs |= bs;
        const uint64_t udq = simd::unescaped_mask64(dq, bs, prev_esc);
        const uint64_t inq = simd::prefix_xor_64_swar(udq, prev_in_q);
        ctrl_in_q |= (ctrl & (inq & ~udq));
        const uint64_t scalar = valid_mask & ~(st | ws | inq | udq);
        const uint64_t starts = scalar & ~((scalar << 1) | prev_scalar);
        prev_scalar = scalar >> 63;
        uint64_t bits = udq | (st & ~inq) | starts;
        while (bits != 0) {
            *out++ = static_cast<uint32_t>(idx) + static_cast<uint32_t>(std::countr_zero(bits));
            bits &= bits - 1ULL;
        }
    }
#endif
    out[0] = out[1] = static_cast<uint32_t>(len);
    return Stage1Result{
        static_cast<size_t>(out - out_start),
        any_bs != 0,
        prev_in_q != 0,
        ctrl_in_q != 0,
        has_non_ascii
    };
}

HWY_AFTER_NAMESPACE();

struct JsonScratch {
    velori::PodBuffer<uint32_t> offsets;

    void release_if_oversized() noexcept {
        offsets.shrink_if_huge(1024u * 1024u);
    }
};

inline JsonScratch& tls_json_scratch() noexcept {
    thread_local JsonScratch sc;
    return sc;
}

[[nodiscard]] VELORI_AINLINE NodeKind classify_json_scalar(std::string_view token) noexcept {
    if (token.empty()) [[unlikely]] return NodeKind::Text;
    const char c0 = token[0];
    if (static_cast<uint8_t>(c0 - '0') <= 9u || c0 == '-') [[likely]] {
        switch (num::classify_strict_decimal(token.data(), token.size())) {
            case num::NumLexKind::Int:   return NodeKind::Int;
            case num::NumLexKind::Float: return NodeKind::Float;
            default:                     return NodeKind::Text;
        }
    }
    if (c0 == 't') return (token.size() == 4u && velori::detail::load_u32_le(token.data()) == velori::detail::load_u32_le("true")) ? NodeKind::Bool : NodeKind::Text;
    if (c0 == 'f') return velori::detail::fast_eq(token, "false") ? NodeKind::Bool : NodeKind::Text;
    if (c0 == 'n') return (token.size() == 4u && velori::detail::load_u32_le(token.data()) == velori::detail::load_u32_le("null")) ? NodeKind::Null : NodeKind::Text;
    return NodeKind::Text;
}

} // namespace detail
} // namespace velori::json
