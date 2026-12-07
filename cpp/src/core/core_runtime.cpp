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

const char* target_name() noexcept { return hwy_detail::target_name_impl(); }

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

HWY_ATTR size_t scan_escaped_copy_wide(const char* buf, size_t len, char* out) noexcept {
    return hwy_detail::scan_escaped_prefix<true, 0x20u, uint8_t('"'), uint8_t('\\')>(buf, len, out);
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
        if (b <= 0x7Fu) set_tr(b, 0, 0);
        else if (b >= 0x80u && b <= 0xBFu) {
            set_tr(b, 12, 0); set_tr(b, 18, 12); set_tr(b, 24, 18);
            if (b >= 0xA0u) set_tr(b, 30, 12);
            if (b <= 0x9Fu) set_tr(b, 36, 12);
            if (b >= 0x90u) set_tr(b, 42, 18);
            if (b <= 0x8Fu) set_tr(b, 48, 18);
        } else if (b >= 0xC2u && b <= 0xDFu) set_tr(b, 0, 12);
        else if (b == 0xE0u) set_tr(b, 0, 30);
        else if ((b >= 0xE1u && b <= 0xECu) || (b >= 0xEEu && b <= 0xEFu)) set_tr(b, 0, 18);
        else if (b == 0xEDu) set_tr(b, 0, 36);
        else if (b == 0xF0u) set_tr(b, 0, 42);
        else if (b >= 0xF1u && b <= 0xF3u) set_tr(b, 0, 24);
        else if (b == 0xF4u) set_tr(b, 0, 48);
    }
    return tbl;
}();

[[nodiscard]] constexpr uint32_t step(uint32_t s, uint8_t b) noexcept {
    return static_cast<uint32_t>((kUtf8Dfa[b] >> s) & 0x3Fu);
}

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
alignas(16) inline constexpr uint8_t kUtf8T1Hi[16] = {
    0x02,0x02,0x02,0x02, 0x02,0x02,0x02,0x02, 0x80,0x80,0x80,0x80, 0x21,0x01,0x15,0x49
};
alignas(16) inline constexpr uint8_t kUtf8T1Lo[16] = {
    0xE7,0xA3,0x83,0x83, 0x8B,0xCB,0xCB,0xCB, 0xCB,0xCB,0xCB,0xCB, 0xCB,0xDB,0xCB,0xCB
};
alignas(16) inline constexpr uint8_t kUtf8T2Hi[16] = {
    0x01,0x01,0x01,0x01, 0x01,0x01,0x01,0x01, 0xE6,0xAE,0xBA,0xBA, 0x01,0x01,0x01,0x01
};

[[nodiscard]] FLEXSER_AINLINE uint8x16_t neon_utf8_err16(
    uint8x16_t p3, uint8x16_t p2, uint8x16_t p1, uint8x16_t cur,
    uint8x16_t t1_hi, uint8x16_t t1_lo, uint8x16_t t2_hi) noexcept {
    const uint8x16_t sc = vandq_u8(
        vandq_u8(vqtbl1q_u8(t1_hi, vshrq_n_u8(p1, 4)),
                 vqtbl1q_u8(t1_lo, vandq_u8(p1, vdupq_n_u8(0x0Fu)))),
        vqtbl1q_u8(t2_hi, vshrq_n_u8(cur, 4)));
    const uint8x16_t m23 = vandq_u8(
        vorrq_u8(vcgtq_u8(p2, vdupq_n_u8(0xDFu)), vcgtq_u8(p3, vdupq_n_u8(0xEFu))),
        vdupq_n_u8(0x80u));
    return veorq_u8(sc, m23);
}
#endif

