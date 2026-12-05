// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#include "simd_hwy_internal.hpp"

#include <flexser/core/byte_sink.hpp>
#include <flexser/core/dsl.hpp>
#include <flexser/core/escape.hpp>
#include <flexser/core/numbers.hpp>
#include <flexser/core/staging.hpp>
#include <flexser/core/utf8_dfa.hpp>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstring>
#include <limits>

// ============================================================================
// 1. Highway SIMD Primitives (`flexser::simd`)
// ============================================================================
namespace flexser::simd {

const char* target_name() noexcept {
    return hwy_detail::target_name_impl();
}

HWY_BEFORE_NAMESPACE();

HWY_ATTR size_t find_byte(const char* buf, size_t len, char target) noexcept {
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
            if (const auto* match = hwy_detail::find_byte_in_block(d16, buf + idx, vt16))
                return idx + static_cast<size_t>(match - (buf + idx));
            idx += N16;
        }
    }
    for (; idx < len; ++idx) {
        if (buf[idx] == target) return idx;
    }
    return len;
}

HWY_ATTR size_t find_byte2(const char* buf, size_t len, char c0, char c1) noexcept {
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

HWY_ATTR size_t find_byte4(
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

HWY_ATTR size_t ident_prefix(std::string_view text) noexcept {
    return hwy_detail::ascii_prefix<is_ident_char>(text);
}

HWY_ATTR size_t scan_json_escaped_len_wide(const char* buf, size_t len) noexcept {
    return hwy_detail::scan_escaped_prefix<false, 0x20u, uint8_t('"'), uint8_t('\\')>(buf, len, nullptr);
}

HWY_ATTR size_t scan_json_escaped_copy_wide(const char* buf, size_t len, char* out) noexcept {
    return hwy_detail::scan_escaped_prefix<true, 0x20u, uint8_t('"'), uint8_t('\\')>(buf, len, out);
}

HWY_ATTR ConfigTextScan scan_config_text(std::string_view sv, bool allow_brackets) noexcept {
    ConfigTextScan out{true, false, false, false};
    const auto* ptr = reinterpret_cast<const uint8_t*>(sv.data());
    const size_t len = sv.size();
    size_t i = 0;
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 64> d;
    const size_t N = hn::Lanes(d);
    const auto v_20  = hn::Set(d, 0x20u);
    const auto v_lf  = hn::Set(d, uint8_t('\n'));
    const auto v_cr  = hn::Set(d, uint8_t('\r'));
    const auto v_tab = hn::Set(d, uint8_t('\t'));
    const auto v_7f  = hn::Set(d, 0x7Fu);
    const auto v_80  = hn::Set(d, 0x80u);
    const auto v_bs  = hn::Set(d, uint8_t('\\'));
    const auto v_lb  = hn::Set(d, uint8_t('{'));
    const auto v_rb  = hn::Set(d, uint8_t('}'));
    const auto v_lsq = hn::Set(d, uint8_t('['));
    const auto v_rsq = hn::Set(d, uint8_t(']'));
    const auto v_amp = hn::Set(d, uint8_t('&'));
    const auto v_ast = hn::Set(d, uint8_t('*'));
    const auto v_bar = hn::Set(d, uint8_t('|'));
    const auto v_gt  = hn::Set(d, uint8_t('>'));
    const auto v_hsh = hn::Set(d, uint8_t('#'));
    const auto v_dq  = hn::Set(d, uint8_t('"'));
    const auto v_sq  = hn::Set(d, uint8_t('\''));

    while (i + N <= len) {
        const auto v = hn::LoadU(d, ptr + i);
        const auto ok_ws = allow_brackets
            ? hn::Or(hn::Eq(v, v_lf), hn::Or(hn::Eq(v, v_cr), hn::Eq(v, v_tab)))
            : hn::Or(hn::Eq(v, v_lf), hn::Eq(v, v_cr));
        auto bad = hn::Or(hn::AndNot(ok_ws, hn::Lt(v, v_20)),
                   hn::Or(hn::Eq(v, v_7f),
                   hn::Or(hn::Eq(v, v_bs),
                   hn::Or(hn::Eq(v, v_lb), hn::Eq(v, v_rb)))));
        if (!allow_brackets) {
            bad = hn::Or(bad, hn::Or(hn::Or(hn::Eq(v, v_lsq), hn::Eq(v, v_rsq)),
                              hn::Or(hn::Or(hn::Eq(v, v_amp), hn::Eq(v, v_ast)),
                                     hn::Or(hn::Eq(v, v_bar), hn::Eq(v, v_gt)))));
        }
        if (!hn::AllFalse(d, bad)) [[unlikely]] {
            out.clean_streaming = false;
            return out;
        }
        if (!hn::AllTrue(d, hn::Lt(v, v_80))) out.has_non_ascii = true;
        if (!hn::AllFalse(d, hn::Eq(v, v_hsh))) out.has_comments = true;
        if (!hn::AllFalse(d, hn::Or(hn::Eq(v, v_dq), hn::Eq(v, v_sq)))) out.has_quotes = true;
        i += N;
    }
#endif
    for (; i < len; ++i) {
        const uint8_t b = ptr[i];
        if (b >= 0x80u) out.has_non_ascii = true;
        if (b < 0x20u && b != '\n' && b != '\r' && !(allow_brackets && b == '\t')) {
            out.clean_streaming = false;
            return out;
        }
        const char c = static_cast<char>(b);
        if (b == 0x7Fu || c == '\\' || c == '{' || c == '}') {
            out.clean_streaming = false;
            return out;
        }
        if (!allow_brackets && (c == '[' || c == ']' || c == '&' || c == '*' || c == '|' || c == '>')) {
            out.clean_streaming = false;
            return out;
        }
        if (c == '#') out.has_comments = true;
        if (c == '"' || c == '\'') out.has_quotes = true;
    }
    return out;
}

HWY_AFTER_NAMESPACE();

} // namespace flexser::simd

// ============================================================================
// 2. UTF-8 Highway + Shift-Table DFA (`flexser::utf8`)
// ============================================================================
namespace flexser::utf8 {
namespace {

constexpr uint32_t kAccept = 0u;
constexpr uint32_t kError  = 6u;

constexpr auto kUtf8Dfa = []() constexpr {
    std::array<uint64_t, 256> tbl{};
    auto set_tr = [&](uint8_t b, uint32_t from_st, uint32_t to_st) constexpr {
        tbl[b] &= ~(uint64_t{0x3F} << from_st);
        tbl[b] |= (static_cast<uint64_t>(to_st) << from_st);
    };
    for (int i = 0; i < 256; ++i) {
        const auto b = static_cast<uint8_t>(i);
        uint64_t row = 0;
        for (uint32_t s = 0; s <= 48; s += 6) row |= (uint64_t{kError} << s);
        tbl[b] = row;

        if (b <= 0x7Fu) {
            set_tr(b, 0, 0);
        } else if (b >= 0x80u && b <= 0xBFu) {
            set_tr(b, 12, 0);
            set_tr(b, 18, 12);
            set_tr(b, 24, 18);
            if (b >= 0xA0u) set_tr(b, 30, 12);
            if (b <= 0x9Fu) set_tr(b, 36, 12);
            if (b >= 0x90u) set_tr(b, 42, 18);
            if (b <= 0x8Fu) set_tr(b, 48, 18);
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

[[nodiscard]] FLEXSER_AINLINE size_t ascii_block_prefix(const uint8_t* buf, size_t len) noexcept {
    constexpr uint64_t high_bits = 0x8080808080808080ULL;
    size_t i = 0;
    for (; len - i >= 8; i += 8) {
        const auto word = flexser::detail::load_u64_le(buf + i);
        if ((word & high_bits) != 0) break;
    }
    return i;
}

HWY_BEFORE_NAMESPACE();

[[nodiscard]] HWY_ATTR size_t valid_up_to_simd(const uint8_t* buf, size_t len) noexcept {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    constexpr uint64_t kHi = 0x8080808080808080ULL;
    size_t i = 0;

    // Stage 1: Pure-ASCII 64-byte NEON prefix fast-forward (110+ GB/s on ASCII payloads)
    while (len - i >= 64u) {
        const uint8x16_t v0 = vld1q_u8(buf + i + 0);
        const uint8x16_t v1 = vld1q_u8(buf + i + 16);
        const uint8x16_t v2 = vld1q_u8(buf + i + 32);
        const uint8x16_t v3 = vld1q_u8(buf + i + 48);
        if (vmaxvq_u8(vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3))) >= 0x80u) break;
        i += 64u;
    }
    if (len - i < 32u) {
        return i + valid_up_to_scalar(buf + i, len - i);
    }

    alignas(16) static constexpr uint8_t kT1Hi[16] = {
        0x02,0x02,0x02,0x02, 0x02,0x02,0x02,0x02, 0x80,0x80,0x80,0x80, 0x21,0x01,0x15,0x49
    };
    alignas(16) static constexpr uint8_t kT1Lo[16] = {
        0xE7,0xA3,0x83,0x83, 0x8B,0xCB,0xCB,0xCB, 0xCB,0xCB,0xCB,0xCB, 0xCB,0xDB,0xCB,0xCB
    };
    alignas(16) static constexpr uint8_t kT2Hi[16] = {
        0x01,0x01,0x01,0x01, 0x01,0x01,0x01,0x01, 0xE6,0xAE,0xBA,0xBA, 0x01,0x01,0x01,0x01
    };
    const uint8x16_t t1_hi = vld1q_u8(kT1Hi);
    const uint8x16_t t1_lo = vld1q_u8(kT1Lo);
    const uint8x16_t t2_hi = vld1q_u8(kT2Hi);
    const uint8x16_t v_0f  = vdupq_n_u8(0x0Fu);
    const uint8x16_t v_80  = vdupq_n_u8(0x80u);
    const uint8x16_t v_df  = vdupq_n_u8(0xDFu);
    const uint8x16_t v_ef  = vdupq_n_u8(0xEFu);

    const size_t simd_start = i;
    uint8x16_t err0 = vdupq_n_u8(0u);
    uint8x16_t err1 = vdupq_n_u8(0u);
    uint64_t prev_tail = (i >= 8u) ? flexser::detail::load_u64_le(buf + i - 8u) : 0ULL;

    if (i < 3u) {
        const uint8x16_t zero = vdupq_n_u8(0u);
        const uint8x16_t c0 = vld1q_u8(buf + i);
        const uint8x16_t p1 = vextq_u8(zero, c0, 15);
        const uint8x16_t p2 = vextq_u8(zero, c0, 14);
        const uint8x16_t p3 = vextq_u8(zero, c0, 13);
        const uint8x16_t sc = vandq_u8(
            vandq_u8(vqtbl1q_u8(t1_hi, vshrq_n_u8(p1, 4)),
                     vqtbl1q_u8(t1_lo, vandq_u8(p1, v_0f))),
            vqtbl1q_u8(t2_hi, vshrq_n_u8(c0, 4)));
        const uint8x16_t m23 = vandq_u8(vorrq_u8(vcgtq_u8(p2, v_df), vcgtq_u8(p3, v_ef)), v_80);
        err0 = veorq_u8(sc, m23);
        prev_tail = flexser::detail::load_u64_le(buf + i + 8u);
        i += 16u;
    }

    auto check16_mem = [&](const uint8_t* ptr) __attribute__((always_inline)) -> uint8x16_t {
        const uint8x16_t cur_v = vld1q_u8(ptr);
        const uint8x16_t p1    = vld1q_u8(ptr - 1);
        const uint8x16_t p2    = vld1q_u8(ptr - 2);
        const uint8x16_t p3    = vld1q_u8(ptr - 3);
        const uint8x16_t sc = vandq_u8(
            vandq_u8(vqtbl1q_u8(t1_hi, vshrq_n_u8(p1, 4)),
                     vqtbl1q_u8(t1_lo, vandq_u8(p1, v_0f))),
            vqtbl1q_u8(t2_hi, vshrq_n_u8(cur_v, 4)));
        const uint8x16_t m23 = vandq_u8(vorrq_u8(vcgtq_u8(p2, v_df), vcgtq_u8(p3, v_ef)), v_80);
        return veorq_u8(sc, m23);
    };

    (void)kHi; (void)prev_tail;
    uint8x16_t err2 = vdupq_n_u8(0u);
    uint8x16_t err3 = vdupq_n_u8(0u);
    // Stage 2: Branchless 64B unrolled Zero-EXT NEON vqtbl1q_u8 (zero mispredicts!)
    while (len - i >= 64u) {
        err0 = vorrq_u8(err0, check16_mem(buf + i + 0));
        err1 = vorrq_u8(err1, check16_mem(buf + i + 16));
        err2 = vorrq_u8(err2, check16_mem(buf + i + 32));
        err3 = vorrq_u8(err3, check16_mem(buf + i + 48));
        i += 64u;
    }
    err0 = vorrq_u8(err0, err2);
    err1 = vorrq_u8(err1, err3);
    while (len - i >= 16u) {
        err0 = vorrq_u8(err0, check16_mem(buf + i));
        i += 16u;
    }
    if (vmaxvq_u8(vorrq_u8(err0, err1)) != 0u) [[unlikely]] {
        return simd_start + valid_up_to_scalar(buf + simd_start, len - simd_start);
    }
    if (i > simd_start) {
        size_t back = 0u;
        while (back < 3u && (i - simd_start) > back && (buf[i - 1u - back] & 0xc0u) == 0x80u) ++back;
        if ((i - simd_start) > back && buf[i - 1u - back] >= 0x80u) i -= (back + 1u);
    }
    return i + valid_up_to_scalar(buf + i, len - i);
#else
    return valid_up_to_scalar(buf, len);
#endif
}

HWY_AFTER_NAMESPACE();

} // namespace

size_t valid_up_to_scalar(const uint8_t* buf, size_t len) noexcept {
    uint32_t s = kAccept;
    size_t last_accept = 0;
    size_t i = 0;
    while (i < len) {
        if (s == kAccept && len - i >= 8u &&
            (flexser::detail::load_u64_le(buf + i) & 0x8080808080808080ULL) == 0ULL) {
            i += 8u;
            last_accept = i;
            continue;
        }
        s = step(s, buf[i]);
        if (s == kError) return last_accept;
        ++i;
        if (s == kAccept) last_accept = i;
    }
    return last_accept;
}

bool is_valid_l1_fast(const char* s, size_t len) noexcept {
    if (len == 0u) return true;
    const auto* buf = reinterpret_cast<const uint8_t*>(s);
    if (buf[len - 1u] >= 0xC0u) [[unlikely]] return false;
    if (len >= 2u && buf[len - 2u] >= 0xE0u) [[unlikely]] return false;
    if (len >= 3u && buf[len - 3u] >= 0xF0u) [[unlikely]] return false;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    alignas(16) static constexpr uint8_t kT1Hi[16] = {
        0x02,0x02,0x02,0x02, 0x02,0x02,0x02,0x02, 0x80,0x80,0x80,0x80, 0x21,0x01,0x15,0x49
    };
    alignas(16) static constexpr uint8_t kT1Lo[16] = {
        0xE7,0xA3,0x83,0x83, 0x8B,0xCB,0xCB,0xCB, 0xCB,0xCB,0xCB,0xCB, 0xCB,0xDB,0xCB,0xCB
    };
    alignas(16) static constexpr uint8_t kT2Hi[16] = {
        0x01,0x01,0x01,0x01, 0x01,0x01,0x01,0x01, 0xE6,0xAE,0xBA,0xBA, 0x01,0x01,0x01,0x01
    };
    const uint8x16_t t1_hi = vld1q_u8(kT1Hi);
    const uint8x16_t t1_lo = vld1q_u8(kT1Lo);
    const uint8x16_t t2_hi = vld1q_u8(kT2Hi);
    const uint8x16_t v_0f  = vdupq_n_u8(0x0Fu);
    const uint8x16_t v_80  = vdupq_n_u8(0x80u);
    const uint8x16_t v_df  = vdupq_n_u8(0xDFu);
    const uint8x16_t v_ef  = vdupq_n_u8(0xEFu);

    uint8x16_t prev = vdupq_n_u8(0u);
    uint8x16_t err  = vdupq_n_u8(0u);
    size_t i = 0u;
    while (i + 16u <= len) {
        const uint8x16_t cur = vld1q_u8(buf + i);
        const uint8x16_t p1  = vextq_u8(prev, cur, 15);
        const uint8x16_t p2  = vextq_u8(prev, cur, 14);
        const uint8x16_t p3  = vextq_u8(prev, cur, 13);
        const uint8x16_t sc  = vandq_u8(
            vandq_u8(vqtbl1q_u8(t1_hi, vshrq_n_u8(p1, 4)),
                     vqtbl1q_u8(t1_lo, vandq_u8(p1, v_0f))),
            vqtbl1q_u8(t2_hi, vshrq_n_u8(cur, 4)));
        const uint8x16_t m23 = vandq_u8(vorrq_u8(vcgtq_u8(p2, v_df), vcgtq_u8(p3, v_ef)), v_80);
        err = vorrq_u8(err, veorq_u8(sc, m23));
        prev = cur;
        i += 16u;
    }
    const size_t rem = len - i;
    if (rem > 0u) {
        alignas(16) uint8_t tail[16]{};
        std::memcpy(tail, buf + i, rem);
        const uint8x16_t cur = vld1q_u8(tail);
        const uint8x16_t p1  = vextq_u8(prev, cur, 15);
        const uint8x16_t p2  = vextq_u8(prev, cur, 14);
        const uint8x16_t p3  = vextq_u8(prev, cur, 13);
        const uint8x16_t sc  = vandq_u8(
            vandq_u8(vqtbl1q_u8(t1_hi, vshrq_n_u8(p1, 4)),
                     vqtbl1q_u8(t1_lo, vandq_u8(p1, v_0f))),
            vqtbl1q_u8(t2_hi, vshrq_n_u8(cur, 4)));
        const uint8x16_t m23 = vandq_u8(vorrq_u8(vcgtq_u8(p2, v_df), vcgtq_u8(p3, v_ef)), v_80);
        err = vorrq_u8(err, veorq_u8(sc, m23));
    }
    return vmaxvq_u8(err) == 0u;
#else
    return valid_up_to_scalar(buf, len) == len;
#endif
}

size_t valid_up_to(std::string_view sv) noexcept {
    const auto* p = reinterpret_cast<const uint8_t*>(sv.data());
    const size_t n = sv.size();
    if (n < 64u) return valid_up_to_scalar(p, n);
    return valid_up_to_simd(p, n);
}

} // namespace flexser::utf8

// ============================================================================
// 3. Escape Decoding (`flexser::escape`)
// ============================================================================
namespace flexser::escape {
namespace detail {

bool decode_u16_escape(const char* src, size_t len, size_t& i, char*& out) noexcept {
    uint32_t u1 = 0;
    if (i + 4u > len || !parse_fixed_hex(src + i, 4u, u1)) return false;
    i += 4u;
    if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
        uint32_t u2 = 0;
        if (i + 6u > len || src[i] != '\\' || src[i + 1u] != 'u' ||
            !parse_fixed_hex(src + i + 2u, 4u, u2) || u2 < 0xDC00u || u2 > 0xDFFFu) {
            return false;
        }
        i += 6u;
        return append_u32_utf8_checked(out, 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u)));
    }
    return append_u32_utf8_checked(out, u1);
}

bool unescape_backslash_from(
    const char* src, size_t len, const char* first, char* dst,
    size_t& out_len, bool strict_standard) noexcept {
    char* out = dst;
    size_t i = 0;
    for (const char* found = first; found != nullptr;
         found = i == len ? nullptr : static_cast<const char*>(std::memchr(src + i, '\\', len - i))) {
        const size_t bs_pos = static_cast<size_t>(found - src);
        if (bs_pos > i) {
            std::memcpy(out, src + i, bs_pos - i);
            out += (bs_pos - i);
        }
        i = bs_pos + 1u;
        if (i >= len) return false;
        const auto esc = static_cast<uint8_t>(src[i++]);
        const char simple = kStandardBackslashLut[esc];
        if (simple != 0) {
            *out++ = simple;
        } else if (esc == 'u') {
            if (!decode_u16_escape(src, len, i, out)) return false;
        } else if (!strict_standard && esc == 'U') {
            uint32_t cp = 0;
            if (i + 8u > len || !parse_fixed_hex(src + i, 8u, cp) || !append_u32_utf8_checked(out, cp)) return false;
            i += 8u;
        } else if (!strict_standard && esc == '0') {
            *out++ = '\0';
        } else if (!strict_standard) {
            *out++ = static_cast<char>(esc);
        } else {
            return false;
        }
    }
    if (i < len) {
        std::memcpy(out, src + i, len - i);
        out += len - i;
    }
    out_len = static_cast<size_t>(out - dst);
    return true;
}

} // namespace detail

