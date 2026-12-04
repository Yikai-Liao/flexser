// Copyright (c) 2026 Velori Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/numbers.hpp — Format-Agnostic SWAR & Zero-`fdiv` Eisel-Lemire Numerics
// ----------------------------------------------------------------------------
// Hides IEEE-754 binary64/binary32 rounding, 128-bit power-of-5 tables, 8-digit
// SWAR integer folding, and Radix-100 formatting behind structural policies:
//   - Zero format-specific names (`FloatStyle`, `NonFiniteStyle`).
//   - Zero `fdiv` on negative decimal exponents in `eisel_lemire_convert`
//     (uses 4-cycle integer `umulh` directly instead of 14-cycle FP division).
//   - Zero `fdiv` in `format_f64_into`'s `[1e-3, 1e8)` 0-ULP fast path (verifies
//     exact roundtrip via compile-time `kPow5Table[-4]` integer multiplication).
// ============================================================================

#include "macros.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

namespace velori::num {

[[nodiscard]] constexpr std::string_view trim_ascii(std::string_view s) noexcept {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && static_cast<uint8_t>(s[b]) <= 0x20u) ++b;
    while (e > b && static_cast<uint8_t>(s[e - 1]) <= 0x20u) --e;
    return s.substr(b, e - b);
}

enum class NumLexKind : uint8_t { Invalid = 0, Int = 1, Float = 2 };
enum class FloatStyle : uint8_t { Shortest = 0, ForceDecimal = 1 };
enum class NonFiniteStyle : uint8_t { NullWord = 0, LowerInfNan = 1 };

namespace detail {

// Strict no-leading-zero, no-leading-plus decimal grammar (`-?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?`).
[[nodiscard]] VELORI_AINLINE NumLexKind scan_strict_decimal(const char* p, size_t len) noexcept {
    if (len == 0) return NumLexKind::Invalid;
    size_t i = 0;
    if (p[0] == '-') {
        if (len == 1) return NumLexKind::Invalid;
        i = 1;
    }
    if (p[i] == '0') {
        ++i;
        if (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) return NumLexKind::Invalid;
    } else if (static_cast<uint8_t>(p[i] - '1') <= 8u) {
        do { ++i; } while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u);
    } else {
        return NumLexKind::Invalid;
    }
    if (i == len) return NumLexKind::Int;

    bool is_flt = false;
    if (p[i] == '.') {
        is_flt = true;
        ++i;
        if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) return NumLexKind::Invalid;
        do { ++i; } while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u);
    }
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        is_flt = true;
        ++i;
        if (i < len && (p[i] == '+' || p[i] == '-')) ++i;
        if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) return NumLexKind::Invalid;
        while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) ++i;
    }
    return (i == len) ? (is_flt ? NumLexKind::Float : NumLexKind::Int) : NumLexKind::Invalid;
}

[[nodiscard]] constexpr bool consume_digits_with_underscores(
    const char* p, size_t len, size_t& pos) noexcept {
    if (pos >= len || static_cast<uint8_t>(p[pos] - '0') > 9u) return false;
    ++pos;
    while (pos < len) {
        const char c = p[pos];
        if (static_cast<uint8_t>(c - '0') <= 9u) {
            ++pos;
        } else if (c == '_') {
            if (pos + 1u >= len || static_cast<uint8_t>(p[pos + 1u] - '0') > 9u) return false;
            pos += 2u;
        } else {
            break;
        }
    }
    return true;
}

[[nodiscard]] VELORI_AINLINE uint64_t fold_8_digits_le(uint64_t w) noexcept {
    uint64_t v = w - 0x3030303030303030ULL;
    v = ((v * 2561ULL) >> 8) & 0x00FF00FF00FF00FFULL;
    v = ((v * 6553601ULL) >> 16) & 0x0000FFFF0000FFFFULL;
    return (v * 42949672960001ULL) >> 32;
}

[[nodiscard]] VELORI_AINLINE bool all_8_ascii_digits(uint64_t w) noexcept {
    const uint64_t sub = w - 0x3030303030303030ULL;
    const uint64_t add = w + 0x4646464646464646ULL;
    return ((sub | add) & 0x8080808080808080ULL) == 0;
}

struct U128 { uint64_t hi; uint64_t lo; };

