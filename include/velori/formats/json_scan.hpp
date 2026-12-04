// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// formats/json_scan.hpp — Highway Stage-1 Structural Indexer & JSON Primitives
// ----------------------------------------------------------------------------
// Shared Stage-1 bitmask foundation consumed by BOTH `json::parse` (16B Tape
// DOM) and `json::read_direct<T>` (Zero-Tape Direct Struct Serde).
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
#include <string>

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

// Unrolled popcount-bounded bitmask unpacker (requires >= 8 elements slack past end, reserved as len + 64u).
[[nodiscard]] VELORI_AINLINE uint32_t* unpack_bits_2way(
    uint32_t* out, uint64_t bits, uint32_t base_idx) noexcept {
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

// Index punctuation, both ends of strings, and the start of each unquoted token.
[[nodiscard]] HWY_ATTR VELORI_AINLINE uint64_t index_json_block64(
    const uint8_t* ptr, uint64_t valid_mask,
    uint64_t& prev_in_q, uint64_t& prev_esc, uint64_t& prev_scalar,
    uint64_t& any_bs, uint64_t& unescaped_ctrl_in_q, uint64_t& any_non_ascii) noexcept {
    namespace hn = hwy::HWY_NAMESPACE;
#if HWY_TARGET == HWY_SCALAR
    uint64_t dq = 0, bs = 0, st = 0, ws = 0, ctrl = 0;
    for (uint32_t i = 0; i < 64u; ++i) {
        if (((valid_mask >> i) & 1ULL) == 0) break;
        const uint8_t b = ptr[i];
        const uint64_t bit = uint64_t{1} << i;
        if (b == '"') dq |= bit;
        else if (b == '\\') bs |= bit;
        else if (b == '{' || b == '}' || b == '[' || b == ']' || b == ':' || b == ',') st |= bit;
        if (is_json_whitespace(static_cast<char>(b))) ws |= bit;
        if (b < 0x20u) ctrl |= bit;
        if (b >= 0x80u) any_non_ascii = 1ULL;
    }
#else
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_dq   = hn::Set(d, uint8_t('"'));
    const auto v_bs   = hn::Set(d, uint8_t('\\'));
    const auto v_ctrl = hn::Set(d, 0x20u);
    const auto v_80   = hn::Set(d, 0x80u);
    const auto v_0f   = hn::Set(d, 0x0Fu);
    const auto v_zero = hn::Zero(d);
    // The low bits identify the six punctuation characters. Bits 4 and 5
    // encode space and the three control bytes accepted by is_json_whitespace.
    const auto lut_lo = hn::Dup128VecFromValues(d, 16,0,0,0,0,0,0,0,0,32, 33,2,4,40, 0,0);
    const auto lut_hi = hn::Dup128VecFromValues(d, 32,0,20,1,0,10,0,10, 0,0,0,0,0,0,0,0);

    uint64_t dq = 0, bs = 0, st = 0, ws = 0, ctrl = 0;
    for (size_t off = 0; off < 64u; off += N) {
        const auto v = hn::LoadU(d, ptr + off);
        dq |= simd::mask_bits_u64(d, hn::Eq(v, v_dq)) << off;
        bs |= simd::mask_bits_u64(d, hn::Eq(v, v_bs)) << off;
        const auto c = hn::And(hn::TableLookupBytes(lut_lo, hn::And(v, v_0f)),
                               hn::TableLookupBytes(lut_hi, hn::ShiftRight<4>(v)));
        st |= simd::mask_bits_u64(d, hn::Ne(hn::And(c, v_0f), v_zero)) << off;
        ws |= simd::mask_bits_u64(d, hn::Gt(c, v_0f)) << off;
        ctrl |= simd::mask_bits_u64(d, hn::Lt(v, v_ctrl)) << off;
        if (!hn::AllTrue(d, hn::Lt(v, v_80))) any_non_ascii = 1ULL;
    }
    dq   &= valid_mask;
    bs   &= valid_mask;
    st   &= valid_mask;
    ctrl &= valid_mask;
#endif
    any_bs |= bs;
    const uint64_t udq = simd::json_unescaped_quotes_64(dq, bs, prev_esc);
    const uint64_t inq = simd::prefix_xor_64(udq, prev_in_q);
    unescaped_ctrl_in_q |= (ctrl & (inq & ~udq));
    const uint64_t scalar = valid_mask & ~(st | ws | inq | udq);
    const uint64_t starts = scalar & ~((scalar << 1) | prev_scalar);
    prev_scalar = scalar >> 63;
    return udq | (st & ~inq) | starts;
}

[[nodiscard]] HWY_ATTR VELORI_AINLINE uint32_t* store_json_offsets(
    uint32_t* out, uint64_t bits, uint32_t base) noexcept {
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
    // Up to 32 offsets fit in the first two stores.
    if (count > 32) {
        hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<2>(offsets))), d32, out + 32);
        hn::StoreU(hn::Add(starts, hn::PromoteTo(d32, hn::ExtractBlock<3>(offsets))), d32, out + 48);
    }
    return out + count;
