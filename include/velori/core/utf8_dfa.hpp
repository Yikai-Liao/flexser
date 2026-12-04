// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/utf8_dfa.hpp — UTF-8 validation with Highway and a scalar fallback
// ----------------------------------------------------------------------------
// Highway skips ASCII blocks and checks the byte ranges in RFC 3629.
// The shift-table DFA returns exact error offsets, handles truncation and
// serves as the reference for differential tests.
// ============================================================================

#include "macros.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include <hwy/highway.h>

namespace velori::utf8 {

inline constexpr uint32_t kAccept = 0u;
inline constexpr uint32_t kError  = 6u; // Premultiplied error state

// Shift-based UTF-8 DFA table (states premultiplied by 6 bits: 0, 6, 12, 18, 24, 30, 36, 42, 48).
// Packing 9 states x 6 bits = 54 bits per byte entry (`uint64_t[256]`, 2 KiB L1-resident).
// State meanings:
//   0  = Accept (start of codepoint)
//   6  = Error  (absorbing sink)
//   12 = Tail1  (expects 1 continuation byte `[80..BF]`)
//   18 = Tail2  (expects 2 continuation bytes `[80..BF]`)
//   24 = Tail3  (expects 3 continuation bytes `[80..BF]`)
//   30 = E0     (expects `[A0..BF]` then 1 continuation)
//   36 = ED     (expects `[80..9F]` then 1 continuation — rejects UTF-16 surrogates!)
//   42 = F0     (expects `[90..BF]` then 2 continuations — rejects overlong 4B!)
//   48 = F4     (expects `[80..8F]` then 2 continuations — rejects `> U+10FFFF`!)
inline constexpr auto kUtf8Dfa = []() constexpr {
    std::array<uint64_t, 256> tbl{};
    auto set_tr = [&](uint8_t b, uint32_t from_st, uint32_t to_st) constexpr {
        tbl[b] &= ~(uint64_t{0x3F} << from_st);
        tbl[b] |= (static_cast<uint64_t>(to_st) << from_st);
    };
    for (int i = 0; i < 256; ++i) {
        const auto b = static_cast<uint8_t>(i);
        // Initialize all 9 states to `kError` (6)
        uint64_t row = 0;
        for (uint32_t s = 0; s <= 48; s += 6) row |= (uint64_t{kError} << s);
        tbl[b] = row;

        if (b <= 0x7Fu) {
            set_tr(b, 0, 0);
        } else if (b >= 0x80u && b <= 0xBFu) {
            set_tr(b, 12, 0);
            set_tr(b, 18, 12);
            set_tr(b, 24, 18);
            if (b >= 0xA0u) set_tr(b, 30, 12); // E0: A0..BF
            if (b <= 0x9Fu) set_tr(b, 36, 12); // ED: 80..9F
            if (b >= 0x90u) set_tr(b, 42, 18); // F0: 90..BF
            if (b <= 0x8Fu) set_tr(b, 48, 18); // F4: 80..8F
        } else if (b >= 0xC2u && b <= 0xDFu) {
            set_tr(b, 0, 12);
        } else if (b == 0xE0u) {
            set_tr(b, 0, 30);
        } else if ((b >= 0xE1u && b <= 0xECu) || (b >= 0xEEu && b <= 0xEFu)) {
            set_tr(b, 0, 18);
        } else if (b == 0xEDu) {
            set_tr(b, 0, 36);
        } else if (b == 0xF0u) {
            set_tr(b, 0, 42);
        } else if (b >= 0xF1u && b <= 0xF3u) {
            set_tr(b, 0, 24);
        } else if (b == 0xF4u) {
            set_tr(b, 0, 48);
        }
    }
    return tbl;
}();

[[nodiscard]] constexpr uint32_t step(uint32_t s, uint8_t b) noexcept {
    return static_cast<uint32_t>((kUtf8Dfa[b] >> s) & 0x3Fu);
}

// Reference scalar validator (Retained Copy verified differentially against `valid_up_to`).
[[nodiscard]] inline size_t valid_up_to_scalar(const uint8_t* buf, size_t len) noexcept {
    uint32_t s = kAccept;
    size_t last_accept = 0;
    for (size_t i = 0; i < len; ++i) {
        s = step(s, buf[i]);
        if (s == kError) return last_accept;
        if (s == kAccept) last_accept = i + 1;
    }
    return last_accept;
}

namespace detail {

// Count bytes in whole words that contain only ASCII at or above First.
template <uint8_t First = 0>
[[nodiscard]] VELORI_AINLINE size_t ascii_block_prefix(const uint8_t* buf, size_t len) noexcept {
    static_assert(First < 0x80);
    constexpr uint64_t lower = 0x0101010101010101ULL * First;
    constexpr uint64_t high_bits = 0x8080808080808080ULL;
    size_t i = 0;
    for (; len - i >= 8; i += 8) {
        const auto word = velori::detail::load_u64_le(buf + i);
        if (((word | (word - lower)) & high_bits) != 0) break;
    }
    return i;
}

HWY_BEFORE_NAMESPACE();

[[nodiscard]] HWY_ATTR inline size_t valid_up_to_simd(const uint8_t* buf, size_t len) noexcept {
#if HWY_TARGET == HWY_SCALAR
    size_t i = 0;
    auto continuation = [](uint8_t b) { return (b & 0xc0u) == 0x80u; };
    for (;;) {
        i += ascii_block_prefix(buf + i, len - i);
        if (len - i < 36) break;

        // Each split can move past up to three continuation bytes.
        size_t middle = 16, end = 32;
        while (middle < 20 && continuation(buf[i + middle])) ++middle;
        while (end < 36 && continuation(buf[i + end])) ++end;
        if (middle == 20 || end == 36) break;

        uint32_t left = kAccept, right = kAccept;
        size_t a = i, b = i + middle;
        const auto middle_pos = b;
        const auto end_pos = i + end;
        for (; a < middle_pos && b < end_pos; ++a, ++b) {
            left = step(left, buf[a]);
            right = step(right, buf[b]);
        }
        for (; a < middle_pos; ++a) left = step(left, buf[a]);
        for (; b < end_pos; ++b) right = step(right, buf[b]);
        if (left != kAccept || right != kAccept) break;
        i = end_pos;
    }
    return i + valid_up_to_scalar(buf + i, len - i);
#else
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t lanes = hn::Lanes(d);
    const auto ascii = hn::Set(d, 0x80u);
    const auto load = [&](size_t pos) HWY_ATTR { return hn::LoadU(d, buf + pos); };
    size_t i = 0;
    for (; len - i >= 4 * lanes; i += 4 * lanes) {
        const auto joined = hn::Or(hn::Or(load(i), load(i + lanes)),
                                   hn::Or(load(i + 2 * lanes), load(i + 3 * lanes)));
        if (!hn::AllTrue(d, hn::Lt(joined, ascii))) break;
    }
    for (; len - i >= lanes && hn::AllTrue(d, hn::Lt(load(i), ascii)); i += lanes) {}
    if (i == len) return i;

    if (i < 3) {
        uint32_t state = kAccept;
        size_t accepted = i;
        for (; i < len && (i < 3 || state != kAccept); ++i) {
            state = step(state, buf[i]);
            if (state == kError) return accepted;
            if (state == kAccept) accepted = i + 1;
        }
        if (i == len) return accepted;
    }

    const auto b_c0 = hn::Set(d, 0xc0u);
    // Each lead requires continuations at the next one, two, or three positions.
    for (; len - i >= lanes; i += lanes) {
        const auto bytes = load(i);
        if (buf[i - 1] < 0x80 && hn::AllTrue(d, hn::Lt(bytes, ascii))) continue;
        const auto previous = load(i - 1);
        const auto required = hn::Or(hn::Ge(previous, b_c0),
            hn::Or(hn::Ge(load(i - 2), hn::Set(d, 0xe0u)), hn::Ge(load(i - 3), hn::Set(d, 0xf0u))));
        const auto actual = hn::Eq(hn::And(bytes, b_c0), ascii);
        if (!hn::AllFalse(d, hn::Xor(required, actual))) break;
        const auto invalid_lead = hn::Or(hn::Gt(bytes, hn::Set(d, 0xf4u)),
                                        hn::And(hn::Ge(bytes, b_c0), hn::Lt(bytes, hn::Set(d, 0xc2u))));
        const auto low = hn::Or(hn::And(hn::Eq(previous, hn::Set(d, 0xe0u)), hn::Lt(bytes, hn::Set(d, 0xa0u))),
                                hn::And(hn::Eq(previous, hn::Set(d, 0xf0u)), hn::Lt(bytes, hn::Set(d, 0x90u))));
        const auto high = hn::Or(hn::And(hn::Eq(previous, hn::Set(d, 0xedu)), hn::Ge(bytes, hn::Set(d, 0xa0u))),
                                 hn::And(hn::Eq(previous, hn::Set(d, 0xf4u)), hn::Ge(bytes, hn::Set(d, 0x90u))));
        if (!hn::AllFalse(d, hn::Or(invalid_lead, hn::Or(low, high)))) break;
    }
    // Revisit the last code point to diagnose truncation or a failed block.
    do { --i; } while (i != 0 && (buf[i] & 0xc0u) == 0x80u);
    return i + valid_up_to_scalar(buf + i, len - i);
#endif
}

HWY_AFTER_NAMESPACE();

} // namespace detail

[[nodiscard]] inline size_t valid_up_to(std::string_view sv) noexcept {
    return detail::valid_up_to_simd(reinterpret_cast<const uint8_t*>(sv.data()), sv.size());
}

[[nodiscard]] inline bool validate(std::string_view sv, size_t* err_offset = nullptr) noexcept {
    const size_t ok = valid_up_to(sv);
    if (ok == sv.size()) return true;
    if (err_offset) *err_offset = ok;
    return false;
}

} // namespace velori::utf8
