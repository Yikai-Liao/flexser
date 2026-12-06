// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/numbers.hpp — Fast Inline SWAR/Radix-100 + Out-of-Line Pow5 Table
// ----------------------------------------------------------------------------
// Moves the 651-entry 192-bit `kPow5Table` out of headers into `libflexser` so
// user `.cpp` files skip 651 constexpr multi-precision divisions on every TU
// while keeping the `exp10 in [-22, 22]` `(mant >> 53) == 0` fast path 100% inline!
// ============================================================================

#include "macros.hpp"

#include <array>
#include <bit>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace flexser::num {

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

[[nodiscard]] FLEXSER_AINLINE NumLexKind scan_strict_decimal(const char* p, size_t len) noexcept {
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

[[nodiscard]] FLEXSER_AINLINE uint64_t fold_8_digits_le(uint64_t w) noexcept {
    uint64_t v = w - 0x3030303030303030ULL;
    v = ((v * 2561ULL) >> 8) & 0x00FF00FF00FF00FFULL;
    v = ((v * 6553601ULL) >> 16) & 0x0000FFFF0000FFFFULL;
    return (v * 42949672960001ULL) >> 32;
}

[[nodiscard]] FLEXSER_AINLINE bool all_8_ascii_digits(uint64_t w) noexcept {
    const uint64_t sub = w - 0x3030303030303030ULL;
    const uint64_t add = w + 0x4646464646464646ULL;
    return ((sub | add) & 0x8080808080808080ULL) == 0;
}

[[nodiscard]] FLEXSER_AINLINE size_t swar_digit_run8(const char* p) noexcept {
    uint64_t w = 0;
    std::memcpy(&w, p, 8u);
    constexpr uint64_t kZero = 0x3030303030303030ULL;
    constexpr uint64_t kNine = 0x3939393939393939ULL;
    const uint64_t non = (w | (w - kZero) | (kNine - w)) & 0x8080808080808080ULL;
    return non == 0ULL ? 8u : static_cast<size_t>(std::countr_zero(non) >> 3);
}

// Branchless SWAR conversion of `1 <= r <= 8` leading ASCII digits in `raw_le` (little-endian).
[[nodiscard]] FLEXSER_AINLINE uint64_t swar_parse_1_to_8_digits_le(uint64_t raw_le, size_t r) noexcept {
    uint64_t v = (raw_le & 0x0F0F0F0F0F0F0F0FULL) << ((8u - r) * 8u);
    v = ((v & 0x00FF00FF00FF00FFULL) * 10ULL) + ((v >> 8) & 0x00FF00FF00FF00FFULL);
    v = ((v & 0x0000FFFF0000FFFFULL) * 100ULL) + ((v >> 16) & 0x0000FFFF0000FFFFULL);
    return ((v & 0x00000000FFFFFFFFULL) * 10000ULL) + (v >> 32);
}

inline constexpr std::array<uint64_t, 9> kPow10U64_8 = {
    1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL, 100000000ULL
};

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

// Compiled out-of-line in `src/core/core_runtime.cpp`
[[nodiscard]] bool eisel_lemire_table_convert(
    uint64_t mant, int32_t exp10, bool neg, double& out, bool truncated) noexcept;
[[nodiscard]] std::optional<uint64_t> parse_u64_long_or_prefixed(std::string_view sv) noexcept;
[[nodiscard]] bool fallback_parse_f64(const char* p, size_t len, double& out) noexcept;
[[nodiscard]] bool fallback_parse_f32(const char* p, size_t len, float& out) noexcept;

template <typename T>
[[nodiscard]] FLEXSER_NOINLINE_COLD inline bool fallback_parse_strict_int(const char* p, size_t len, T& out) noexcept {
    T parsed{};
    if (scan_strict_decimal(p, len) != NumLexKind::Int) return false;
    auto [last, ec] = std::from_chars(p, p + len, parsed, 10);
    if (ec != std::errc{} || last != p + len) return false;
    out = parsed;
    return true;
}

struct SmallPow5Entry {
    uint64_t hi;
    int32_t exp2;
};

inline constexpr std::array<SmallPow5Entry, 22> kNegPow5_1_to_22 = []() consteval {
    std::array<SmallPow5Entry, 22> tbl{};
    uint64_t w2 = uint64_t{1} << 63, w1 = 0, w0 = 0;
    int32_t e2 = 0;
    for (int q = -1; q >= -22; --q) {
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
        tbl[static_cast<size_t>(-1 - q)] =
            (rounded == 0) ? SmallPow5Entry{uint64_t{1} << 63, e2 + 1} : SmallPow5Entry{rounded, e2};
    }
    return tbl;
}();

static_assert(kNegPow5_1_to_22[3].hi == 0xd1b71758e219652cULL);
static_assert(kNegPow5_1_to_22[7].hi == 0xabcc77118461cefdULL);

[[nodiscard]] FLEXSER_AINLINE bool eisel_lemire_convert(
    uint64_t mant, int /*digits*/, int32_t exp10, bool neg, double& out, bool truncated = false) noexcept {
    static constexpr double kExactPow10[23] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
        1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
    };
    if (!truncated) [[likely]] {
        if (exp10 < 0 && exp10 >= -22) [[likely]] {
            const int lz = std::countl_zero(mant);
            const auto& p5 = kNegPow5_1_to_22[static_cast<size_t>(-1 - exp10)];
            const U128 prod = mul_u64_u64(mant << lz, p5.hi);
            const uint32_t top_bit = static_cast<uint32_t>(prod.hi >> 63);
            const uint64_t z_hi = (top_bit == 0u) ? ((prod.hi << 1) | (prod.lo >> 63)) : prod.hi;
            const uint64_t low11 = z_hi & 0x7FFULL;
            if ((z_hi & 0x3FFULL) < 0x3FEULL && (low11 < 0x3FFULL || low11 > 0x401ULL)) [[likely]] {
                int32_t biased_exp = (exp10 + p5.exp2 - lz + 63 + static_cast<int32_t>(top_bit)) + 1023;
                uint64_t mant53 = (z_hi >> 11) + ((z_hi >> 10) & 1ULL);
                if (mant53 >= (uint64_t{1} << 53)) { mant53 >>= 1; ++biased_exp; }
                const uint64_t ieee_bits =
                    (neg ? (uint64_t{1} << 63) : 0ULL) |
                    (static_cast<uint64_t>(biased_exp) << 52) |
                    (mant53 & ((uint64_t{1} << 52) - 1u));
                out = std::bit_cast<double>(ieee_bits);
                return true;
            }
            if ((mant >> 53) == 0) {
                const double dval = static_cast<double>(mant) / kExactPow10[-exp10];
                out = neg ? -dval : dval;
                return true;
            }
        } else if (exp10 >= 0 && exp10 <= 22 && (mant >> 53) == 0) [[likely]] {
            const double dval = static_cast<double>(mant) * kExactPow10[exp10];
            out = neg ? -dval : dval;
            return true;
        }
    }
    return eisel_lemire_table_convert(mant, exp10, neg, out, truncated);
}