#else
    return unpack_bits_2way(out, bits, base);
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
    const char* buf, size_t len, uint32_t* out_start) noexcept {
    uint32_t* out = out_start;
    uint64_t prev_in_q = 0, prev_esc = 0, prev_scalar = 0, any_bs = 0, ctrl_in_q = 0, non_ascii = 0;
    size_t idx = 0;
    for (; idx + 64u <= len; idx += 64u) {
        const uint64_t bits = index_json_block64(
            reinterpret_cast<const uint8_t*>(buf + idx), ~uint64_t{0},
            prev_in_q, prev_esc, prev_scalar, any_bs, ctrl_in_q, non_ascii);
        out = store_json_offsets(out, bits, static_cast<uint32_t>(idx));
    }
    if (idx < len) {
        alignas(64) uint8_t tail[64]{};
        const size_t rem = len - idx;
        std::memcpy(tail, buf + idx, rem);
        const uint64_t valid = (uint64_t{1} << rem) - 1u;
        uint64_t bits = index_json_block64(tail, valid, prev_in_q, prev_esc, prev_scalar, any_bs, ctrl_in_q, non_ascii);
        while (bits != 0) {
            *out++ = static_cast<uint32_t>(idx) + static_cast<uint32_t>(std::countr_zero(bits));
            bits &= bits - 1ULL;
        }
    }
    // Keep a zero-length span at EOF for the cursor's scalar reader.
    out[0] = out[1] = static_cast<uint32_t>(len);
    return Stage1Result{
        static_cast<size_t>(out - out_start),
        any_bs != 0,
        prev_in_q != 0,
        ctrl_in_q != 0,
        non_ascii != 0
    };
}

HWY_AFTER_NAMESPACE();

struct JsonScratch {
    velori::PodBuffer<uint32_t> offsets;

    void release_if_oversized() noexcept {
        offsets.shrink_if_huge(1024u * 1024u); // 4 MiB TLS ceiling
    }
};

inline JsonScratch& tls_json_scratch() noexcept {
    thread_local JsonScratch sc;
    return sc;
}

[[nodiscard]] VELORI_AINLINE NodeKind classify_json_scalar(std::string_view token) noexcept {
    if (token.empty()) return NodeKind::Text;
    switch (token.front()) {
        case 'n': return velori::detail::fast_eq(token, "null") ? NodeKind::Null : NodeKind::Text;
        case 't': return velori::detail::fast_eq(token, "true") ? NodeKind::Bool : NodeKind::Text;
        case 'f': return velori::detail::fast_eq(token, "false") ? NodeKind::Bool : NodeKind::Text;
        default: break;
    }
    switch (num::classify_rfc8259_number(token.data(), token.size())) {
        case num::NumLexKind::Int: return NodeKind::Int;
        case num::NumLexKind::Float: return NodeKind::Float;
        default: return NodeKind::Text;
    }
}

} // namespace detail
} // namespace velori::json