[[nodiscard]] constexpr U128 mul_u64_u64(uint64_t a, uint64_t b) noexcept {
#if defined(__SIZEOF_INT128__)
    const unsigned __int128 p = static_cast<unsigned __int128>(a) * static_cast<unsigned __int128>(b);
    return U128{static_cast<uint64_t>(p >> 64), static_cast<uint64_t>(p)};
#else
    const uint64_t a_lo = static_cast<uint32_t>(a), a_hi = a >> 32;
    const uint64_t b_lo = static_cast<uint32_t>(b), b_hi = b >> 32;
    const uint64_t p0 = a_lo * b_lo, p1 = a_lo * b_hi, p2 = a_hi * b_lo, p3 = a_hi * b_hi;
    const uint64_t mid = (p0 >> 32) + static_cast<uint32_t>(p1) + static_cast<uint32_t>(p2);
    return U128{p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32), (mid << 32) | static_cast<uint32_t>(p0)};
#endif
}

struct Pow5Entry {
    uint64_t hi;
    int32_t exp2;
};

inline constexpr int kMinDecExp = -342;
inline constexpr int kMaxDecExp = 308;
inline constexpr size_t kPow5Count = static_cast<size_t>(kMaxDecExp - kMinDecExp + 1);

inline constexpr std::array<Pow5Entry, kPow5Count> kPow5Table = []() consteval {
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

template <typename T>
[[nodiscard]] VELORI_NOINLINE_COLD inline bool fallback_parse_strict_int(const char* p, size_t len, T& out) noexcept {
    T parsed{};
    if (scan_strict_decimal(p, len) != NumLexKind::Int) return false;
    auto [last, ec] = std::from_chars(p, p + len, parsed, 10);
    if (ec != std::errc{} || last != p + len) return false;
    out = parsed;
    return true;
}

template <typename T>
[[nodiscard]] VELORI_NOINLINE_COLD inline bool fallback_parse_float(const char* p, size_t len, T& out) noexcept {
    auto [ptr, ec] = std::from_chars(p, p + len, out);
    return ec == std::errc{} && ptr == p + len;
}

[[nodiscard]] inline bool parse_special_float(std::string_view rem, bool neg, double& out) noexcept {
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

// Zero-`fdiv` Eisel-Lemire 128-bit converter (`mant != 0`, `1 <= digits <= 19`).
[[nodiscard]] VELORI_AINLINE bool eisel_lemire_convert(
    uint64_t mant, int digits, int32_t exp10, bool neg, double& out, bool truncated = false) noexcept {
    static constexpr double kExactPow10[23] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
        1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
    };
    // Only non-negative powers use `fmul` (3 cycles); negative powers skip 14-cycle `fdiv`
    // and execute the 4-cycle integer `umulh` right below!
    (void)digits;
    if (!truncated && (mant >> 53) == 0) {
        if (exp10 >= 0 && exp10 <= 22) {
            const double dval = static_cast<double>(mant) * kExactPow10[exp10];
            out = neg ? -dval : dval;
            return true;
        }
        if (exp10 < 0 && exp10 >= -22) {
            const double dval = static_cast<double>(mant) / kExactPow10[-exp10];
            out = neg ? -dval : dval;
            return true;
        }
    }
    if (exp10 < kMinDecExp || exp10 > kMaxDecExp) [[unlikely]] return false;

    const int lz = std::countl_zero(mant);
    const auto& p5 = kPow5Table[static_cast<size_t>(exp10 - kMinDecExp)];
    const U128 prod = mul_u64_u64(mant << lz, p5.hi);

    const uint32_t top_bit = static_cast<uint32_t>(prod.hi >> 63);
    const uint64_t z_hi = (top_bit == 0u) ? ((prod.hi << 1) | (prod.lo >> 63)) : prod.hi;
    int32_t biased_exp = (exp10 + p5.exp2 - lz + 63 + static_cast<int32_t>(top_bit)) + 1023;

    if (biased_exp <= 0 || biased_exp >= 2046) [[unlikely]] return false;
    const uint64_t low11 = z_hi & 0x7FFULL;
    if (!truncated) {
        if ((z_hi & 0x3FFULL) >= 0x3FEULL || (low11 >= 0x3FFULL && low11 <= 0x401ULL)) [[unlikely]] {
            return false;
        }
    } else {
        if ((z_hi & 0x3FFULL) >= 0x3DFULL || (low11 >= 0x3DFULL && low11 <= 0x401ULL)) [[unlikely]] {
            return false;
        }
    }

    uint64_t mant53 = (z_hi >> 11) + ((z_hi >> 10) & 1ULL);
    if (mant53 >= (uint64_t{1} << 53)) {
        mant53 >>= 1;
        if (++biased_exp >= 2047) [[unlikely]] return false;
    }
    const uint64_t ieee_bits =
        (neg ? (uint64_t{1} << 63) : 0ULL) |
        (static_cast<uint64_t>(biased_exp) << 52) |
        (mant53 & ((uint64_t{1} << 52) - 1u));
    out = std::bit_cast<double>(ieee_bits);
    return true;
}

// Fast zero-`fdiv` exact check whether `RN(scaled * 10^-4) == abs_v` (`scaled > 0`).
[[nodiscard]] VELORI_AINLINE bool matches_scaled_e_minus4(uint64_t scaled, double abs_v) noexcept {
    constexpr auto kP5 = kPow5Table[static_cast<size_t>(-4 - kMinDecExp)];
    const int lz = std::countl_zero(scaled);
    const U128 prod = mul_u64_u64(scaled << lz, kP5.hi);
    const uint32_t top_bit = static_cast<uint32_t>(prod.hi >> 63);
    const uint64_t z_hi = (top_bit == 0u) ? ((prod.hi << 1) | (prod.lo >> 63)) : prod.hi;
    const uint64_t low11 = z_hi & 0x7FFULL;
    if ((z_hi & 0x3FFULL) >= 0x3FEULL || (low11 >= 0x3FFULL && low11 <= 0x401ULL)) [[unlikely]] {
        return static_cast<double>(scaled) / 10000.0 == abs_v;
    }
    int32_t biased_exp = (-4 + kP5.exp2 - lz + 63 + static_cast<int32_t>(top_bit)) + 1023;
    uint64_t mant53 = (z_hi >> 11) + ((z_hi >> 10) & 1ULL);
    if (mant53 >= (uint64_t{1} << 53)) {
        mant53 >>= 1;
        ++biased_exp;
    }
    const uint64_t bits = (static_cast<uint64_t>(biased_exp) << 52) | (mant53 & ((uint64_t{1} << 52) - 1u));
    return bits == std::bit_cast<uint64_t>(abs_v);
}

// Strict single-pass decimal number reader (no leading `+`, no leading `00`, no underscores).
template <typename T>
[[nodiscard]] VELORI_AINLINE bool read_strict_number(std::string_view token, T& out) noexcept {
    const char* const p = token.data();
    const size_t len = token.size();
    if (len == 0) [[unlikely]] return false;

    if constexpr (std::is_integral_v<T>) {
        size_t i = 0;
        bool neg = false;
        if (p[0] == '-') {
            if constexpr (std::is_unsigned_v<T>) return false;
            if (len == 1) return false;
            neg = true;
            i = 1;
        }
        uint64_t acc = 0;
        if (p[i] == '0') {
            if (i + 1u != len) return false;
        } else if (static_cast<uint8_t>(p[i] - '1') <= 8u) {
            const size_t d_len = len - i;
            if (d_len <= 19u) [[likely]] {
                do {
                    const uint8_t d = static_cast<uint8_t>(p[i] - '0');
                    if (d > 9u) return false;
                    acc = acc * 10ULL + d;
                    ++i;
                } while (i < len);
            } else {
                return fallback_parse_strict_int<T>(p, len, out);
            }
        } else {
            return false;
        }
        if constexpr (std::is_signed_v<T>) {
            constexpr uint64_t kMaxPos = static_cast<uint64_t>(std::numeric_limits<T>::max());
            constexpr uint64_t kMaxNeg = static_cast<uint64_t>(-(static_cast<int64_t>(std::numeric_limits<T>::min() + 1))) + 1ULL;
            if (neg) {
                if (acc > kMaxNeg) return false;
                out = (acc == kMaxNeg) ? std::numeric_limits<T>::min() : static_cast<T>(-static_cast<int64_t>(acc));
            } else {
                if (acc > kMaxPos) return false;
                out = static_cast<T>(acc);
            }
        } else {
            if (acc > static_cast<uint64_t>(std::numeric_limits<T>::max())) return false;
            out = static_cast<T>(acc);
        }
        return true;
    } else if constexpr ((std::same_as<T, double> || std::same_as<T, float>) &&
                         std::numeric_limits<T>::is_iec559 && FLT_EVAL_METHOD == 0) {
        size_t i = 0;
        const bool neg = (p[0] == '-');
        if (neg) {
            if (len == 1) return false;
            i = 1;
        }
        uint64_t mant = 0;
        int digits = 0;
        int32_t exp10 = 0;
        bool truncated = false;

        if (len - i <= 18u) [[likely]] {
            if (p[i] == '0') {
                ++i;
                if (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) return false;
            } else if (static_cast<uint8_t>(p[i] - '1') <= 8u) {
                do {
                    mant = mant * 10ULL + static_cast<uint8_t>(p[i] - '0');
                    ++i;
                } while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u);
            } else {
                return false;
            }
            if (i < len && p[i] == '.') {
                const size_t frac_start = ++i;
                if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) return false;
                do {
                    mant = mant * 10ULL + static_cast<uint8_t>(p[i] - '0');
                    ++i;
                } while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u);
                exp10 = -static_cast<int32_t>(i - frac_start);
            }
        } else {
            if (p[i] == '0') {
                ++i;
                if (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) return false;
            } else if (static_cast<uint8_t>(p[i] - '1') <= 8u) {
                do {
                    const uint8_t d = static_cast<uint8_t>(p[i] - '0');
                    if (digits < 19) { mant = mant * 10ULL + d; ++digits; }
                    else { ++exp10; if (d != 0) truncated = true; }
                    ++i;
                } while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u);
            } else {
                return false;
            }
            if (i < len && p[i] == '.') {
                ++i;
                if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) return false;
                do {
                    const uint8_t d = static_cast<uint8_t>(p[i] - '0');
                    if (mant != 0 || d != 0) {
                        if (digits < 19) { mant = mant * 10ULL + d; ++digits; --exp10; }
                        else if (d != 0) { truncated = true; }
                    } else {
                        --exp10;
                    }
                    ++i;
                } while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u);
            }
        }

        if (i < len && (p[i] == 'e' || p[i] == 'E')) {
            ++i;
            bool exp_neg = false;
            if (i < len && (p[i] == '+' || p[i] == '-')) { exp_neg = (p[i] == '-'); ++i; }
            if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) return false;
            int32_t e_acc = 0;
            do {
                if (e_acc < 100000) e_acc = e_acc * 10 + (p[i] - '0');
                ++i;
            } while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u);
            exp10 += exp_neg ? -e_acc : e_acc;
        }

        if (i != len) [[unlikely]] return false;
        if (mant == 0) {
            out = neg ? static_cast<T>(-0.0) : static_cast<T>(0.0);
            return true;
        }

        if constexpr (std::same_as<T, double>) {
            return eisel_lemire_convert(mant, digits, exp10, neg, out, truncated) ||
                   fallback_parse_float<double>(p, len, out);
        } else {
            double d_val = 0.0;
            if (eisel_lemire_convert(mant, digits, exp10, neg, d_val, truncated)) [[likely]] {
                const uint64_t dbits = std::bit_cast<uint64_t>(d_val);
                const int32_t dexp = static_cast<int32_t>((dbits >> 52) & 0x7FFu) - 1023;
                const uint64_t rem29 = dbits & 0x1FFFFFFFULL;
                if (dexp >= -125 && dexp <= 127 &&
                    (!truncated ? (rem29 != 0x10000000ULL)
                                : (rem29 < 0x0FFFFFFEULL || rem29 > 0x10000002ULL))) [[likely]] {
                    out = static_cast<float>(d_val);
                    return true;
                }
            }
            return fallback_parse_float<float>(p, len, out);
        }
    } else {
        if (scan_strict_decimal(p, len) == NumLexKind::Invalid) return false;
        T parsed{};
        auto [last, ec] = std::from_chars(p, p + len, parsed);
        if (ec != std::errc{} || last != p + len) return false;
        out = parsed;
        return true;
    }
}