[[nodiscard]] size_t valid_up_to_simd(const uint8_t* buf, size_t len) noexcept {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    size_t i = 0;
    while (len - i >= 64u) {
        const uint8x16_t v0 = vld1q_u8(buf + i + 0),  v1 = vld1q_u8(buf + i + 16);
        const uint8x16_t v2 = vld1q_u8(buf + i + 32), v3 = vld1q_u8(buf + i + 48);
        if (vmaxvq_u8(vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3))) >= 0x80u) break;
        i += 64u;
    }
    if (len - i < 32u) return i + valid_up_to_scalar(buf + i, len - i);

    const uint8x16_t t1_hi = vld1q_u8(kUtf8T1Hi), t1_lo = vld1q_u8(kUtf8T1Lo), t2_hi = vld1q_u8(kUtf8T2Hi);
    const size_t simd_start = i;
    uint8x16_t err0 = vdupq_n_u8(0u), err1 = vdupq_n_u8(0u);
    if (i < 3u) {
        const uint8x16_t z = vdupq_n_u8(0u), c0 = vld1q_u8(buf + i);
        err0 = neon_utf8_err16(vextq_u8(z, c0, 13), vextq_u8(z, c0, 14), vextq_u8(z, c0, 15), c0, t1_hi, t1_lo, t2_hi);
        i += 16u;
    }
    auto check16 = [&](const uint8_t* ptr) __attribute__((always_inline)) {
        return neon_utf8_err16(vld1q_u8(ptr - 3), vld1q_u8(ptr - 2), vld1q_u8(ptr - 1), vld1q_u8(ptr), t1_hi, t1_lo, t2_hi);
    };
    uint8x16_t err2 = vdupq_n_u8(0u), err3 = vdupq_n_u8(0u);
    while (len - i >= 64u) {
        err0 = vorrq_u8(err0, check16(buf + i + 0));
        err1 = vorrq_u8(err1, check16(buf + i + 16));
        err2 = vorrq_u8(err2, check16(buf + i + 32));
        err3 = vorrq_u8(err3, check16(buf + i + 48));
        i += 64u;
    }
    err0 = vorrq_u8(err0, err2);
    err1 = vorrq_u8(err1, err3);
    while (len - i >= 16u) {
        err0 = vorrq_u8(err0, check16(buf + i));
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

} // namespace

size_t valid_up_to_scalar(const uint8_t* buf, size_t len) noexcept {
    uint32_t s = kAccept;
    size_t last_accept = 0, i = 0;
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
    const uint8x16_t t1_hi = vld1q_u8(kUtf8T1Hi), t1_lo = vld1q_u8(kUtf8T1Lo), t2_hi = vld1q_u8(kUtf8T2Hi);
    uint8x16_t prev = vdupq_n_u8(0u), err = vdupq_n_u8(0u);
    size_t i = 0u;
    while (i + 16u <= len) {
        const uint8x16_t cur = vld1q_u8(buf + i);
        err = vorrq_u8(err, neon_utf8_err16(
            vextq_u8(prev, cur, 13), vextq_u8(prev, cur, 14), vextq_u8(prev, cur, 15), cur, t1_hi, t1_lo, t2_hi));
        prev = cur;
        i += 16u;
    }
    if (len > i) {
        alignas(16) uint8_t tail[16]{};
        std::memcpy(tail, buf + i, len - i);
        const uint8x16_t cur = vld1q_u8(tail);
        err = vorrq_u8(err, neon_utf8_err16(
            vextq_u8(prev, cur, 13), vextq_u8(prev, cur, 14), vextq_u8(prev, cur, 15), cur, t1_hi, t1_lo, t2_hi));
    }
    return vmaxvq_u8(err) == 0u;
#else
    return valid_up_to_scalar(buf, len) == len;
#endif
}

size_t valid_up_to(std::string_view sv) noexcept {
    const auto* p = reinterpret_cast<const uint8_t*>(sv.data());
    return sv.size() < 64u ? valid_up_to_scalar(p, sv.size()) : valid_up_to_simd(p, sv.size());
}

} // namespace flexser::utf8

// ============================================================================
// 3. Escape Decoding (`flexser::escape`) & Numerics (`flexser::num`)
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
            !parse_fixed_hex(src + i + 2u, 4u, u2) || u2 < 0xDC00u || u2 > 0xDFFFu) return false;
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
        if (bs_pos > i) { std::memcpy(out, src + i, bs_pos - i); out += (bs_pos - i); }
        i = bs_pos + 1u;
        if (i >= len) return false;
        const auto esc = static_cast<uint8_t>(src[i++]);
        const char simple = kStandardBackslashLut[esc];
        if (simple != 0) *out++ = simple;
        else if (esc == 'u') { if (!decode_u16_escape(src, len, i, out)) return false; }
        else if (!strict_standard && esc == 'U') {
            uint32_t cp = 0;
            if (i + 8u > len || !parse_fixed_hex(src + i, 8u, cp) || !append_u32_utf8_checked(out, cp)) return false;
            i += 8u;
        } else if (!strict_standard && esc == '0') *out++ = '\0';
        else if (!strict_standard) *out++ = static_cast<char>(esc);
        else return false;
    }
    if (i < len) { std::memcpy(out, src + i, len - i); out += len - i; }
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