template <int DecNegExp, uint64_t P5Hi, int32_t P5Exp2>
[[nodiscard]] FLEXSER_AINLINE bool matches_scaled_pow10(uint64_t scaled, double abs_v, double div_pow10) noexcept {
    const int lz = std::countl_zero(scaled);
    const U128 prod = mul_u64_u64(scaled << lz, P5Hi);
    const uint32_t top_bit = static_cast<uint32_t>(prod.hi >> 63);
    const uint64_t z_hi = (top_bit == 0u) ? ((prod.hi << 1) | (prod.lo >> 63)) : prod.hi;
    const uint64_t low11 = z_hi & 0x7FFULL;
    if ((z_hi & 0x3FFULL) >= 0x3FEULL || (low11 >= 0x3FFULL && low11 <= 0x401ULL)) [[unlikely]] {
        return static_cast<double>(scaled) / div_pow10 == abs_v;
    }
    int32_t biased_exp = (DecNegExp + P5Exp2 - lz + 63 + static_cast<int32_t>(top_bit)) + 1023;
    uint64_t mant53 = (z_hi >> 11) + ((z_hi >> 10) & 1ULL);
    if (mant53 >= (uint64_t{1} << 53)) {
        mant53 >>= 1;
        ++biased_exp;
    }
    const uint64_t bits = (static_cast<uint64_t>(biased_exp) << 52) | (mant53 & ((uint64_t{1} << 52) - 1u));
    return bits == std::bit_cast<uint64_t>(abs_v);
}

[[nodiscard]] FLEXSER_AINLINE bool matches_scaled_e_minus4(uint64_t scaled, double abs_v) noexcept {
    return matches_scaled_pow10<-4, 0xd1b71758e219652cULL, -10>(scaled, abs_v, 10000.0);
}

[[nodiscard]] FLEXSER_AINLINE bool matches_scaled_e_minus8(uint64_t scaled, double abs_v) noexcept {
    return matches_scaled_pow10<-8, 0xabcc77118461cefdULL, -19>(scaled, abs_v, 100000000.0);
}

template <typename T>
[[nodiscard]] FLEXSER_AINLINE bool read_strict_number(std::string_view token, T& out) noexcept {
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
                   fallback_parse_f64(p, len, out);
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
            return fallback_parse_f32(p, len, out);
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

} // namespace detail

[[nodiscard]] FLEXSER_AINLINE NumLexKind classify_strict_decimal(const char* p, size_t len) noexcept {
    return detail::scan_strict_decimal(p, len);
}