[[nodiscard]] inline std::optional<uint64_t> parse_u64_long_or_prefixed(std::string_view sv) noexcept {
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

[[nodiscard]] VELORI_AINLINE NumLexKind classify_strict_decimal(const char* p, size_t len) noexcept {
    return detail::scan_strict_decimal(p, len);
}

[[nodiscard]] VELORI_AINLINE NumLexKind classify_relaxed_number(std::string_view sv) noexcept {
    if (sv.empty()) return NumLexKind::Invalid;
    const char* p = sv.data();
    const size_t len = sv.size();
    size_t i = (p[0] == '-' || p[0] == '+') ? 1u : 0u;
    if (i == len || !detail::consume_digits_with_underscores(p, len, i)) return NumLexKind::Invalid;
    if (i == len) return NumLexKind::Int;
    bool is_flt = false;
    if (p[i] == '.') {
        is_flt = true;
        if (!detail::consume_digits_with_underscores(p, len, ++i)) return NumLexKind::Invalid;
    }
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        is_flt = true;
        ++i;
        if (i < len && (p[i] == '+' || p[i] == '-')) ++i;
        if (!detail::consume_digits_with_underscores(p, len, i)) return NumLexKind::Invalid;
    }
    return (i == len) ? (is_flt ? NumLexKind::Float : NumLexKind::Int) : NumLexKind::Invalid;
}