namespace flexser::num {
namespace detail {
namespace {

struct Pow5Entry { uint64_t hi; int32_t exp2; };
constexpr int kMinDecExp = -342, kMaxDecExp = 308;
constexpr size_t kPow5Count = static_cast<size_t>(kMaxDecExp - kMinDecExp + 1);

constexpr std::array<Pow5Entry, kPow5Count> kPow5Table = []() consteval {
    std::array<Pow5Entry, kPow5Count> tbl{};
    tbl[static_cast<size_t>(0 - kMinDecExp)] = Pow5Entry{uint64_t{1} << 63, 0};
    {
        uint64_t w2 = uint64_t{1} << 63, w1 = 0, w0 = 0;
        int32_t e2 = 0;
        for (int q = 1; q <= kMaxDecExp; ++q) {
            const U128 m0 = mul_u64_u64(w0, 5), m1 = mul_u64_u64(w1, 5), m2 = mul_u64_u64(w2, 5);
            const uint64_t r0 = m0.lo, r1 = m1.lo + m0.hi, c1 = (r1 < m0.hi) ? 1ULL : 0ULL;
            const uint64_t r2 = m2.lo + m1.hi + c1, c2 = (r2 < m2.lo || (c1 && r2 == m2.lo)) ? 1ULL : 0ULL;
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
                static_cast<uint32_t>(w0 >> 32), static_cast<uint32_t>(w0)};
            uint64_t rem = static_cast<uint64_t>(limbs[0]) >> 30;
            uint32_t ql[6]{};
            for (int k = 0; k < 6; ++k) {
                const uint32_t next_bits = (k + 1 < 6) ? (limbs[k + 1] >> 30) : 0u;
                const uint64_t cur64 = (rem << 32) | ((limbs[k] << 2) | next_bits);
                ql[k] = static_cast<uint32_t>(cur64 / 5ULL);
                rem = cur64 % 5ULL;
            }
            e2 -= 2;
            w2 = (static_cast<uint64_t>(ql[0]) << 32) | ql[1];
            w1 = (static_cast<uint64_t>(ql[2]) << 32) | ql[3];
            w0 = (static_cast<uint64_t>(ql[4]) << 32) | ql[5];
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
    const uint64_t tol = truncated ? 0x3DFULL : 0x3FEULL;
    if ((z_hi & 0x3FFULL) >= tol || (low11 >= tol && low11 <= 0x401ULL)) return false;
    uint64_t mant53 = (z_hi >> 11) + ((z_hi >> 10) & 1ULL);
    if (mant53 >= (uint64_t{1} << 53)) {
        mant53 >>= 1;
        if (++biased_exp >= 2047) return false;
    }
    out = std::bit_cast<double>(
        (neg ? (uint64_t{1} << 63) : 0ULL) |
        (static_cast<uint64_t>(biased_exp) << 52) |
        (mant53 & ((uint64_t{1} << 52) - 1u)));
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
    bool saw_digit = false, truncated = false;
    while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) {
        saw_digit = true;
        const uint8_t d = static_cast<uint8_t>(p[i++] - '0');
        if (mant != 0 || d != 0) {
            if (digits < 19) { mant = mant * 10ULL + d; ++digits; }
            else { ++exp10; if (d != 0) truncated = true; }
        }
    }
    if (i < len && p[i] == '.') {
        const size_t frac_start = ++i;
        while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) {
            const uint8_t d = static_cast<uint8_t>(p[i++] - '0');
            if (mant != 0 || d != 0) {
                if (digits < 19) { mant = mant * 10ULL + d; ++digits; --exp10; }
                else if (d != 0) truncated = true;
            } else --exp10;
        }
        if (!saw_digit && i == frac_start) return false;
        saw_digit = true;
    }
    if (!saw_digit) {
        const size_t sign_off = (p[0] == '-' || p[0] == '+') ? 1u : 0u;
        const std::string_view rem(p + sign_off, len - sign_off);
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
// 4. `ByteSink`, `PtrVisitSet`, `FastKeyDedupTable` & `CoreStagingTree`
// ============================================================================
namespace flexser::detail {

std::string& ByteSink::recycled_buffer() {
    thread_local std::string buffer;
    return buffer;
}

void ByteSink::grow(size_t extra) {
    const size_t used = size();
    const size_t needed = used + extra + kSimdSlack + 64u;
    owned_.resize(std::max(owned_.size() * 2u, needed));
    sync_ptrs(used);
}

void ByteSink::put_backslash_escaped(std::string_view sv) {
    const char* p = sv.data();
    const size_t len = sv.size();
    size_t pos = 0;
    while (pos < len) {
        const size_t rem = len - pos;
        ensure(rem + 8u);
        const size_t hit = simd::copy_escaped_fast(p + pos, rem, cur_);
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

namespace flexser::core {

bool FastKeyDedupTable::insert_long_cold(
    uint32_t scope_id, uint32_t koff, uint32_t klen, bool karena,
    const char* src_base, const StringArena& arena) {
    const std::string_view sv((karena ? arena.base() : src_base) + koff, klen);
    const uint64_t h = GenerationKeyTable::hash_key(scope_id, sv);
    for (uint64_t q = h;; ++q) {
        auto [it, inserted] = long_map_.try_emplace(q, LongSpan{scope_id, koff, klen, karena});
        if (inserted) return true;
        const LongSpan& e = it->second;
        if (e.scope_id == scope_id && e.len == klen &&
            flexser::detail::fast_eq(std::string_view((e.in_arena ? arena.base() : src_base) + e.off, e.len), sv)) {
            return false;
        }
    }
}

bool FastKeyDedupTable::contains_long_cold(
    uint32_t scope_id, uint32_t koff, uint32_t klen, bool karena,
    const char* src_base, const StringArena& arena) const noexcept {
    if (long_map_.empty()) return false;
    const std::string_view sv((karena ? arena.base() : src_base) + koff, klen);
    const uint64_t h = GenerationKeyTable::hash_key(scope_id, sv);
    for (uint64_t q = h;; ++q) {
        auto it = long_map_.find(q);
        if (it == long_map_.end()) return false;
        const LongSpan& e = it->second;
        if (e.scope_id == scope_id && e.len == klen &&
            flexser::detail::fast_eq(std::string_view((e.in_arena ? arena.base() : src_base) + e.off, e.len), sv)) {
            return true;
        }
    }
}

MapReuseScratch& MapReuseScratch::tls() noexcept {
    thread_local MapReuseScratch sc;
    return sc;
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
    StagingNode& p = nodes_[parent_id];
    if (p.small_width == kIndexedWidth) {
        const uint64_t h = (hint_slot != kUnprobed) ? hint_hash : GenerationKeyTable::hash_key(parent_id, key_at(child_id));
        keys_.insert_child(parent_id, child_id, h);
        return;
    }
    if (++p.small_width < kIndexedWidth) return;
    for (uint32_t item = p.first; item != 0u; item = nodes_[item].next) {
        keys_.insert_child(parent_id, item, GenerationKeyTable::hash_key(parent_id, key_at(item)));
    }
}

void CoreStagingTree::emit_tape(TapeBuilder& tape, uint32_t root_id) const {
    TapeNode* out = tape.reserve_raw_batch(nodes_.size() + 2u);
    emit_node_raw(tape, tape.nodes().data(), out, root_id, 0u);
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
                uint32_t ck = cn.key_size, cv = cn.value_size;
                if (ck > TapeNode::kMaxFastKey || cv > TapeNode::kMaxFastVal) [[unlikely]] {
                    if (ck > TapeNode::kMaxFastKey) ck = TapeNode::kKeySentinel;
                    if (cv > TapeNode::kMaxFastVal) cv = TapeNode::kValSentinel;
                    tape.overflows().push_back(OverflowSpan{leaf_idx, cn.key_size, cn.value_size});
                }
                const char b0 = (cn.kind == NodeKind::Bool && cn.value_size > 0u) ? val_at(c)[0] : '\0';
                const bool bval = (b0 == 't' || b0 == 'T' || b0 == '1' || b0 == 'y' || b0 == 'o');
                *out++ = TapeNode::make_fast_leaf(
                    cn.kind, cur_idx, cn.key, ck, cn.value, cv, bval, cn.key_in_arena(), cn.value_in_arena());
            }
        }
        tape_base[cur_idx].val_or_end = static_cast<uint32_t>(out - tape_base);
    } else {
        uint32_t v_pack = n.value_size;
        if (v_pack > TapeNode::kMaxFastVal) [[unlikely]] {
            if (k_pack != TapeNode::kKeySentinel) tape.overflows().push_back(OverflowSpan{cur_idx, n.key_size, n.value_size});
            v_pack = TapeNode::kValSentinel;
        }
        const char b0 = (n.kind == NodeKind::Bool && n.value_size > 0u) ? val_at(id)[0] : '\0';
        *out++ = TapeNode::make_fast_leaf(
            n.kind, parent_tape_idx, n.key, k_pack, n.value, v_pack, (b0 == 't' || b0 == 'T'),
            n.key_in_arena(), n.value_in_arena());
    }
}

} // namespace flexser::core

// ============================================================================
// 5. Unified 64B SIMD + SWAR Quoted-String Scanner & Unescaper (`flexser::dsl`)
// ============================================================================
namespace flexser::dsl::detail {

namespace {
[[nodiscard]] FLEXSER_NOINLINE_COLD size_t find_raw_utf8_err_offset(
    const char* start, const char* quote_end, uint8_t esc_flags, const char* base) noexcept {
    const char* q = start;
    while (q < quote_end) {
        const char* seg = q;
        while (q < quote_end && *q != '\\') ++q;
        if (q > seg) {
            const size_t slen = static_cast<size_t>(q - seg);
            const size_t ok = utf8::valid_up_to(std::string_view(seg, slen));
            if (ok != slen) return static_cast<size_t>((seg + ok) - base);
        }
        if (q < quote_end && *q == '\\') {
            ++q;
            char dummy[4];
            char* dp = dummy;
            (void)escape::decode_backslash_step(q, quote_end, esc_flags, dp);
        }
    }
    return static_cast<size_t>(start - base);
}
} // namespace

HWY_BEFORE_NAMESPACE();

HWY_ATTR ErrorCode scan_or_unescape_quoted_wide(
    const char* start, const char* cur, const char* end,
    char quote_char, uint8_t esc_flags,
    bool validate_utf8, bool prefix_has_hi, bool need_output,
    StringArena* opt_arena, std::string* opt_target_str, uint32_t& out_arena_off,
    const char*& out_data, size_t& out_len, bool& out_escaped,
    const char*& out_after_quote, size_t& out_err_off, const char* base,
    bool prefix_already_in_target) noexcept {
    const char* p = cur;
    bool saw_hi = prefix_has_hi;
    const uint8_t qbyte = static_cast<uint8_t>(quote_char);

    for (;;) {
        if (p < end && *p != '\\' && static_cast<uint8_t>(*p) != qbyte && static_cast<uint8_t>(*p) >= 0x20u) {
#if HWY_TARGET != HWY_SCALAR
            namespace hn = hwy::HWY_NAMESPACE;
            const hn::CappedTag<uint8_t, 16> d16;
            const size_t N16 = hn::Lanes(d16);
            const auto v_q16 = hn::Set(d16, qbyte), v_bs16 = hn::Set(d16, uint8_t('\\'));
            const auto v_20_16 = hn::Set(d16, 0x20u), v_80_16 = hn::Set(d16, 0x80u);
            for (int step16 = 0; step16 < 2 && static_cast<size_t>(end - p) >= N16; ++step16) {
                const auto v = hn::LoadU(d16, reinterpret_cast<const uint8_t*>(p));
                if (!hn::AllTrue(d16, hn::Lt(v, v_80_16))) saw_hi = true;
                const auto m = hn::Or(hn::Or(hn::Eq(v, v_q16), hn::Eq(v, v_bs16)), hn::Lt(v, v_20_16));
                if (!hn::AllFalse(d16, m)) { p += static_cast<size_t>(hn::FindKnownFirstTrue(d16, m)); goto at_stop; }
                p += N16;
            }
            const hn::CappedTag<uint8_t, 64> d64;
            const size_t N64 = hn::Lanes(d64);
            const auto v_q = hn::Set(d64, qbyte), v_bs = hn::Set(d64, uint8_t('\\')), v_20 = hn::Set(d64, 0x20u);
            auto v_any_hi = hn::Zero(d64);
            while (static_cast<size_t>(end - p) >= N64) {
                const auto v = hn::LoadU(d64, reinterpret_cast<const uint8_t*>(p));
                v_any_hi = hn::Or(v_any_hi, v);
                const auto m = hn::Or(hn::Or(hn::Eq(v, v_q), hn::Eq(v, v_bs)), hn::Lt(v, v_20));
                if (!hn::AllFalse(d64, m)) {
                    if (!hn::AllTrue(d64, hn::Lt(v_any_hi, hn::Set(d64, 0x80u)))) saw_hi = true;
                    p += static_cast<size_t>(hn::FindKnownFirstTrue(d64, m));
                    goto at_stop;
                }
                p += N64;
            }
            if (!hn::AllTrue(d64, hn::Lt(v_any_hi, hn::Set(d64, 0x80u)))) saw_hi = true;
#endif
            while (p < end) {
                const uint8_t b = static_cast<uint8_t>(*p);
                if (b == qbyte || b == uint8_t('\\') || b < 0x20u) goto at_stop;
                if (b >= 0x80u) saw_hi = true;
                ++p;
            }
            out_err_off = static_cast<size_t>(end - base);
            return ErrorCode::UnclosedQuote;
        }
    at_stop:
        if (p >= end) [[unlikely]] { out_err_off = static_cast<size_t>(end - base); return ErrorCode::UnclosedQuote; }
        const uint8_t stop_b = static_cast<uint8_t>(*p);
        if (stop_b < 0x20u) [[unlikely]] {
            if (escape::is_allowed_raw_ctrl(stop_b, esc_flags)) { ++p; continue; }
            out_err_off = static_cast<size_t>(p - base);
            return ErrorCode::InvalidSyntax;
        }
        break;
    }

    const char* const vstart = prefix_has_hi ? start : cur;
    if (static_cast<uint8_t>(*p) == qbyte) [[likely]] {
        const size_t slen = static_cast<size_t>(p - start);
        if (validate_utf8 && saw_hi && p > vstart) {
            const size_t vlen = static_cast<size_t>(p - vstart);
            if (!utf8::is_valid_l1_fast(vstart, vlen)) [[unlikely]] {
                out_err_off = static_cast<size_t>((vstart + utf8::valid_up_to(std::string_view(vstart, vlen))) - base);
                return ErrorCode::InvalidUtf8;
            }
        }
        if (need_output && opt_target_str != nullptr) {
            if (!prefix_already_in_target || slen > 64u) opt_target_str->assign(start, slen);
            else if (opt_target_str->size() != slen) opt_target_str->resize(slen);
        }
        out_escaped = false;
        out_data = start;
        out_len = slen;
        out_after_quote = p + 1u;
        return ErrorCode::Ok;
    }

    const size_t prefix_len = static_cast<size_t>(p - start);
    char stack_unesc[4096];
    static thread_local std::string tls_unesc;
    char* buf = nullptr;
    size_t cap = 0, pos = 0;
    const bool using_arena = (need_output && opt_arena != nullptr);
    const bool using_target_str = (need_output && !using_arena && opt_target_str != nullptr);
    bool using_heap_tls = false;

    if (need_output) {
        if (using_arena) {
            const size_t max_rem = static_cast<size_t>(end - start);
            cap = std::min<size_t>(max_rem + 24u, std::max<size_t>(prefix_len + 256u, 256u));
            buf = opt_arena->alloc_raw(cap, out_arena_off);
        } else if (using_target_str) {
            if (opt_target_str->size() < prefix_len + 64u) opt_target_str->resize(prefix_len + 128u);
            buf = opt_target_str->data();
            cap = opt_target_str->size();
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
            if (!(using_target_str && prefix_already_in_target && prefix_len <= 64u)) {
                std::memcpy(buf, start, prefix_len);
            }
            pos = prefix_len;
        }
    } else if (validate_utf8 && saw_hi && p > vstart) {
        const size_t vlen = static_cast<size_t>(p - vstart);
        if (!utf8::is_valid_l1_fast(vstart, vlen)) [[unlikely]] {
            out_err_off = static_cast<size_t>((vstart + utf8::valid_up_to(std::string_view(vstart, vlen))) - base);
            return ErrorCode::InvalidUtf8;
        }
    }

    auto grow_buf = [&](size_t extra) {
        const size_t next = std::max<size_t>(pos + extra + 64u, cap * 2u);
        if (using_arena) {
            uint32_t new_off = 0;
            char* nb = opt_arena->alloc_raw(next, new_off);
            if (pos > 0u) std::memcpy(nb, opt_arena->base() + out_arena_off, pos);
            out_arena_off = new_off;
            buf = nb;
            cap = next;
        } else if (using_target_str) {
            opt_target_str->resize(next);
            buf = opt_target_str->data();
            cap = opt_target_str->size();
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

    const bool strict_dq = (quote_char == '"' && esc_flags == escape::kEscapeStrict);
    const char* const safe16 = (end - start >= 16) ? (end - 16) : start;

    for (;;) {
        if (*p == '\\') {
            const char* const bs_ptr = p++;
            if (need_output && pos + 8u > cap) [[unlikely]] grow_buf(256u);
            char ubuf[4];
            char* up = need_output ? (buf + pos) : ubuf;
            const auto st = escape::decode_backslash_step(p, end, esc_flags, up);
            if (st != escape::EscapeStep::Ok) [[unlikely]] {
                out_err_off = static_cast<size_t>((st == escape::EscapeStep::Unclosed ? end : bs_ptr) - base);
                return st == escape::EscapeStep::Unclosed ? ErrorCode::UnclosedQuote : ErrorCode::InvalidEscape;
            }
            if (need_output) pos = static_cast<size_t>(up - buf);
        }

        const char* const seg_start = p;
        bool seg_hi = false;
        if (strict_dq && need_output) [[likely]] {
            uint64_t hi_words = 0ULL;
            while (p <= safe16 && pos + 16u <= cap) {
                const uint64_t w0 = flexser::detail::load_u64_le(p);
                const uint64_t w1 = flexser::detail::load_u64_le(p + 8u);
                std::memcpy(buf + pos, &w0, 8u);
                std::memcpy(buf + pos + 8u, &w1, 8u);
                const uint64_t m0 = simd::quote_bs_ctrl_mask_u64<'"'>(w0);
                if (m0 != 0ULL) {
                    const size_t hit = static_cast<size_t>(std::countr_zero(m0) >> 3);
                    if (hit > 0u) hi_words |= (w0 << ((8u - hit) * 8u));
                    p += hit; pos += hit;
                    if ((hi_words & 0x8080808080808080ULL) != 0ULL) saw_hi = true;
                    goto seg_stop;
                }
                hi_words |= w0;
                const uint64_t m1 = simd::quote_bs_ctrl_mask_u64<'"'>(w1);
                if (m1 != 0ULL) {
                    const size_t hit = static_cast<size_t>(std::countr_zero(m1) >> 3);
                    if (hit > 0u) hi_words |= (w1 << ((8u - hit) * 8u));
                    p += 8u + hit; pos += 8u + hit;
                    if ((hi_words & 0x8080808080808080ULL) != 0ULL) saw_hi = true;
                    goto seg_stop;
                }
                hi_words |= w1;
                p += 16u; pos += 16u;
            }
            if ((hi_words & 0x8080808080808080ULL) != 0ULL) saw_hi = true;
        }
#if HWY_TARGET != HWY_SCALAR
        {
            namespace hn = hwy::HWY_NAMESPACE;
            const hn::CappedTag<uint8_t, 64> d64;
            const size_t N64 = hn::Lanes(d64);
            const auto v_q = hn::Set(d64, qbyte), v_bs = hn::Set(d64, uint8_t('\\'));
            const auto v_20 = hn::Set(d64, 0x20u), v_80 = hn::Set(d64, 0x80u);
            while (static_cast<size_t>(end - p) >= N64) {
                if (need_output && pos + N64 > cap) [[unlikely]] grow_buf(512u);
                const auto v = hn::LoadU(d64, reinterpret_cast<const uint8_t*>(p));
                if (need_output) hn::StoreU(v, d64, reinterpret_cast<uint8_t*>(buf + pos));
                const auto m = hn::Or(hn::Or(hn::Eq(v, v_q), hn::Eq(v, v_bs)), hn::Lt(v, v_20));
                if (hn::AllFalse(d64, m)) {
                    if (!hn::AllTrue(d64, hn::Lt(v, v_80))) { seg_hi = true; saw_hi = true; }
                    p += N64; pos += N64;
                    continue;
                }
                const size_t hit = static_cast<size_t>(hn::FindKnownFirstTrue(d64, m));
                if (!hn::AllTrue(d64, hn::Lt(v, v_80))) {
                    for (size_t k = 0; k < hit; ++k) {
                        if (static_cast<uint8_t>(p[k]) >= 0x80u) { seg_hi = true; saw_hi = true; break; }
                    }
                }
                p += hit; pos += hit;
                goto seg_stop;
            }
        }
#endif
        while (p < end) {
            const uint8_t b = static_cast<uint8_t>(*p);
            if (b == qbyte || b == uint8_t('\\') || b < 0x20u) goto seg_stop;
            if (b >= 0x80u) { seg_hi = true; saw_hi = true; }
            if (need_output) {
                if (pos == cap) [[unlikely]] grow_buf(128u);
                buf[pos++] = static_cast<char>(b);
            }
            ++p;
        }
        out_err_off = static_cast<size_t>(end - base);
        return ErrorCode::UnclosedQuote;

    seg_stop:
        if (validate_utf8 && seg_hi && (!need_output || esc_flags != escape::kEscapeStrict)) {
            const size_t slen = static_cast<size_t>(p - seg_start);
            if (!utf8::is_valid_l1_fast(seg_start, slen)) [[unlikely]] {
                out_err_off = static_cast<size_t>((seg_start + utf8::valid_up_to(std::string_view(seg_start, slen))) - base);
                return ErrorCode::InvalidUtf8;
            }
        }
        const uint8_t sb = static_cast<uint8_t>(*p);
        if (sb < 0x20u) [[unlikely]] {
            if (escape::is_allowed_raw_ctrl(sb, esc_flags)) {
                if (need_output) {
                    if (pos == cap) [[unlikely]] grow_buf(128u);
                    buf[pos++] = static_cast<char>(sb);
                }
                ++p;
                continue;
            }
            out_err_off = static_cast<size_t>(p - base);
            return ErrorCode::InvalidSyntax;
        }
        if (sb == uint8_t('\\')) continue;

        if (validate_utf8 && need_output && saw_hi && esc_flags == escape::kEscapeStrict) {
            if (!utf8::is_valid_l1_fast(buf, pos)) [[unlikely]] {
                out_err_off = find_raw_utf8_err_offset(start, p, esc_flags, base);
                return ErrorCode::InvalidUtf8;
            }
        }
        out_escaped = true;
        out_after_quote = p + 1u;
        if (need_output) {
            if (using_arena) {
                opt_arena->commit_used(out_arena_off, pos);
                out_data = buf;
            } else if (using_target_str) {
                if (opt_target_str->size() != pos) [[unlikely]] opt_target_str->resize(pos);
                out_data = opt_target_str->data();
            } else if (!using_heap_tls) {
                tls_unesc.assign(buf, pos);
                out_data = tls_unesc.data();
            } else {
                out_data = buf;
            }
            out_len = pos;
        } else {
            out_data = start;
            out_len = 0u;
        }
        return ErrorCode::Ok;
    }
}

HWY_AFTER_NAMESPACE();

} // namespace flexser::dsl::detail