[[nodiscard]] FLEXSER_AINLINE NumLexKind classify_relaxed_number(std::string_view sv) noexcept {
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

// Canonical signed decimal integer (`[+-]?(0|[1-9][0-9]*)`), rejecting leading zeros (`00`, `-01`).
// Single authority for strict base-10 integer tokens across YAML, TOML, JSON, CSV, and config dialects.
[[nodiscard]] FLEXSER_AINLINE bool parse_decimal_i64(std::string_view v, int64_t& out) noexcept {
    if (v.empty()) [[unlikely]] return false;
    const char* p = v.data();
    size_t n = v.size();
    bool neg = false;
    if (*p == '-' || *p == '+') {
        neg = (*p == '-');
        ++p;
        --n;
        if (n == 0u) [[unlikely]] return false;
    }
    if (*p == '0') {
        if (n != 1u) [[unlikely]] return false;
        out = 0;
        return true;
    }
    if constexpr (std::endian::native == std::endian::little) {
        if (n == 8u) {
            uint64_t w = 0;
            std::memcpy(&w, p, 8u);
            if (!detail::all_8_ascii_digits(w)) return false;
            const int64_t iv = static_cast<int64_t>(detail::fold_8_digits_le(w));
            out = neg ? -iv : iv;
            return true;
        }
        if (n == 4u) {
            uint32_t w4 = 0;
            std::memcpy(&w4, p, 4u);
            const uint32_t sub = w4 - 0x30303030u;
            const uint32_t add = w4 + 0x46464646u;
            if (((sub | add) & 0x80808080u) != 0u) return false;
            uint32_t t = ((sub * 2561u) >> 8) & 0x00FF00FFu;
            const int64_t iv = static_cast<int64_t>((t & 0xFFFFu) * 100u + (t >> 16));
            out = neg ? -iv : iv;
            return true;
        }
    }
    if (n <= 18u) [[likely]] {
        uint64_t acc = 0;
        for (size_t i = 0; i < n; ++i) {
            const uint8_t d = static_cast<uint8_t>(p[i] - '0');
            if (d > 9u) [[unlikely]] return false;
            acc = acc * 10ULL + d;
        }
        out = neg ? -static_cast<int64_t>(acc) : static_cast<int64_t>(acc);
        return true;
    }
    if (n > 19u) [[unlikely]] return false;
    uint64_t acc = 0;
    constexpr uint64_t kMaxPos = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    constexpr uint64_t kMaxNeg = kMaxPos + 1ULL;
    const uint64_t lim = neg ? kMaxNeg : kMaxPos;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t d = static_cast<uint8_t>(p[i] - '0');
        if (d > 9u || acc > (lim - d) / 10ULL) [[unlikely]] return false;
        acc = acc * 10ULL + d;
    }
    out = neg ? ((acc == kMaxNeg) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(acc))
              : static_cast<int64_t>(acc);
    return true;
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

[[nodiscard]] bool parse_f64_raw(const char* p, size_t len, double& out) noexcept;
[[nodiscard]] std::optional<double> parse_f64(std::string_view sv) noexcept;
[[nodiscard]] std::optional<bool> parse_bool(std::string_view sv) noexcept;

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

FLEXSER_AINLINE char* write_u64_radix100(char* out, uint64_t v) noexcept {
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

FLEXSER_AINLINE char* write_i64_radix100(char* out, int64_t v) noexcept {
    uint64_t uv = static_cast<uint64_t>(v);
    if (v < 0) { *out++ = '-'; uv = uint64_t{0} - uv; }
    return write_u64_radix100(out, uv);
}

template <FloatStyle Style = FloatStyle::ForceDecimal,
          NonFiniteStyle NfStyle = NonFiniteStyle::NullWord,
          typename T>
FLEXSER_AINLINE char* format_f64_into(char* first, char* last, T v) noexcept {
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
        auto emit_4frac_trimmed = [&](char* out, uint32_t frac) noexcept -> char* {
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
            return out;
        };
        if (abs_v >= 1e-4 && abs_v < 1e7) [[likely]] {
            const uint64_t scaled8 = static_cast<uint64_t>(abs_v * 100000000.0 + 0.5);
            if (scaled8 != 0 && detail::matches_scaled_e_minus8(scaled8, abs_v)) [[likely]] {
                char* out = first;
                if (neg) *out++ = '-';
                const uint64_t int_part = scaled8 / 100000000ULL;
                const uint32_t frac8 = static_cast<uint32_t>(scaled8 - int_part * 100000000ULL);
                out = write_u64_radix100(out, int_part);
                if (frac8 != 0u) {
                    *out++ = '.';
                    const uint32_t hi4 = frac8 / 10000u;
                    const uint32_t lo4 = frac8 - hi4 * 10000u;
                    if (lo4 == 0u) {
                        out = emit_4frac_trimmed(out, hi4);
                    } else {
                        const uint32_t h0 = hi4 / 100u, h1 = hi4 - h0 * 100u;
                        std::memcpy(out, &kDigitPairs[static_cast<size_t>(h0 * 2u)], 2u);
                        std::memcpy(out + 2, &kDigitPairs[static_cast<size_t>(h1 * 2u)], 2u);
                        out = emit_4frac_trimmed(out + 4, lo4);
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

} // namespace flexser::num