[[nodiscard]] inline std::optional<uint64_t> parse_u64(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (!sv.empty() && sv.front() == '+') sv.remove_prefix(1);
    if (sv.empty()) return std::nullopt;
    const char* p = sv.data();
    const size_t len = sv.size();

    if constexpr (std::endian::native == std::endian::little) {
        if (len == 8u) {
            uint64_t w = 0;
            std::memcpy(&w, p, 8);
            if (detail::all_8_ascii_digits(w)) return detail::fold_8_digits_le(w);
        }
    }
    if (len < 20u && !(len > 2u && p[0] == '0' && (p[1] | 0x20) >= 'b')) [[likely]] {
        uint64_t acc = 0;
        bool has_digit = false;
        for (size_t i = 0; i < len; ++i) {
            const uint8_t d = static_cast<uint8_t>(p[i] - '0');
            if (d <= 9u) {
                acc = acc * 10ULL + d;
                has_digit = true;
            } else if (p[i] == '_' && i > 0 && i + 1u < len &&
                       static_cast<uint8_t>(p[i - 1u] - '0') <= 9u &&
                       static_cast<uint8_t>(p[i + 1u] - '0') <= 9u) {
                continue;
            } else {
                return std::nullopt;
            }
        }
        return has_digit ? std::optional<uint64_t>(acc) : std::nullopt;
    }
    return detail::parse_u64_long_or_prefixed(sv);
}