bool validate_backslash_escapes(const char* src, size_t len) noexcept {
    size_t i = 0;
    while (i < len) {
        const auto* bs = static_cast<const char*>(std::memchr(src + i, '\\', len - i));
        if (!bs) return true;
        i = static_cast<size_t>(bs - src) + 1u;
        if (i == len) return false;
        const auto code = static_cast<uint8_t>(src[i++]);
        if (detail::kStandardBackslashLut[code] != 0) continue;
        char bytes[4];
        char* out = bytes;
        if (code != 'u' || !detail::decode_u16_escape(src, len, i, out)) return false;
    }
    return true;
}

} // namespace flexser::escape

// ============================================================================
// 4. Out-of-Line Numerics & 651-Entry Pow5 Table (`flexser::num`)
// ============================================================================
namespace flexser::num {
namespace detail {
namespace {

struct Pow5Entry {
    uint64_t hi;
    int32_t exp2;
};

constexpr int kMinDecExp = -342;
constexpr int kMaxDecExp = 308;
constexpr size_t kPow5Count = static_cast<size_t>(kMaxDecExp - kMinDecExp + 1);

constexpr std::array<Pow5Entry, kPow5Count> kPow5Table = []() consteval {
    std::array<Pow5Entry, kPow5Count> tbl{};
    tbl[static_cast<size_t>(0 - kMinDecExp)] = Pow5Entry{uint64_t{1} << 63, 0};

    {
        uint64_t w2 = uint64_t{1} << 63, w1 = 0, w0 = 0;
        int32_t e2 = 0;
        for (int q = 1; q <= kMaxDecExp; ++q) {
            const U128 m0 = mul_u64_u64(w0, 5), m1 = mul_u64_u64(w1, 5), m2 = mul_u64_u64(w2, 5);
            const uint64_t r0 = m0.lo;
            const uint64_t r1 = m1.lo + m0.hi;
            const uint64_t c1 = (r1 < m0.hi) ? 1ULL : 0ULL;
            const uint64_t r2 = m2.lo + m1.hi + c1;
            const uint64_t c2 = (r2 < m2.lo || (c1 && r2 == m2.lo)) ? 1ULL : 0ULL;
            const uint64_t r3 = m2.hi + c2;
            const int shift = 64 - std::countl_zero(r3);
            e2 += shift;
            w2 = (r3 << (64 - shift)) | (r2 >> shift);
            w1 = (r2 << (64 - shift)) | (r1 >> shift);
            w0 = (r1 << (64 - shift)) | (r0 >> shift);
            const uint64_t rounded = w2 + (w1 >> 63);
            tbl[static_cast<size_t>(q - kMinDecExp)] =
                (rounded == 0) ? Pow5Entry{uint64_t{1} << 63, e2 + 1} : Pow5Entry{rounded, e2};
        }
    }
    {
        uint64_t w2 = uint64_t{1} << 63, w1 = 0, w0 = 0;
        int32_t e2 = 0;
        for (int q = -1; q >= kMinDecExp; --q) {
            uint32_t limbs[6] = {
                static_cast<uint32_t>(w2 >> 32), static_cast<uint32_t>(w2),
                static_cast<uint32_t>(w1 >> 32), static_cast<uint32_t>(w1),
                static_cast<uint32_t>(w0 >> 32), static_cast<uint32_t>(w0)
            };
            uint64_t rem = static_cast<uint64_t>(limbs[0]) >> 30;
            uint32_t q_limbs[6]{};
            for (int k = 0; k < 6; ++k) {
                const uint32_t next_bits = (k + 1 < 6) ? (limbs[k + 1] >> 30) : 0u;
                const uint64_t cur64 = (rem << 32) | ((limbs[k] << 2) | next_bits);
                q_limbs[k] = static_cast<uint32_t>(cur64 / 5ULL);
                rem = cur64 % 5ULL;
            }
            e2 -= 2;
            w2 = (static_cast<uint64_t>(q_limbs[0]) << 32) | q_limbs[1];
            w1 = (static_cast<uint64_t>(q_limbs[2]) << 32) | q_limbs[3];
            w0 = (static_cast<uint64_t>(q_limbs[4]) << 32) | q_limbs[5];
            if ((w2 >> 63) == 0) {
                e2 -= 1;
                w2 = (w2 << 1) | (w1 >> 63);
                w1 = (w1 << 1) | (w0 >> 63);
                w0 = (w0 << 1) | (((rem * 2ULL) >= 5ULL) ? 1ULL : 0ULL);
            }
            const uint64_t rounded = w2 + (w1 >> 63);
            tbl[static_cast<size_t>(q - kMinDecExp)] =
                (rounded == 0) ? Pow5Entry{uint64_t{1} << 63, e2 + 1} : Pow5Entry{rounded, e2};
        }
    }
    return tbl;
}();

static_assert(kPow5Table[static_cast<size_t>(-4 - kMinDecExp)].hi == 0xd1b71758e219652cULL);
static_assert(kPow5Table[static_cast<size_t>(-4 - kMinDecExp)].exp2 == -10);
static_assert(kPow5Table[static_cast<size_t>(-8 - kMinDecExp)].hi == 0xabcc77118461cefdULL);
static_assert(kPow5Table[static_cast<size_t>(-8 - kMinDecExp)].exp2 == -19);

[[nodiscard]] bool parse_special_float(std::string_view rem, bool neg, double& out) noexcept {
    if (rem == "inf" || rem == ".inf" || rem == ".Inf" || rem == ".INF") {
        out = neg ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
        return true;
    }
    if (rem == "nan" || rem == ".nan" || rem == ".NaN" || rem == ".NAN") {
        out = std::numeric_limits<double>::quiet_NaN();
        return true;
    }
    return false;
}

} // namespace

bool eisel_lemire_table_convert(
    uint64_t mant, int32_t exp10, bool neg, double& out, bool truncated) noexcept {
    if (exp10 < kMinDecExp || exp10 > kMaxDecExp) return false;
    const int lz = std::countl_zero(mant);
    const auto& p5 = kPow5Table[static_cast<size_t>(exp10 - kMinDecExp)];
    const U128 prod = mul_u64_u64(mant << lz, p5.hi);

    const uint32_t top_bit = static_cast<uint32_t>(prod.hi >> 63);
    const uint64_t z_hi = (top_bit == 0u) ? ((prod.hi << 1) | (prod.lo >> 63)) : prod.hi;
    int32_t biased_exp = (exp10 + p5.exp2 - lz + 63 + static_cast<int32_t>(top_bit)) + 1023;

    if (biased_exp <= 0 || biased_exp >= 2046) return false;
    const uint64_t low11 = z_hi & 0x7FFULL;
    if (!truncated) {
        if ((z_hi & 0x3FFULL) >= 0x3FEULL || (low11 >= 0x3FFULL && low11 <= 0x401ULL)) return false;
    } else {
        if ((z_hi & 0x3FFULL) >= 0x3DFULL || (low11 >= 0x3DFULL && low11 <= 0x401ULL)) return false;
    }

    uint64_t mant53 = (z_hi >> 11) + ((z_hi >> 10) & 1ULL);
    if (mant53 >= (uint64_t{1} << 53)) {
        mant53 >>= 1;
        if (++biased_exp >= 2047) return false;
    }
    const uint64_t ieee_bits =
        (neg ? (uint64_t{1} << 63) : 0ULL) |
        (static_cast<uint64_t>(biased_exp) << 52) |
        (mant53 & ((uint64_t{1} << 52) - 1u));
    out = std::bit_cast<double>(ieee_bits);
    return true;
}

bool fallback_parse_f64(const char* p, size_t len, double& out) noexcept {
    auto [ptr, ec] = std::from_chars(p, p + len, out);
    return ec == std::errc{} && ptr == p + len;
}

bool fallback_parse_f32(const char* p, size_t len, float& out) noexcept {
    auto [ptr, ec] = std::from_chars(p, p + len, out);
    return ec == std::errc{} && ptr == p + len;
}

std::optional<uint64_t> parse_u64_long_or_prefixed(std::string_view sv) noexcept {
    int base = 10;
    if (sv.size() > 2u && sv[0] == '0') {
        const char bch = static_cast<char>(sv[1] | 0x20);
        if (bch == 'x')      { base = 16; sv.remove_prefix(2); }
        else if (bch == 'b') { base = 2;  sv.remove_prefix(2); }
        else if (bch == 'o') { base = 8;  sv.remove_prefix(2); }
    }
    char clean[96];
    if (sv.empty() || sv.size() >= sizeof(clean)) return std::nullopt;
    size_t clen = 0;
    for (size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '_') {
            if (i == 0 || i + 1u == sv.size() || sv[i - 1u] == '_' || sv[i + 1u] == '_') return std::nullopt;
            continue;
        }
        clean[clen++] = sv[i];
    }
    uint64_t out = 0;
    auto [ptr, ec] = std::from_chars(clean, clean + clen, out, base);
    return (ec == std::errc{} && ptr == clean + clen) ? std::optional<uint64_t>(out) : std::nullopt;
}

} // namespace detail

bool parse_f64_raw(const char* p, size_t len, double& out) noexcept {
    if (len == 0) return false;
    const bool neg = (p[0] == '-');
    size_t i = (p[0] == '-' || p[0] == '+') ? 1u : 0u;
    if (i == len) return false;

    uint64_t mant = 0;
    int digits = 0;
    int32_t exp10 = 0;
    bool saw_digit = false;
    bool truncated = false;

    while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) {
        saw_digit = true;
        const uint8_t d = static_cast<uint8_t>(p[i++] - '0');
        if (mant != 0 || d != 0) {
            if (digits < 19) { mant = mant * 10ULL + d; ++digits; }
            else { ++exp10; if (d != 0) truncated = true; }
        }
    }
    if (i < len && p[i] == '.') {
        ++i;
        const size_t frac_start = i;
        while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) {
            const uint8_t d = static_cast<uint8_t>(p[i++] - '0');
            if (mant != 0 || d != 0) {
                if (digits < 19) { mant = mant * 10ULL + d; ++digits; --exp10; }
                else if (d != 0) { truncated = true; }
            } else {
                --exp10;
            }
        }
        if (!saw_digit && i == frac_start) return false;
        saw_digit = true;
    }
    if (!saw_digit) {
        const size_t sign_off = (p[0] == '-' || p[0] == '+') ? 1u : 0u;
        return detail::parse_special_float(std::string_view(p + sign_off, len - sign_off), neg, out);
    }
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        ++i;
        const bool exp_neg = (i < len && p[i] == '-');
        if (i < len && (p[i] == '+' || p[i] == '-')) ++i;
        if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) return false;
        int32_t e_acc = 0;
        while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) {
            if (e_acc < 100000) e_acc = e_acc * 10 + (p[i] - '0');
            ++i;
        }
        exp10 += exp_neg ? -e_acc : e_acc;
    }
    if (i != len) return false;
    if (mant == 0) { out = neg ? -0.0 : 0.0; return true; }
    return detail::eisel_lemire_convert(mant, digits, exp10, neg, out, truncated) ||
           detail::fallback_parse_f64(p, len, out);
}