[[nodiscard]] inline std::optional<int64_t> parse_i64(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (sv.empty()) return std::nullopt;
    bool neg = false;
    if (sv.front() == '-' || sv.front() == '+') {
        neg = (sv.front() == '-');
        sv.remove_prefix(1);
        if (sv.empty() || sv.front() == '+' || sv.front() == '-') return std::nullopt;
    }
    const auto mag = parse_u64(sv);
    if (!mag) return std::nullopt;
    if (neg) {
        constexpr uint64_t kMaxNeg = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
        if (*mag > kMaxNeg) return std::nullopt;
        return (*mag == kMaxNeg) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(*mag);
    }
    if (*mag > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return std::nullopt;
    return static_cast<int64_t>(*mag);
}

[[nodiscard]] inline bool parse_f64_raw(const char* p, size_t len, double& out) noexcept {
    if (len == 0) [[unlikely]] return false;
    const bool neg = (p[0] == '-');
    size_t i = (p[0] == '-' || p[0] == '+') ? 1u : 0u;
    if (i == len) [[unlikely]] return false;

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
        if (!saw_digit && i == frac_start) [[unlikely]] return false;
        saw_digit = true;
    }
    if (!saw_digit) [[unlikely]] {
        const size_t sign_off = (p[0] == '-' || p[0] == '+') ? 1u : 0u;
        return detail::parse_special_float(std::string_view(p + sign_off, len - sign_off), neg, out);
    }
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        ++i;
        const bool exp_neg = (i < len && p[i] == '-');
        if (i < len && (p[i] == '+' || p[i] == '-')) ++i;
        if (i >= len || static_cast<uint8_t>(p[i] - '0') > 9u) [[unlikely]] return false;
        int32_t e_acc = 0;
        while (i < len && static_cast<uint8_t>(p[i] - '0') <= 9u) {
            if (e_acc < 100000) e_acc = e_acc * 10 + (p[i] - '0');
            ++i;
        }
        exp10 += exp_neg ? -e_acc : e_acc;
    }
    if (i != len) [[unlikely]] return false;
    if (mant == 0) { out = neg ? -0.0 : 0.0; return true; }
    return detail::eisel_lemire_convert(mant, digits, exp10, neg, out, truncated) ||
           detail::fallback_parse_float<double>(p, len, out);
}