std::optional<double> parse_f64(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (sv.empty()) return std::nullopt;
    if (sv.find('_') != std::string_view::npos) {
        if (classify_relaxed_number(sv) == NumLexKind::Invalid) return std::nullopt;
        char clean[128];
        if (sv.size() >= sizeof(clean)) return std::nullopt;
        size_t clen = 0;
        for (char c : sv) { if (c != '_') clean[clen++] = c; }
        double v = 0.0;
        return parse_f64_raw(clean, clen, v) ? std::optional<double>(v) : std::nullopt;
    }
    double v = 0.0;
    return parse_f64_raw(sv.data(), sv.size(), v) ? std::optional<double>(v) : std::nullopt;
}

std::optional<bool> parse_bool(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (sv == "true" || sv == "True" || sv == "TRUE" || sv == "1" || sv == "yes" || sv == "on") return true;
    if (sv == "false" || sv == "False" || sv == "FALSE" || sv == "0" || sv == "no" || sv == "off") return false;
    return std::nullopt;
}

} // namespace flexser::num

// ============================================================================
// 5. `ByteSink` Cold Paths (`flexser::detail`)
// ============================================================================
namespace flexser::detail {

std::string& ByteSink::recycled_buffer() {
    thread_local std::string buffer;
    return buffer;
}

void ByteSink::grow(size_t extra) {
    const size_t used = size();
    size_t next_cap = owned_.size() * 2u;
    const size_t needed = used + extra + kSimdSlack + 64u;
    if (next_cap < needed) next_cap = needed;
    owned_.resize(next_cap);
    sync_ptrs(used);
}

void ByteSink::put_backslash_escaped(std::string_view sv) {
    const char* p = sv.data();
    const size_t len = sv.size();
    size_t pos = 0;
    while (pos < len) {
        const size_t rem = len - pos;
        ensure(rem + 8u);
        const size_t hit = simd::copy_json_escaped_fast(p + pos, rem, cur_);
        cur_ += hit;
        pos += hit;
        if (pos >= len) break;
        ensure(6u);
        const auto uc = static_cast<uint8_t>(p[pos++]);
        switch (uc) {
            case '"':  cur_[0] = '\\'; cur_[1] = '"';  cur_ += 2; break;
            case '\\': cur_[0] = '\\'; cur_[1] = '\\'; cur_ += 2; break;
            case '\b': cur_[0] = '\\'; cur_[1] = 'b';  cur_ += 2; break;
            case '\f': cur_[0] = '\\'; cur_[1] = 'f';  cur_ += 2; break;
            case '\n': cur_[0] = '\\'; cur_[1] = 'n';  cur_ += 2; break;
            case '\r': cur_[0] = '\\'; cur_[1] = 'r';  cur_ += 2; break;
            case '\t': cur_[0] = '\\'; cur_[1] = 't';  cur_ += 2; break;
            default: {
                static constexpr char kHex[] = "0123456789abcdef";
                cur_[0] = '\\'; cur_[1] = 'u'; cur_[2] = '0'; cur_[3] = '0';
                cur_[4] = kHex[uc >> 4]; cur_[5] = kHex[uc & 0x0Fu];
                cur_ += 6;
                break;
            }
        }
    }
}

} // namespace flexser::detail