[[nodiscard]] inline std::optional<double> parse_f64(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (sv.empty()) return std::nullopt;
    if (sv.find('_') != std::string_view::npos) [[unlikely]] {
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

[[nodiscard]] inline std::optional<bool> parse_bool(std::string_view sv) noexcept {
    sv = trim_ascii(sv);
    if (sv == "true" || sv == "True" || sv == "TRUE" || sv == "1" || sv == "yes" || sv == "on") return true;
    if (sv == "false" || sv == "False" || sv == "FALSE" || sv == "0" || sv == "no" || sv == "off") return false;
    return std::nullopt;
}

template <typename T>
[[nodiscard]] inline std::optional<T> parse_scalar(std::string_view sv) noexcept {
    if constexpr (std::is_same_v<T, bool>) {
        return parse_bool(sv);
    } else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) {
        const auto v = parse_i64(sv);
        return (v && std::in_range<T>(*v)) ? std::optional<T>(static_cast<T>(*v)) : std::nullopt;
    } else if constexpr (std::is_integral_v<T> && std::is_unsigned_v<T>) {
        const auto v = parse_u64(sv);
        return (v && std::in_range<T>(*v)) ? std::optional<T>(static_cast<T>(*v)) : std::nullopt;
    } else if constexpr (std::is_floating_point_v<T>) {
        if constexpr (std::same_as<T, float>) {
            sv = trim_ascii(sv);
            if (sv.empty()) return std::nullopt;
            if (sv.find('_') == std::string_view::npos) {
                float fv = 0.0f;
                if (detail::read_strict_number<float>(sv, fv)) return fv;
            }
            const auto dv = parse_f64(sv);
            return dv ? std::optional<float>(static_cast<float>(*dv)) : std::nullopt;
        } else {
            const auto v = parse_f64(sv);
            return v ? std::optional<T>(static_cast<T>(*v)) : std::nullopt;
        }
    } else if constexpr (std::is_same_v<T, std::string_view>) {
        return sv;
    } else if constexpr (std::is_same_v<T, std::string>) {
        return std::string(sv);
    } else {
        return std::nullopt;
    }
}

inline constexpr std::array<char, 200> kDigitPairs = []() consteval {
    std::array<char, 200> t{};
    for (int i = 0; i < 100; ++i) {
        t[static_cast<size_t>(i * 2)]     = static_cast<char>('0' + (i / 10));
        t[static_cast<size_t>(i * 2 + 1)] = static_cast<char>('0' + (i % 10));
    }
    return t;
}();

VELORI_AINLINE char* write_u64_radix100(char* out, uint64_t v) noexcept {
    if (v < 100ULL) {
        if (v < 10ULL) { *out++ = static_cast<char>('0' + v); return out; }
        std::memcpy(out, &kDigitPairs[static_cast<size_t>(v * 2)], 2);
        return out + 2;
    }
    if (v < 10000ULL) {
        const uint32_t hi = static_cast<uint32_t>(v / 100ULL);
        const uint32_t lo = static_cast<uint32_t>(v % 100ULL);
        if (hi < 10u) { *out++ = static_cast<char>('0' + hi); }
        else { std::memcpy(out, &kDigitPairs[static_cast<size_t>(hi * 2)], 2); out += 2; }
        std::memcpy(out, &kDigitPairs[static_cast<size_t>(lo * 2)], 2);
        return out + 2;
    }
    char tmp[24];
    char* p = tmp + 24;
    while (v >= 100ULL) {
        const uint64_t q = v / 100ULL;
        const uint32_t r = static_cast<uint32_t>(v - q * 100ULL);
        v = q;
        p -= 2;
        std::memcpy(p, &kDigitPairs[static_cast<size_t>(r * 2)], 2);
    }
    if (v < 10ULL) *--p = static_cast<char>('0' + v);
    else { p -= 2; std::memcpy(p, &kDigitPairs[static_cast<size_t>(v * 2)], 2); }
    const size_t n = static_cast<size_t>((tmp + 24) - p);
    std::memcpy(out, p, n);
    return out + n;
}

VELORI_AINLINE char* write_i64_radix100(char* out, int64_t v) noexcept {
    uint64_t uv = static_cast<uint64_t>(v);
    if (v < 0) { *out++ = '-'; uv = uint64_t{0} - uv; }
    return write_u64_radix100(out, uv);
}

template <FloatStyle Style = FloatStyle::ForceDecimal,
          NonFiniteStyle NfStyle = NonFiniteStyle::NullWord,
          typename T>
VELORI_AINLINE char* format_f64_into(char* first, char* last, T v) noexcept {
    constexpr bool kForceDec = (Style == FloatStyle::ForceDecimal);
    if (!std::isfinite(v)) [[unlikely]] {
        if constexpr (NfStyle == NonFiniteStyle::LowerInfNan) {
            if (std::isnan(v)) { std::memcpy(first, "nan", 3); return first + 3; }
            if (v < 0) { std::memcpy(first, "-inf", 4); return first + 4; }
            std::memcpy(first, "inf", 3);
            return first + 3;
        } else {
            std::memcpy(first, "null", 4);
            return first + 4;
        }
    }

    if (v == static_cast<T>(0)) {
        char* out = first;
        if (std::signbit(v)) *out++ = '-';
        *out++ = '0';
        if constexpr (kForceDec) { out[0] = '.'; out[1] = '0'; out += 2; }
        return out;
    }

    if constexpr (std::same_as<T, double>) {
        const bool neg = std::signbit(v);
        const double abs_v = neg ? -v : v;
        if (abs_v >= 1e-3 && abs_v < 1e8) [[likely]] {
            const uint64_t scaled = static_cast<uint64_t>(abs_v * 10000.0 + 0.5);
            if (scaled != 0 && detail::matches_scaled_e_minus4(scaled, abs_v)) [[likely]] {
                char* out = first;
                if (neg) *out++ = '-';
                const uint64_t int_part = scaled / 10000ULL;
                const uint32_t frac = static_cast<uint32_t>(scaled - int_part * 10000ULL);
                out = write_u64_radix100(out, int_part);
                if (frac != 0u) {
                    *out++ = '.';
                    const uint32_t hi2 = frac / 100u;
                    const uint32_t lo2 = frac - hi2 * 100u;
                    if (lo2 == 0u) {
                        if ((hi2 % 10u) == 0u) *out++ = static_cast<char>('0' + (hi2 / 10u));
                        else { std::memcpy(out, &kDigitPairs[static_cast<size_t>(hi2 * 2u)], 2u); out += 2; }
                    } else {
                        std::memcpy(out, &kDigitPairs[static_cast<size_t>(hi2 * 2u)], 2u);
                        out += 2;
                        if ((lo2 % 10u) == 0u) *out++ = static_cast<char>('0' + (lo2 / 10u));
                        else { std::memcpy(out, &kDigitPairs[static_cast<size_t>(lo2 * 2u)], 2u); out += 2; }
                    }
                } else if constexpr (kForceDec) {
                    out[0] = '.'; out[1] = '0'; out += 2;
                }
                return out;
            }
        }
    }

    auto [endp, ec] = std::to_chars(first, last - 2, v);
    if (ec != std::errc{}) return first;
    if constexpr (!kForceDec) return endp;
    for (char* q = first; q < endp; ++q) {
        if (*q == '.' || *q == 'e' || *q == 'E') return endp;
    }
    if (endp + 2 <= last) { endp[0] = '.'; endp[1] = '0'; endp += 2; }
    return endp;
}

} // namespace velori::num