// ============================================================================
// 6. `CoreStagingTree` & `FastKeyDedupTable` (`flexser::core`)
// ============================================================================
namespace flexser::core {

void FastKeyDedupTable::reset(size_t min_pow2) {
    const size_t cap = std::bit_ceil(min_pow2 < 64u ? 64u : min_pow2);
    count_ = 0;
    if (slots_.size() < cap) {
        slots_.assign(cap, Slot{});
        mask_ = cap - 1u;
        max_load_ = cap >> 1;
        shift_ = 64u - static_cast<uint32_t>(std::countr_zero(cap));
        gen_ = 1u;
        return;
    }
    if (++gen_ == 0u) [[unlikely]] {
        for (auto& s : slots_) s.gen = 0u;
        gen_ = 1u;
    }
}

void FastKeyDedupTable::release_if_huge(size_t max_slots) noexcept {
    if (slots_.capacity() > max_slots) {
        std::vector<Slot>().swap(slots_);
        mask_ = 0;
        max_load_ = 0;
        shift_ = 64u;
        gen_ = 1u;
        count_ = 0;
    }
}

void FastKeyDedupTable::grow() {
    const size_t old_n = slots_.size();
    const uint32_t old_gen = gen_;
    std::vector<Slot> old_slots = std::move(slots_);
    const size_t new_n = old_n * 2u;
    slots_.assign(new_n, Slot{});
    mask_ = new_n - 1u;
    max_load_ = new_n >> 1;
    shift_ = 64u - static_cast<uint32_t>(std::countr_zero(new_n));
    gen_ = 1u;
    count_ = 0;
    const size_t mask = new_n - 1u;
    for (size_t i = 0; i < old_n; ++i) {
        const Slot& s = old_slots[i];
        if (s.gen != old_gen) continue;
        size_t idx = static_cast<size_t>(((s.word ^ (s.word >> 32) ^ s.meta) * 0x9E3779B97F4A7C15ULL) >> shift_);
        while (slots_[idx].gen == gen_) idx = (idx + 1u) & mask;
        slots_[idx] = Slot{s.word, gen_, s.meta};
        ++count_;
    }
}

void GenerationKeyTable::reset(size_t min_pow2) {
    const size_t cap = std::bit_ceil(min_pow2 < 64u ? 64u : min_pow2);
    count_ = 0;
    if (slots_.size() < cap) {
        slots_.assign(cap, Slot{});
        gen_ = 1u;
        return;
    }
    if (++gen_ == 0u) [[unlikely]] {
        for (auto& s : slots_) s.gen = 0u;
        gen_ = 1u;
    }
}

void GenerationKeyTable::release_if_huge(size_t max_slots) noexcept {
    if (slots_.capacity() > max_slots) {
        std::vector<Slot>().swap(slots_);
        gen_ = 1u;
        count_ = 0;
    }
}

CoreStagingTree::Scratch& CoreStagingTree::tls_scratch() noexcept {
    thread_local Scratch sc;
    return sc;
}

CoreStagingTree::CoreStagingTree(std::string_view src, StringArena& arena, Scratch& scratch,
                                 NodeKind root_kind, uint8_t root_state)
    : src_(src), arena_(arena), nodes_(scratch.nodes), keys_(scratch.keys) {
    nodes_.clear();
    nodes_.reserve((src.size() / 24u) + 32u);
    keys_.reset(std::max<size_t>(256u, std::bit_ceil((src.size() / 40u) + 64u)));
    StagingNode root{};
    root.kind = root_kind;
    root.state = root_state;
    (void)nodes_.push_back(root);
}

void CoreStagingTree::register_indexed_child(
    uint32_t parent_id, uint32_t child_id, size_t hint_slot, uint64_t hint_hash) {
    auto key_fn = [this](uint32_t id) { return key_at(id); };
    StagingNode& p = nodes_[parent_id];
    if (p.small_width == kIndexedWidth) {
        const uint64_t h = (hint_slot != kUnprobed) ? hint_hash : GenerationKeyTable::hash_key(parent_id, key_at(child_id));
        const size_t slot = (hint_slot != kUnprobed) ? hint_slot : keys_.find_slot(parent_id, key_at(child_id), h, key_fn);
        keys_.insert_at(slot, parent_id, child_id, h, key_fn);
        return;
    }
    if (++p.small_width < kIndexedWidth) return;
    for (uint32_t item = p.first; item != 0u; item = nodes_[item].next) {
        const std::string_view k = key_at(item);
        const uint64_t h = GenerationKeyTable::hash_key(parent_id, k);
        const size_t s = keys_.find_slot(parent_id, k, h, key_fn);
        keys_.insert_at(s, parent_id, item, h, key_fn);
    }
}

void CoreStagingTree::emit_tape(TapeBuilder& tape, uint32_t root_id) const {
    TapeNode* out = tape.reserve_raw_batch(nodes_.size() + 2u);
    TapeNode* const new_base = tape.nodes().data();
    emit_node_raw(tape, new_base, out, root_id, 0u);
    tape.commit_raw_batch(out);
    tape.finish();
}

void CoreStagingTree::emit_node_raw(
    TapeBuilder& tape, TapeNode* __restrict tape_base,
    TapeNode*& __restrict out, uint32_t id, uint32_t parent_tape_idx) const {
    const StagingNode* const sbase = nodes_.data();
    const StagingNode& n = sbase[id];
    const auto cur_idx = static_cast<uint32_t>(out - tape_base);
    uint32_t k_pack = n.key_size;
    if (k_pack > TapeNode::kMaxFastKey) [[unlikely]] {
        k_pack = TapeNode::kKeySentinel;
        tape.overflows().push_back(OverflowSpan{cur_idx, n.key_size, n.value_size});
    }
    if (n.kind == NodeKind::Object || n.kind == NodeKind::Array) {
        *out++ = TapeNode::make_container(n.kind, parent_tape_idx, n.key, k_pack, cur_idx + 1u, n.key_in_arena());
        for (uint32_t c = n.first; c != 0u; c = sbase[c].next) {
            const StagingNode& cn = sbase[c];
            if (cn.kind == NodeKind::Object || cn.kind == NodeKind::Array) {
                emit_node_raw(tape, tape_base, out, c, cur_idx);
            } else {
                const auto leaf_idx = static_cast<uint32_t>(out - tape_base);
                uint32_t ck = cn.key_size;
                uint32_t cv = cn.value_size;
                if (ck > TapeNode::kMaxFastKey || cv > TapeNode::kMaxFastVal) [[unlikely]] {
                    if (ck > TapeNode::kMaxFastKey) ck = TapeNode::kKeySentinel;
                    if (cv > TapeNode::kMaxFastVal) cv = TapeNode::kValSentinel;
                    tape.overflows().push_back(OverflowSpan{leaf_idx, cn.key_size, cn.value_size});
                }
                const bool bval = (cn.kind == NodeKind::Bool) && cn.value_size > 0u &&
                                  (val_at(c)[0] == 't' || val_at(c)[0] == 'T' ||
                                   val_at(c)[0] == '1' || val_at(c)[0] == 'y' || val_at(c)[0] == 'o');
                *out++ = TapeNode::make_fast_leaf(
                    cn.kind, cur_idx, cn.key, ck, cn.value, cv, bval, cn.key_in_arena(), cn.value_in_arena());
            }
        }
        tape_base[cur_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
    } else {
        uint32_t v_pack = n.value_size;
        if (v_pack > TapeNode::kMaxFastVal) [[unlikely]] {
            if (k_pack != TapeNode::kKeySentinel) {
                tape.overflows().push_back(OverflowSpan{cur_idx, n.key_size, n.value_size});
            }
            v_pack = TapeNode::kValSentinel;
        }
        const bool bval = (n.kind == NodeKind::Bool) && n.value_size > 0u &&
                          (val_at(id)[0] == 't' || val_at(id)[0] == 'T');
        *out++ = TapeNode::make_fast_leaf(
            n.kind, parent_tape_idx, n.key, k_pack, n.value, v_pack, bval, n.key_in_arena(), n.value_in_arena());
    }
}

} // namespace flexser::core

// ============================================================================
// 7. Lexy-Inspired `flexser::dsl` Highway Escape-Hatch Kernels
// ============================================================================
namespace flexser::dsl::detail {

HWY_BEFORE_NAMESPACE();

HWY_ATTR const char* skip_ascii_ws_wide(const char* cur, const char* end) noexcept {
#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 16> d16;
    const size_t N16 = hn::Lanes(d16);
    const auto v_sp16  = hn::Set(d16, uint8_t(' '));
    const auto v_lf16  = hn::Set(d16, uint8_t('\n'));
    const auto v_cr16  = hn::Set(d16, uint8_t('\r'));
    const auto v_tab16 = hn::Set(d16, uint8_t('\t'));
    while (static_cast<size_t>(end - cur) >= N16) {
        const auto v = hn::LoadU(d16, reinterpret_cast<const uint8_t*>(cur));
        if (hn::AllTrue(d16, hn::Eq(v, v_sp16))) {
            cur += N16;
            continue;
        }
        const auto ws = hn::Or(hn::Or(hn::Eq(v, v_sp16), hn::Eq(v, v_lf16)),
                               hn::Or(hn::Eq(v, v_cr16), hn::Eq(v, v_tab16)));
        const auto non_ws = hn::Not(ws);
        if (!hn::AllFalse(d16, non_ws)) {
            return cur + static_cast<size_t>(hn::FindKnownFirstTrue(d16, non_ws));
        }
        cur += N16;
    }
#endif
    while (cur < end && is_json_ws(*cur)) ++cur;
    return cur;
}

HWY_ATTR ErrorCode scan_json_quoted_wide(
    const char* start, const char* cur, const char* end, bool validate_utf8,
    const char*& out_close_quote, const char*& out_first_bs, bool& out_has_escape,
    size_t& out_err_off, const char* base) noexcept {
    const char* p = cur;
    bool saw_hi = (p < end && static_cast<uint8_t>(*p) >= 0x80u);

#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 16> d16;
    const size_t N16 = hn::Lanes(d16);
    const auto v_dq16 = hn::Set(d16, uint8_t('"'));
    const auto v_bs16 = hn::Set(d16, uint8_t('\\'));
    const auto v_20_16 = hn::Set(d16, 0x20u);
    const auto v_80_16 = hn::Set(d16, 0x80u);
    for (int step16 = 0; step16 < 2 && static_cast<size_t>(end - p) >= N16; ++step16) {
        const auto v = hn::LoadU(d16, reinterpret_cast<const uint8_t*>(p));
        if (!hn::AllTrue(d16, hn::Lt(v, v_80_16))) saw_hi = true;
        const auto m = hn::Or(hn::Or(hn::Eq(v, v_dq16), hn::Eq(v, v_bs16)), hn::Lt(v, v_20_16));
        if (!hn::AllFalse(d16, m)) {
            p += static_cast<size_t>(hn::FindKnownFirstTrue(d16, m));
            goto found_first;
        }
        p += N16;
    }
    {
        const hn::CappedTag<uint8_t, 64> d64;
        const size_t N64 = hn::Lanes(d64);
        const auto v_dq = hn::Set(d64, uint8_t('"'));
        const auto v_bs = hn::Set(d64, uint8_t('\\'));
        const auto v_20 = hn::Set(d64, 0x20u);
        auto v_any_hi   = hn::Zero(d64);
        while (static_cast<size_t>(end - p) >= N64) {
            const auto v = hn::LoadU(d64, reinterpret_cast<const uint8_t*>(p));
            v_any_hi = hn::Or(v_any_hi, v);
            const auto m = hn::Or(hn::Or(hn::Eq(v, v_dq), hn::Eq(v, v_bs)), hn::Lt(v, v_20));
            if (!hn::AllFalse(d64, m)) {
                if (!hn::AllTrue(d64, hn::Lt(v_any_hi, hn::Set(d64, 0x80u)))) saw_hi = true;
                p += static_cast<size_t>(hn::FindKnownFirstTrue(d64, m));
                goto found_first;
            }
            p += N64;
        }
        if (!hn::AllTrue(d64, hn::Lt(v_any_hi, hn::Set(d64, 0x80u)))) saw_hi = true;
    }
#endif

    while (p < end) {
        const uint8_t b = static_cast<uint8_t>(*p);
        if (b >= 0x80u) saw_hi = true;
        if (b == uint8_t('"') || b == uint8_t('\\') || b < 0x20u) goto found_first;
        ++p;
    }
    out_err_off = static_cast<size_t>(end - base);
    return ErrorCode::UnclosedQuote;

found_first:
    if (static_cast<uint8_t>(*p) < 0x20u) [[unlikely]] {
        out_err_off = static_cast<size_t>(p - base);
        return ErrorCode::InvalidSyntax;
    }
    if (*p == '"') [[likely]] {
        if (validate_utf8 && saw_hi) {
            const char* ustart = (cur > start && static_cast<uint8_t>(*(cur - 1)) < 0x80u) ? cur : start;
            const size_t vlen = static_cast<size_t>(p - ustart);
            const size_t ok_len = utf8::valid_up_to(std::string_view(ustart, vlen));
            if (ok_len != vlen) [[unlikely]] {
                out_err_off = static_cast<size_t>((ustart + ok_len) - base);
                return ErrorCode::InvalidUtf8;
            }
        }
        out_has_escape = false;
        out_first_bs = nullptr;
        out_close_quote = p;
        return ErrorCode::Ok;
    }

    out_has_escape = true;
    out_first_bs = p;
    for (;;) {
        if (p + 1 >= end) [[unlikely]] {
            out_err_off = static_cast<size_t>(end - base);
            return ErrorCode::UnclosedQuote;
        }
        if (static_cast<uint8_t>(p[1]) < 0x20u) [[unlikely]] {
            out_err_off = static_cast<size_t>((p + 1) - base);
            return ErrorCode::InvalidSyntax;
        }
        p += 2;
#if HWY_TARGET != HWY_SCALAR
        while (static_cast<size_t>(end - p) >= N16) {
            const auto v = hn::LoadU(d16, reinterpret_cast<const uint8_t*>(p));
            const auto m = hn::Or(hn::Or(hn::Eq(v, v_dq16), hn::Eq(v, v_bs16)), hn::Lt(v, v_20_16));
            if (hn::AllFalse(d16, m)) {
                p += N16;
                continue;
            }
            p += static_cast<size_t>(hn::FindKnownFirstTrue(d16, m));
            goto check_esc_hit;
        }
#endif
        while (p < end) {
            const uint8_t b = static_cast<uint8_t>(*p);
            if (b == uint8_t('"') || b == uint8_t('\\') || b < 0x20u) break;
            ++p;
        }
    check_esc_hit:
        if (p >= end) [[unlikely]] {
            out_err_off = static_cast<size_t>(end - base);
            return ErrorCode::UnclosedQuote;
        }
        if (static_cast<uint8_t>(*p) < 0x20u) [[unlikely]] {
            out_err_off = static_cast<size_t>(p - base);
            return ErrorCode::InvalidSyntax;
        }
        if (*p == '\\') continue;
        out_close_quote = p;
        return ErrorCode::Ok;
    }
}

HWY_ATTR ErrorCode unescape_json_bounded_wide(
    const char* start, const char* first_bs, const char* close_quote,
    bool validate_utf8, char* dst, size_t& out_written, size_t& out_err_off, const char* base) noexcept {
    const size_t prefix_len = static_cast<size_t>(first_bs - start);
    if (prefix_len > 0u) {
        if (validate_utf8) {
            const size_t ok_len = utf8::valid_up_to(std::string_view(start, prefix_len));
            if (ok_len != prefix_len) [[unlikely]] {
                out_err_off = static_cast<size_t>((start + ok_len) - base);
                return ErrorCode::InvalidUtf8;
            }
        }
        if (dst != nullptr) std::memcpy(dst, start, prefix_len);
    }

    char* out = dst ? (dst + prefix_len) : nullptr;
    const char* p = first_bs;

#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 16> d16;
    const size_t N16 = hn::Lanes(d16);
    const auto v_bs = hn::Set(d16, uint8_t('\\'));
    const auto v_80 = hn::Set(d16, 0x80u);
#endif

    while (p < close_quote) {
        const char* const bs_ptr = p;
        ++p;
        const uint8_t esc = static_cast<uint8_t>(*p++);
        const char simple = escape::detail::kStandardBackslashLut[esc];
        if (simple != 0) [[likely]] {
            if (out) *out++ = simple;
        } else if (esc == 'u') {
            char ubuf[4];
            char* up = out ? out : ubuf;
            size_t rel = 0;
            const size_t rem = static_cast<size_t>(close_quote - p);
            if (!escape::detail::decode_u16_escape(p, rem, rel, up)) [[unlikely]] {
                out_err_off = static_cast<size_t>(bs_ptr - base);
                return ErrorCode::InvalidEscape;
            }
            p += rel;
            if (out) out = up;
        } else [[unlikely]] {
            out_err_off = static_cast<size_t>(bs_ptr - base);
            return ErrorCode::InvalidEscape;
        }

        const char* const seg_start = p;
        bool seg_hi = false;
#if HWY_TARGET != HWY_SCALAR
        while (static_cast<size_t>(close_quote - p) >= N16) {
            const auto v = hn::LoadU(d16, reinterpret_cast<const uint8_t*>(p));
            if (out) hn::StoreU(v, d16, reinterpret_cast<uint8_t*>(out));
            if (!hn::AllTrue(d16, hn::Lt(v, v_80))) seg_hi = true;
            const auto m = hn::Eq(v, v_bs);
            if (hn::AllFalse(d16, m)) {
                p += N16;
                if (out) out += N16;
                continue;
            }
            const size_t hit = static_cast<size_t>(hn::FindKnownFirstTrue(d16, m));
            p += hit;
            if (out) out += hit;
            goto finish_seg;
        }
#endif
        while (p < close_quote && *p != '\\') {
            if (static_cast<uint8_t>(*p) >= 0x80u) seg_hi = true;
            if (out) *out++ = *p;
            ++p;
        }
    finish_seg:
        if (validate_utf8 && seg_hi) {
            const size_t slen = static_cast<size_t>(p - seg_start);
            const size_t ok_len = utf8::valid_up_to(std::string_view(seg_start, slen));
            if (ok_len != slen) [[unlikely]] {
                out_err_off = static_cast<size_t>((seg_start + ok_len) - base);
                return ErrorCode::InvalidUtf8;
            }
        }
    }
    out_written = out ? static_cast<size_t>(out - dst) : 0u;
    return ErrorCode::Ok;
}

HWY_ATTR ErrorCode scan_or_unescape_json_wide(
    const char* start, const char* cur, const char* end,
    bool validate_utf8, bool prefix_has_hi, bool need_output,
    StringArena* opt_arena, std::string* opt_target_str, uint32_t& out_arena_off,
    const char*& out_data, size_t& out_len, bool& out_escaped,
    const char*& out_after_quote, size_t& out_err_off, const char* base) noexcept {
    const char* p = cur;
    bool saw_hi = prefix_has_hi;

    if (p < end && *p != '\\' && *p != '"' && static_cast<uint8_t>(*p) >= 0x20u) {
#if HWY_TARGET != HWY_SCALAR
        namespace hn = hwy::HWY_NAMESPACE;
        const hn::CappedTag<uint8_t, 16> d16;
        const size_t N16 = hn::Lanes(d16);
        const auto v_dq16 = hn::Set(d16, uint8_t('"'));
        const auto v_bs16 = hn::Set(d16, uint8_t('\\'));
        const auto v_20_16 = hn::Set(d16, 0x20u);
        const auto v_80_16 = hn::Set(d16, 0x80u);
        for (int step16 = 0; step16 < 2 && static_cast<size_t>(end - p) >= N16; ++step16) {
            const auto v = hn::LoadU(d16, reinterpret_cast<const uint8_t*>(p));
            if (!hn::AllTrue(d16, hn::Lt(v, v_80_16))) saw_hi = true;
            const auto m = hn::Or(hn::Or(hn::Eq(v, v_dq16), hn::Eq(v, v_bs16)), hn::Lt(v, v_20_16));
            if (!hn::AllFalse(d16, m)) {
                p += static_cast<size_t>(hn::FindKnownFirstTrue(d16, m));
                goto at_stop;
            }
            p += N16;
        }
        const hn::CappedTag<uint8_t, 64> d64;
        const size_t N64 = hn::Lanes(d64);
        const auto v_dq = hn::Set(d64, uint8_t('"'));
        const auto v_bs = hn::Set(d64, uint8_t('\\'));
        const auto v_20 = hn::Set(d64, 0x20u);
        auto v_any_hi   = hn::Zero(d64);
        while (static_cast<size_t>(end - p) >= N64) {
            const auto v = hn::LoadU(d64, reinterpret_cast<const uint8_t*>(p));
            v_any_hi = hn::Or(v_any_hi, v);
            const auto m = hn::Or(hn::Or(hn::Eq(v, v_dq), hn::Eq(v, v_bs)), hn::Lt(v, v_20));
            if (!hn::AllFalse(d64, m)) {
                if (!hn::AllTrue(d64, hn::Lt(v_any_hi, hn::Set(d64, 0x80u)))) saw_hi = true;
                p += static_cast<size_t>(hn::FindKnownFirstTrue(d64, m));
                goto at_stop;
            }
            p += N64;
        }
        if (!hn::AllTrue(d64, hn::Lt(v_any_hi, hn::Set(d64, 0x80u)))) saw_hi = true;
#endif
        while (end - p >= 8) {
            const uint64_t w = flexser::detail::load_u64_le(p);
            const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
            if (m == 0ULL) [[likely]] {
                if ((w & 0x8080808080808080ULL) != 0ULL) saw_hi = true;
                p += 8u;
                continue;
            }
            const size_t hit = static_cast<size_t>(std::countr_zero(m) >> 3);
            if (hit > 0u && ((w << ((8u - hit) * 8u)) & 0x8080808080808080ULL) != 0ULL) saw_hi = true;
            p += hit;
            goto at_stop;
        }
        while (p < end) {
            const uint8_t b = static_cast<uint8_t>(*p);
            if (b == uint8_t('"') || b == uint8_t('\\') || b < 0x20u) goto at_stop;
            if (b >= 0x80u) saw_hi = true;
            ++p;
        }
        out_err_off = static_cast<size_t>(end - base);
        return ErrorCode::UnclosedQuote;
    }

at_stop:
    if (p >= end) [[unlikely]] {
        out_err_off = static_cast<size_t>(end - base);
        return ErrorCode::UnclosedQuote;
    }
    if (static_cast<uint8_t>(*p) < 0x20u) [[unlikely]] {
        out_err_off = static_cast<size_t>(p - base);
        return ErrorCode::InvalidSyntax;
    }
    const char* const vstart = prefix_has_hi ? start : cur;
    if (*p == '"') [[likely]] {
        const size_t slen = static_cast<size_t>(p - start);
        if (validate_utf8 && saw_hi && p > vstart) {
            const size_t vlen = static_cast<size_t>(p - vstart);
            const size_t ok_len = utf8::valid_up_to(std::string_view(vstart, vlen));
            if (ok_len != vlen) [[unlikely]] {
                out_err_off = static_cast<size_t>((vstart + ok_len) - base);
                return ErrorCode::InvalidUtf8;
            }
        }
        out_escaped = false;
        out_data = start;
        out_len = slen;
        out_after_quote = p + 1u;
        return ErrorCode::Ok;
    }

    const size_t prefix_len = static_cast<size_t>(p - start);
    if (validate_utf8 && saw_hi && p > vstart) {
        const size_t vlen = static_cast<size_t>(p - vstart);
        const size_t ok_len = utf8::valid_up_to(std::string_view(vstart, vlen));
        if (ok_len != vlen) [[unlikely]] {
            out_err_off = static_cast<size_t>((vstart + ok_len) - base);
            return ErrorCode::InvalidUtf8;
        }
    }

    char stack_unesc[4096];
    static thread_local std::string tls_unesc;
    char* buf = nullptr;
    size_t cap = 0;
    size_t pos = 0;
    const bool using_arena = (need_output && opt_arena != nullptr);
    bool using_heap_tls = false;

    if (need_output) {
        if (using_arena) {
            const size_t max_rem = static_cast<size_t>(end - start);
            const size_t init_cap = std::min<size_t>(max_rem + 24u, std::max<size_t>(prefix_len + 256u, 256u));
            buf = opt_arena->alloc_raw(init_cap, out_arena_off);
            cap = init_cap;
        } else if (prefix_len + 64u <= sizeof(stack_unesc)) [[likely]] {
            buf = stack_unesc;
            cap = sizeof(stack_unesc);
        } else {
            using_heap_tls = true;
            if (tls_unesc.size() < prefix_len + 256u) tls_unesc.resize(prefix_len + 256u);
            buf = tls_unesc.data();
            cap = tls_unesc.size();
        }
        if (prefix_len > 0u) {
            std::memcpy(buf, start, prefix_len);
            pos = prefix_len;
        }
    }

    auto grow_buf = [&](size_t extra) {
        const size_t next = std::max<size_t>(pos + extra + 64u, cap * 2u);
        if (using_arena) {
            uint32_t new_off = 0;
            char* nb = opt_arena->alloc_raw(next, new_off);
            if (pos > 0u) std::memcpy(nb, buf, pos);
            out_arena_off = new_off;
            buf = nb;
            cap = next;
        } else if (!using_heap_tls) {
            using_heap_tls = true;
            if (tls_unesc.size() < next) tls_unesc.resize(next);
            if (pos > 0u) std::memcpy(tls_unesc.data(), stack_unesc, pos);
            buf = tls_unesc.data();
            cap = tls_unesc.size();
        } else {
            tls_unesc.resize(next);
            buf = tls_unesc.data();
            cap = tls_unesc.size();
        }
    };

#if HWY_TARGET != HWY_SCALAR
    namespace hn = hwy::HWY_NAMESPACE;
    const hn::CappedTag<uint8_t, 16> d16;
    const size_t N16 = hn::Lanes(d16);
    const auto v_dq16 = hn::Set(d16, uint8_t('"'));
    const auto v_bs16 = hn::Set(d16, uint8_t('\\'));
    const auto v_20_16 = hn::Set(d16, 0x20u);
    const auto v_80_16 = hn::Set(d16, 0x80u);
#endif

    for (;;) {
        const char* const bs_ptr = p;
        if (p + 1 >= end) [[unlikely]] {
            out_err_off = static_cast<size_t>(end - base);
            return ErrorCode::UnclosedQuote;
        }
        ++p;
        const uint8_t esc = static_cast<uint8_t>(*p++);
        if (need_output && pos + 8u > cap) [[unlikely]] grow_buf(256u);
        const char simple = escape::detail::kStandardBackslashLut[esc];
        if (simple != 0) [[likely]] {
            if (need_output) buf[pos++] = simple;
        } else if (esc == 'u') {
            char ubuf[4];
            char* up = need_output ? (buf + pos) : ubuf;
            size_t rel = 0;
            if (!escape::detail::decode_u16_escape(p, static_cast<size_t>(end - p), rel, up)) [[unlikely]] {
                out_err_off = static_cast<size_t>(bs_ptr - base);
                return ErrorCode::InvalidEscape;
            }
            p += rel;
            if (need_output) pos = static_cast<size_t>(up - buf);
        } else [[unlikely]] {
            out_err_off = static_cast<size_t>(bs_ptr - base);
            return ErrorCode::InvalidEscape;
        }

        const char* const seg_start = p;
        bool seg_hi = false;
#if HWY_TARGET != HWY_SCALAR
        while (static_cast<size_t>(end - p) >= N16) {
            if (need_output && pos + N16 > cap) [[unlikely]] grow_buf(512u);
            const auto v = hn::LoadU(d16, reinterpret_cast<const uint8_t*>(p));
            if (need_output) hn::StoreU(v, d16, reinterpret_cast<uint8_t*>(buf + pos));
            const auto m = hn::Or(hn::Or(hn::Eq(v, v_dq16), hn::Eq(v, v_bs16)), hn::Lt(v, v_20_16));
            if (hn::AllFalse(d16, m)) {
                if (!hn::AllTrue(d16, hn::Lt(v, v_80_16))) seg_hi = true;
                p += N16;
                pos += N16;
                continue;
            }
            const size_t hit = static_cast<size_t>(hn::FindKnownFirstTrue(d16, m));
            if (!hn::AllTrue(d16, hn::Lt(v, v_80_16))) {
                for (size_t k = 0; k < hit; ++k) {
                    if (static_cast<uint8_t>(p[k]) >= 0x80u) { seg_hi = true; break; }
                }
            }
            p += hit;
            pos += hit;
            goto seg_stop;
        }
#endif
        while (p < end) {
            const uint8_t b = static_cast<uint8_t>(*p);
            if (b == uint8_t('"') || b == uint8_t('\\') || b < 0x20u) goto seg_stop;
            if (b >= 0x80u) seg_hi = true;
            if (need_output) {
                if (pos == cap) [[unlikely]] grow_buf(128u);
                buf[pos++] = static_cast<char>(b);
            }
            ++p;
        }
        out_err_off = static_cast<size_t>(end - base);
        return ErrorCode::UnclosedQuote;

    seg_stop:
        if (static_cast<uint8_t>(*p) < 0x20u) [[unlikely]] {
            out_err_off = static_cast<size_t>(p - base);
            return ErrorCode::InvalidSyntax;
        }
        if (validate_utf8 && seg_hi) {
            const size_t slen = static_cast<size_t>(p - seg_start);
            const size_t ok_len = utf8::valid_up_to(std::string_view(seg_start, slen));
            if (ok_len != slen) [[unlikely]] {
                out_err_off = static_cast<size_t>((seg_start + ok_len) - base);
                return ErrorCode::InvalidUtf8;
            }
        }
        if (*p == '\\') continue;
        out_escaped = true;
        out_after_quote = p + 1u;
        if (need_output) {
            if (using_arena) {
                opt_arena->commit_used(out_arena_off, pos);
                out_data = buf;
            } else if (opt_target_str != nullptr) {
                opt_target_str->assign(buf, pos);
                out_data = opt_target_str->data();
            } else {
                if (!using_heap_tls) {
                    tls_unesc.assign(buf, pos);
                    out_data = tls_unesc.data();
                } else {
                    out_data = buf;
                }
            }
            out_len = pos;
        } else {
            out_data = start;
            out_len = 0u;
        }
        return ErrorCode::Ok;
    }
}


ErrorCode unescape_json_to_string_wide(
    const char* start, const char* first_bs, const char* end,
    uint8_t utf8_mode, bool prefix_already_copied, std::string& target, const char*& out_after_quote,
    size_t& out_err_off, const char* base) noexcept {
    const bool validate_utf8 = (utf8_mode != 0u);
    const size_t prefix_len = static_cast<size_t>(first_bs - start);
    if (target.size() >= prefix_len + 8u) [[likely]] {
        uint64_t hi_post = (utf8_mode == 2u) ? 0x8000000000000000ULL : 0ULL;
        char* dst = target.data();
        size_t cap = target.size();
        if (!prefix_already_copied && prefix_len > 0u) {
            if (prefix_len <= 64u && cap >= 64u && static_cast<size_t>(end - start) >= 64u) [[likely]] {
                std::memcpy(dst, start, 16u);
                if (prefix_len > 16u) std::memcpy(dst + 16u, start + 16u, 16u);
                if (prefix_len > 32u) std::memcpy(dst + 32u, start + 32u, 16u);
                if (prefix_len > 48u) std::memcpy(dst + 48u, start + 48u, 16u);
            } else {
                std::memcpy(dst, start, prefix_len);
            }
        }
        size_t wpos = prefix_len;
        const char* p = first_bs;
        const char* const safe16 = (end - start >= 16) ? (end - 16) : start;
        const char* const safe8  = (end - start >= 8)  ? (end - 8)  : start;
        for (;;) {
            const char* const bs_ptr = p;
            if (p + 1 >= end) [[unlikely]] { out_err_off = static_cast<size_t>(end - base); return ErrorCode::UnclosedQuote; }
            ++p;
            const uint8_t esc = static_cast<uint8_t>(*p++);
            if (wpos + 4u > cap) [[unlikely]] {
                target.resize(cap + 128u);
                dst = target.data();
                cap = target.size();
            }
            const char simple = escape::detail::kStandardBackslashLut[esc];
            if (simple != 0) [[likely]] {
                dst[wpos++] = simple;
            } else if (esc == 'u') {
                char* up = dst + wpos;
                size_t rel = 0;
                if (!escape::detail::decode_u16_escape(p, static_cast<size_t>(end - p), rel, up)) [[unlikely]] {
                    out_err_off = static_cast<size_t>(bs_ptr - base);
                    return ErrorCode::InvalidEscape;
                }
                p += rel;
                wpos = static_cast<size_t>(up - dst);
            } else [[unlikely]] {
                out_err_off = static_cast<size_t>(bs_ptr - base);
                return ErrorCode::InvalidEscape;
            }
            while (p <= safe16 && wpos + 16u <= cap) {
                const uint64_t w0 = flexser::detail::load_u64_le(p);
                const uint64_t w1 = flexser::detail::load_u64_le(p + 8u);
                std::memcpy(dst + wpos, &w0, 8u);
                std::memcpy(dst + wpos + 8u, &w1, 8u);
                const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<'"'>(w0);
                if (m0 != 0ULL) {
                    const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                    if (validate_utf8 && hit > 0u) hi_post |= (w0 << ((8u - hit) * 8u));
                    p += hit; wpos += hit; goto inp_hit;
                }
                if (validate_utf8) hi_post |= w0;
                const uint64_t m1 = simd::quote_bs_ctrl_mask_u64<'"'>(w1);
                if (m1 != 0ULL) {
                    const size_t hit = static_cast<size_t>(std::countr_zero(m1) >> 3);
                    if (validate_utf8 && hit > 0u) hi_post |= (w1 << ((8u - hit) * 8u));
                    p += 8u + hit; wpos += 8u + hit; goto inp_hit;
                }
                if (validate_utf8) hi_post |= w1;
                p += 16u; wpos += 16u;
            }
            while (p <= safe8) {
                const uint64_t w = flexser::detail::load_u64_le(p);
                const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
                if (m == 0ULL) {
                    if (validate_utf8) hi_post |= w;
                    if (wpos + 8u > cap) [[unlikely]] { target.resize(cap + 128u); dst = target.data(); cap = target.size(); }
                    std::memcpy(dst + wpos, &w, 8u);
                    p += 8u; wpos += 8u;
                    continue;
                }
                const size_t hit = static_cast<size_t>(std::countr_zero(m) >> 3);
                if (hit > 0u) {
                    if (validate_utf8) hi_post |= (w << ((8u - hit) * 8u));
                    if (wpos + hit > cap) [[unlikely]] { target.resize(cap + 128u); dst = target.data(); cap = target.size(); }
                    if (hit >= 4u) {
                        std::memcpy(dst + wpos, p, 4u);
                        std::memcpy(dst + wpos + hit - 4u, p + hit - 4u, 4u);
                    } else {
                        dst[wpos] = p[0];
                        if (hit > 1u) dst[wpos + 1u] = p[1];
                        if (hit > 2u) dst[wpos + 2u] = p[2];
                    }
                    p += hit; wpos += hit;
                }
                goto inp_hit;
            }
            while (p < end) {
                const uint8_t b = static_cast<uint8_t>(*p);
                if (b == '"' || b == '\\' || b < 0x20u) goto inp_hit;
                if (validate_utf8) hi_post |= (static_cast<uint64_t>(b) << 56);
                if (wpos == cap) [[unlikely]] {
                    target.resize(cap + 128u);
                    dst = target.data();
                    cap = target.size();
                }
                dst[wpos++] = static_cast<char>(b);
                ++p;
            }
            out_err_off = static_cast<size_t>(end - base);
            return ErrorCode::UnclosedQuote;
        inp_hit:
            if (static_cast<uint8_t>(*p) < 0x20u) [[unlikely]] {
                out_err_off = static_cast<size_t>(p - base);
                return ErrorCode::InvalidSyntax;
            }
            if (*p == '\\') continue;
            if (validate_utf8 && (hi_post & 0x8080808080808080ULL) != 0ULL) {
                if (!simd::is_valid_utf8_l1(dst, wpos)) [[unlikely]] {
                    uint32_t dummy = 0; const char* od = nullptr; size_t ol = 0; bool esc_f = false;
                    return scan_or_unescape_json_wide(start, first_bs, end, true, false, false,
                                                      nullptr, nullptr, dummy, od, ol, esc_f, out_after_quote, out_err_off, base);
                }
            }
            if (wpos != cap) [[unlikely]] target.resize(wpos);
            out_after_quote = p + 1u;
            return ErrorCode::Ok;
        }
    }

    char sbuf[2048];
    if (prefix_len >= 1920u) [[unlikely]] {
        uint32_t dummy = 0; const char* od = nullptr; size_t ol = 0; bool esc = false;
        return scan_or_unescape_json_wide(start, first_bs, end, validate_utf8, validate_utf8, true,
                                          nullptr, &target, dummy, od, ol, esc, out_after_quote, out_err_off, base);
    }
    if (prefix_len > 0u) std::memcpy(sbuf, start, prefix_len);
    size_t wpos = prefix_len;
    const char* p = first_bs;
    const char* const safe16 = (end - start >= 16) ? (end - 16) : start;
    const char* const safe8  = (end - start >= 8)  ? (end - 8)  : start;

    for (;;) {
        const char* const bs_ptr = p;
        if (p + 1 >= end) [[unlikely]] { out_err_off = static_cast<size_t>(end - base); return ErrorCode::UnclosedQuote; }
        ++p;
        const uint8_t esc = static_cast<uint8_t>(*p++);
        if (wpos >= 1980u) [[unlikely]] {
            uint32_t dummy = 0; const char* od = nullptr; size_t ol = 0; bool esc_f = false;
            return scan_or_unescape_json_wide(start, first_bs, end, validate_utf8, validate_utf8, true,
                                              nullptr, &target, dummy, od, ol, esc_f, out_after_quote, out_err_off, base);
        }
        const char simple = escape::detail::kStandardBackslashLut[esc];
        if (simple != 0) [[likely]] {
            sbuf[wpos++] = simple;
        } else if (esc == 'u') {
            char* up = sbuf + wpos;
            size_t rel = 0;
            if (!escape::detail::decode_u16_escape(p, static_cast<size_t>(end - p), rel, up)) [[unlikely]] {
                out_err_off = static_cast<size_t>(bs_ptr - base);
                return ErrorCode::InvalidEscape;
            }
            p += rel;
            wpos = static_cast<size_t>(up - sbuf);
        } else [[unlikely]] {
            out_err_off = static_cast<size_t>(bs_ptr - base);
            return ErrorCode::InvalidEscape;
        }

        const char* const seg_start = p;
        uint64_t seg_hi = 0ULL;
        while (p <= safe16 && wpos <= 2016u) {
            const uint64_t w0 = flexser::detail::load_u64_le(p);
            const uint64_t w1 = flexser::detail::load_u64_le(p + 8u);
            std::memcpy(sbuf + wpos, &w0, 8u);
            std::memcpy(sbuf + wpos + 8u, &w1, 8u);
            const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<'"'>(w0);
            if (m0 != 0ULL) {
                const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                if (validate_utf8 && hit > 0u) seg_hi |= (w0 << ((8u - hit) * 8u));
                p += hit; wpos += hit;
                goto seg_hit;
            }
            if (validate_utf8) seg_hi |= w0;
            const uint64_t m1 = simd::quote_bs_ctrl_mask_u64<'"'>(w1);
            if (m1 != 0ULL) {
                const size_t hit = static_cast<size_t>(std::countr_zero(m1) >> 3);
                if (validate_utf8 && hit > 0u) seg_hi |= (w1 << ((8u - hit) * 8u));
                p += 8u + hit; wpos += 8u + hit;
                goto seg_hit;
            }
            if (validate_utf8) seg_hi |= w1;
            p += 16u; wpos += 16u;
        }
        while (p <= safe8 && wpos <= 2032u) {
            const uint64_t w = flexser::detail::load_u64_le(p);
            std::memcpy(sbuf + wpos, &w, 8u);
            const uint64_t m = simd::quote_bs_ctrl_mask_u64<'"'>(w);
            if (m == 0ULL) [[likely]] { if (validate_utf8) seg_hi |= w; p += 8u; wpos += 8u; continue; }
            const size_t hit = static_cast<size_t>(std::countr_zero(m) >> 3);
            if (validate_utf8 && hit > 0u) seg_hi |= (w << ((8u - hit) * 8u));
            p += hit; wpos += hit;
            goto seg_hit;
        }
        while (p < end && wpos < 2040u) {
            const uint8_t b = static_cast<uint8_t>(*p);
            if (b == '"' || b == '\\' || b < 0x20u) goto seg_hit;
            if (validate_utf8) seg_hi |= (static_cast<uint64_t>(b) << 56);
            sbuf[wpos++] = static_cast<char>(b);
            ++p;
        }
        if (wpos >= 2040u) [[unlikely]] {
            uint32_t dummy = 0; const char* od = nullptr; size_t ol = 0; bool esc_f = false;
            return scan_or_unescape_json_wide(start, first_bs, end, validate_utf8, validate_utf8, true,
                                              nullptr, &target, dummy, od, ol, esc_f, out_after_quote, out_err_off, base);
        }
        out_err_off = static_cast<size_t>(end - base);
        return ErrorCode::UnclosedQuote;

    seg_hit:
        if (static_cast<uint8_t>(*p) < 0x20u) [[unlikely]] {
            out_err_off = static_cast<size_t>(p - base);
            return ErrorCode::InvalidSyntax;
        }
        if (validate_utf8 && (seg_hi & 0x8080808080808080ULL) != 0ULL) {
            const char* u = seg_start;
            while (u < p) {
                while (p - u >= 8 && (flexser::detail::load_u64_le(u) & 0x8080808080808080ULL) == 0ULL) u += 8u;
                while (u < p && static_cast<uint8_t>(*u) < 0x80u) ++u;
                if (!simd::step_utf8_run(u, p)) [[unlikely]] {
                    out_err_off = static_cast<size_t>(u - base);
                    return ErrorCode::InvalidUtf8;
                }
            }
        }
        if (*p == '\\') continue;
        target.assign(sbuf, wpos);
        out_after_quote = p + 1u;
        return ErrorCode::Ok;
    }
}

HWY_AFTER_NAMESPACE();

} // namespace flexser::dsl::detail
